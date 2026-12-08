#include "gemini_live_task.h"
#include "audio_config.h"
#include "gemini_config.h"
#include "google_root_ca.h"
#include "i2s_audio_bus.h"
#include "i2s_rx_task.h"
#include "i2s_tx_task.h"
#include "wifi_task.h"

#include "FreeRTOS.h"
#include "cmsis_os2.h"
#include "sl_net.h"
#include "sl_net_dns.h"
#include "sl_net_si91x.h"
#include "sl_wifi_callback_framework.h"
#include "sl_si91x_constants.h"
#include "sl_si91x_protocol_types.h"
#include "sl_si91x_socket_constants.h"
#include "sl_si91x_socket_types.h"
#include "sl_si91x_socket_utility.h"
#include "sl_utility.h"
#include "socket.h"
#include "stream_buffer.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if (GEMINI_LIVE_ENABLE == 1)

#define GEMINI_CONNECT_RETRY_MS        2000U
#define GEMINI_SETUP_WAIT_TIMEOUT_MS   10000U
#define GEMINI_TCP_CHUNK_BYTES         1024U
#define GEMINI_WS_TX_BUF_SIZE          1280U
#define GEMINI_MONO_RX_FRAME_SAMPLES   (AUDIO_FRAME_SAMPLES / 2U)
#define GEMINI_MIC_B64_BUF_SIZE        (((GEMINI_MIC_CHUNK_SAMPLES * 2U + 2U) / 3U) * 4U + 4U)
#define GEMINI_WS_TEXT_OPCODE          0x01U
#define GEMINI_WS_CLOSE_OPCODE         0x08U
#define GEMINI_WS_PING_OPCODE          0x09U
#define GEMINI_WS_PONG_OPCODE          0x0AU
#define GEMINI_WS_FIN_FLAG             0x80U

static osThreadId_t s_gemini_tx_thread = NULL;
static osThreadId_t s_gemini_rx_thread = NULL;
static osMutexId_t s_ws_tx_mutex       = NULL;

static StaticStreamBuffer_t s_mic_stream_struct;
static uint8_t s_mic_stream_storage[GEMINI_MIC_STREAM_BYTES + 1U];
static StreamBufferHandle_t s_mic_stream = NULL;

static StaticStreamBuffer_t s_ws_rx_stream_struct;
static uint8_t s_ws_rx_stream_storage[GEMINI_WS_RX_STREAM_BYTES + 1U];
static StreamBufferHandle_t s_ws_rx_stream = NULL;

static volatile int s_sock               = -1;
static volatile bool s_ws_connected      = false;
static volatile bool s_setup_complete    = false;
static volatile bool s_remote_closed     = false;
static bool s_ca_cert_loaded             = false;
static bool s_rx_audio_logged            = false;
static volatile uint32_t s_session_start_ms = 0U;
static volatile uint32_t s_tx_chunk_count   = 0U;
static volatile uint32_t s_rx_byte_count    = 0U;
static volatile uint32_t s_last_rx_audio_ms = 0U;
static volatile bool s_rx_audio_seen        = false;
static volatile uint32_t s_turn_rx_start_ms = 0U;
static volatile uint32_t s_turn_rx_frames   = 0U;
static volatile uint32_t s_ws_rx_drops      = 0U;
static volatile uint32_t s_tx_submit_drops  = 0U;

static bool is_speaker_busy(void)
{
  if (i2s_tx_task_is_playing()) {
    return true;
  }
  if (s_rx_audio_seen && ((osKernelGetTickCount() - s_last_rx_audio_ms) < 250U)) {
    return true;
  }
  return false;
}

extern uint32_t sl_si91x_socket_selected_ciphers;

static uint8_t s_ws_tx_frame_buf[GEMINI_WS_TX_BUF_SIZE];
static uint8_t s_ws_rx_chunk[1460];
static int16_t s_mic_chunk_pcm[GEMINI_MIC_CHUNK_SAMPLES];
static char s_mic_b64_buf[GEMINI_MIC_B64_BUF_SIZE];
static char s_json_tx_buf[1200];

static int16_t s_spk_frame_buf[AUDIO_FRAME_SAMPLES];
static uint32_t s_spk_fill = 0U;

static const osThreadAttr_t s_gemini_tx_attr = {
  .name       = "gemini_tx",
  .attr_bits  = 0,
  .cb_mem     = NULL,
  .cb_size    = 0,
  .stack_mem  = NULL,
  .stack_size = GEMINI_TX_TASK_STACK_SIZE,
  .priority   = GEMINI_TX_TASK_PRIORITY,
  .tz_module  = 0,
};

static const osThreadAttr_t s_gemini_rx_attr = {
  .name       = "gemini_rx",
  .attr_bits  = 0,
  .cb_mem     = NULL,
  .cb_size    = 0,
  .stack_mem  = NULL,
  .stack_size = GEMINI_RX_TASK_STACK_SIZE,
  .priority   = GEMINI_RX_TASK_PRIORITY,
  .tz_module  = 0,
};

static const char s_b64_table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t base64_encode(const uint8_t *in, size_t in_len, char *out, size_t out_cap)
{
  size_t i = 0U;
  size_t o = 0U;

  while (i < in_len) {
    uint32_t a = in[i++];
    uint32_t b = (i < in_len) ? in[i++] : 0U;
    uint32_t c = (i < in_len) ? in[i++] : 0U;

    if ((o + 4U) >= out_cap) {
      break;
    }

    uint32_t triple = (a << 16) | (b << 8) | c;
    out[o++]        = s_b64_table[(triple >> 18) & 0x3FU];
    out[o++]        = s_b64_table[(triple >> 12) & 0x3FU];
    out[o++]        = s_b64_table[(triple >> 6) & 0x3FU];
    out[o++]        = s_b64_table[triple & 0x3FU];
  }

  size_t mod = in_len % 3U;
  if ((mod == 1U) && (o >= 2U)) {
    out[o - 1U] = '=';
    out[o - 2U] = '=';
  } else if ((mod == 2U) && (o >= 1U)) {
    out[o - 1U] = '=';
  }

  if (o < out_cap) {
    out[o] = '\0';
  }
  return o;
}

static int b64_decode_char(uint8_t ch)
{
  if ((ch >= 'A') && (ch <= 'Z')) {
    return (int)(ch - 'A');
  }
  if ((ch >= 'a') && (ch <= 'z')) {
    return (int)(ch - 'a' + 26U);
  }
  if ((ch >= '0') && (ch <= '9')) {
    return (int)(ch - '0' + 52U);
  }
  if (ch == '+') {
    return 62;
  }
  if (ch == '/') {
    return 63;
  }
  return -1;
}

/* ---------------- Async Socket Callbacks ---------------- */

static void on_socket_rx_data(uint32_t socket,
                              uint8_t *buffer,
                              uint32_t length,
                              const sl_si91x_socket_metadata_t *firmware_socket_response)
{
  (void)firmware_socket_response;
  if ((int)socket != s_sock) {
    return;
  }
  if ((buffer == NULL) || (length == 0U) || (s_ws_rx_stream == NULL)) {
    return;
  }

  size_t sent = 0U;
  s_rx_byte_count += length;
  while (sent < length) {
    size_t n = xStreamBufferSend(s_ws_rx_stream, buffer + sent, length - sent, pdMS_TO_TICKS(500));
    if (n == 0U) {
      s_ws_rx_drops += (length - sent);
      break;
    }
    sent += n;
  }
}

static void on_socket_remote_close(int socket, uint16_t port, uint32_t bytes_sent)
{
  (void)socket;
  (void)port;
  (void)bytes_sent;
  s_remote_closed  = true;
  s_ws_connected   = false;
  s_setup_complete = false;
}

/* ---------------- Low-level TLS TCP Send/Recv ---------------- */

static sl_status_t tls_send_all(const uint8_t *data, size_t len)
{
  if ((data == NULL) || (len == 0U)) {
    return SL_STATUS_OK;
  }

  if (osMutexAcquire(s_ws_tx_mutex, osWaitForever) != osOK) {
    return SL_STATUS_FAIL;
  }

  sl_status_t final_status = SL_STATUS_OK;
  int sock                 = s_sock;
  sli_si91x_socket_t *ctx  = (sock >= 0) ? sli_get_si91x_socket(sock) : NULL;

  if ((ctx == NULL) || (ctx->state != CONNECTED) || s_remote_closed) {
    (void)osMutexRelease(s_ws_tx_mutex);
    return SL_STATUS_NOT_INITIALIZED;
  }

  size_t offset = 0U;
  while (offset < len) {
    if (s_remote_closed || (ctx->state != CONNECTED)) {
      final_status = SL_STATUS_SI91X_SOCKET_CLOSED;
      break;
    }

    uint32_t wait_loops = 0U;
    while (ctx->data_buffer_count >= ctx->data_buffer_limit) {
      if (s_remote_closed || (ctx->state != CONNECTED) || (++wait_loops > 500U)) {
        final_status = SL_STATUS_TIMEOUT;
        break;
      }
      osDelay(2U);
    }
    if (final_status != SL_STATUS_OK) {
      break;
    }

    size_t chunk = len - offset;
    if (chunk > GEMINI_TCP_CHUNK_BYTES) {
      chunk = GEMINI_TCP_CHUNK_BYTES;
    }

    sli_si91x_socket_send_request_t req;
    memset(&req, 0, sizeof(req));
    req.ip_version  = SL_IPV4_VERSION;
    req.socket_id   = (uint16_t)(ctx->id & 0x00FFU);
    req.length      = (uint32_t)chunk;
    req.data_offset = 56U; // SLI_TCP_HEADER_LENGTH
    req.dest_port   = ctx->remote_address.sin6_port;
    memcpy(req.dest_ip_addr.ipv4_address,
           &((const struct sockaddr_in *)&ctx->remote_address)->sin_addr.s_addr,
           SL_IPV4_ADDRESS_LENGTH);

    sl_status_t st = sli_si91x_send_socket_data(ctx, &req, data + offset);
    if ((st == SL_STATUS_IN_PROGRESS) || (st == SL_STATUS_OK)) {
      offset += chunk;
    } else if ((st == SL_STATUS_FULL) || (st == SL_STATUS_ALLOCATION_FAILED)) {
      osDelay(5U);
    } else {
      final_status = st;
      break;
    }
  }

  (void)osMutexRelease(s_ws_tx_mutex);
  return final_status;
}

static bool rx_read_exact(uint8_t *dst, size_t len, uint32_t timeout_ms)
{
  size_t got        = 0U;
  uint32_t start_ms = osKernelGetTickCount();

  while (got < len) {
    if (s_remote_closed && (xStreamBufferBytesAvailable(s_ws_rx_stream) == 0U)) {
      return false;
    }

    uint32_t elapsed = osKernelGetTickCount() - start_ms;
    if ((timeout_ms != osWaitForever) && (elapsed >= timeout_ms)) {
      return false;
    }

    uint32_t wait_ms = (timeout_ms == osWaitForever) ? 200U : (timeout_ms - elapsed);
    if (wait_ms > 200U) {
      wait_ms = 200U;
    }

    size_t n = xStreamBufferReceive(s_ws_rx_stream, dst + got, len - got, pdMS_TO_TICKS(wait_ms));
    got += n;
  }

  return true;
}

static size_t rx_read_some(uint8_t *dst, size_t max_len, uint32_t timeout_ms)
{
  if ((dst == NULL) || (max_len == 0U)) {
    return 0U;
  }

  uint32_t start_ms = osKernelGetTickCount();
  while (1) {
    size_t n = xStreamBufferReceive(s_ws_rx_stream, dst, max_len, 0U);
    if (n > 0U) {
      return n;
    }

    if (s_remote_closed && (xStreamBufferBytesAvailable(s_ws_rx_stream) == 0U)) {
      return 0U;
    }

    uint32_t elapsed = osKernelGetTickCount() - start_ms;
    if ((timeout_ms != osWaitForever) && (elapsed >= timeout_ms)) {
      return 0U;
    }

    uint32_t wait_ms = (timeout_ms == osWaitForever) ? 200U : (timeout_ms - elapsed);
    if (wait_ms > 200U) {
      wait_ms = 200U;
    }

    n = xStreamBufferReceive(s_ws_rx_stream, dst, max_len, pdMS_TO_TICKS(wait_ms));
    if (n > 0U) {
      return n;
    }
  }
}

/* ---------------- RFC 6455 WebSocket Framing ---------------- */

static sl_status_t ws_send_frame(uint8_t opcode, const uint8_t *payload, size_t payload_len)
{
  size_t header_len = 2U + 4U; // base 2 bytes + 4-byte mask
  if (payload_len >= 126U && payload_len <= 65535U) {
    header_len += 2U;
  } else if (payload_len > 65535U) {
    return SL_STATUS_INVALID_PARAMETER;
  }

  if ((header_len + payload_len) > sizeof(s_ws_tx_frame_buf)) {
    return SL_STATUS_WOULD_OVERFLOW;
  }

  size_t pos               = 0U;
  s_ws_tx_frame_buf[pos++] = (uint8_t)(GEMINI_WS_FIN_FLAG | (opcode & 0x0FU));

  if (payload_len < 126U) {
    s_ws_tx_frame_buf[pos++] = (uint8_t)(0x80U | payload_len);
  } else {
    s_ws_tx_frame_buf[pos++] = (uint8_t)(0x80U | 126U);
    s_ws_tx_frame_buf[pos++] = (uint8_t)((payload_len >> 8) & 0xFFU);
    s_ws_tx_frame_buf[pos++] = (uint8_t)(payload_len & 0xFFU);
  }

  uint32_t mask_word = ((uint32_t)rand() ^ osKernelGetTickCount());
  uint8_t mask[4]    = {
    (uint8_t)(mask_word & 0xFFU),
    (uint8_t)((mask_word >> 8) & 0xFFU),
    (uint8_t)((mask_word >> 16) & 0xFFU),
    (uint8_t)((mask_word >> 24) & 0xFFU),
  };
  memcpy(&s_ws_tx_frame_buf[pos], mask, 4U);
  pos += 4U;

  for (size_t i = 0U; i < payload_len; i++) {
    s_ws_tx_frame_buf[pos + i] = (uint8_t)(payload[i] ^ mask[i & 3U]);
  }

  return tls_send_all(s_ws_tx_frame_buf, pos + payload_len);
}

static sl_status_t ws_perform_handshake(void)
{
  uint8_t key_raw[16];
  char key_b64[32];
  for (size_t i = 0U; i < sizeof(key_raw); i++) {
    key_raw[i] = (uint8_t)((rand() ^ osKernelGetTickCount()) & 0xFFU);
  }
  (void)base64_encode(key_raw, sizeof(key_raw), key_b64, sizeof(key_b64));

  int req_len = snprintf(s_json_tx_buf,
                         sizeof(s_json_tx_buf),
                         "GET %s%s HTTP/1.1\r\n"
                         "Host: %s\r\n"
                         "Upgrade: websocket\r\n"
                         "Connection: Upgrade\r\n"
                         "Sec-WebSocket-Key: %s\r\n"
                         "Sec-WebSocket-Version: 13\r\n"
                         "\r\n",
                         GEMINI_WS_PATH_PREFIX,
                         GEMINI_API_KEY,
                         GEMINI_HOST,
                         key_b64);
  if ((req_len <= 0) || ((size_t)req_len >= sizeof(s_json_tx_buf))) {
    return SL_STATUS_WOULD_OVERFLOW;
  }

  sl_status_t st = tls_send_all((const uint8_t *)s_json_tx_buf, (size_t)req_len);
  if (st != SL_STATUS_OK) {
    return st;
  }

  char hdr_buf[768];
  size_t hdr_len = 0U;
  uint8_t ch     = 0U;
  bool got_hdr   = false;

  while (hdr_len < (sizeof(hdr_buf) - 1U)) {
    if (!rx_read_exact(&ch, 1U, 10000U)) {
      return SL_STATUS_TIMEOUT;
    }
    hdr_buf[hdr_len++] = (char)ch;
    hdr_buf[hdr_len]   = '\0';
    if ((hdr_len >= 4U) && (memcmp(&hdr_buf[hdr_len - 4U], "\r\n\r\n", 4U) == 0)) {
      got_hdr = true;
      break;
    }
  }

  if (!got_hdr) {
    return SL_STATUS_WOULD_OVERFLOW;
  }

  if (strstr(hdr_buf, " 101 ") == NULL) {
    char *eol = strstr(hdr_buf, "\r\n");
    if (eol != NULL) {
      *eol = '\0';
    }
    i2s_audio_bus_log_lock();
    SL_DEBUG_LOG_V2(ERROR, "[GEMINI] WS handshake rejected: %s\r\n", hdr_buf);
    i2s_audio_bus_log_unlock();
    return SL_STATUS_FAIL;
  }

  return SL_STATUS_OK;
}

/* ---------------- Streaming Audio Resampler (24 kHz -> 16 kHz) ---------------- */

typedef struct {
  int16_t prev_sample;
  uint8_t phase;
  uint8_t pcm_lo;
  bool have_lo;
} pcm24_to_16_state_t;

static pcm24_to_16_state_t s_resampler;

static void speaker_submit_frame_padded(void)
{
  if (s_spk_fill == 0U) {
    return;
  }
  while (s_spk_fill < AUDIO_FRAME_SAMPLES) {
    s_spk_frame_buf[s_spk_fill++] = 0;
  }
  if (i2s_tx_task_submit_frame(s_spk_frame_buf, AUDIO_FRAME_SAMPLES, 500U) != SL_STATUS_OK) {
    s_tx_submit_drops++;
  } else {
    s_turn_rx_frames++;
  }
  s_spk_fill = 0U;
}

static void speaker_push_16k_sample(int16_t s)
{
  s_spk_frame_buf[s_spk_fill++] = s;
  s_spk_frame_buf[s_spk_fill++] = s;
  if (s_spk_fill >= AUDIO_FRAME_SAMPLES) {
    if (i2s_tx_task_submit_frame(s_spk_frame_buf, AUDIO_FRAME_SAMPLES, 500U) != SL_STATUS_OK) {
      s_tx_submit_drops++;
    } else {
      s_turn_rx_frames++;
    }
    s_spk_fill = 0U;
  }
}

static void speaker_push_24k_byte(uint8_t byte)
{
  s_last_rx_audio_ms = osKernelGetTickCount();
  s_rx_audio_seen    = true;
  if (!s_rx_audio_logged) {
    s_rx_audio_logged  = true;
    s_turn_rx_start_ms = s_last_rx_audio_ms;
    s_turn_rx_frames   = 0U;
    s_ws_rx_drops      = 0U;
    s_tx_submit_drops  = 0U;
    i2s_audio_bus_log_lock();
    SL_DEBUG_LOG_V2(INFO, "[GEMINI] Receiving audio response...\r\n");
    i2s_audio_bus_log_unlock();
  }
  if (!s_resampler.have_lo) {
    s_resampler.pcm_lo  = byte;
    s_resampler.have_lo = true;
    return;
  }

  s_resampler.have_lo = false;
  int16_t s24         = (int16_t)((uint16_t)s_resampler.pcm_lo | ((uint16_t)byte << 8));

  // Exact 3:2 downsampling: output at t=0 (s0) and t=1.5 ((s1 + s2)/2)
  if (s_resampler.phase == 0U) {
    speaker_push_16k_sample(s24);
    s_resampler.prev_sample = s24;
    s_resampler.phase       = 1U;
  } else if (s_resampler.phase == 1U) {
    s_resampler.prev_sample = s24;
    s_resampler.phase       = 2U;
  } else {
    int16_t interp = (int16_t)(((int32_t)s_resampler.prev_sample + (int32_t)s24) / 2);
    speaker_push_16k_sample(interp);
    s_resampler.phase = 0U;
  }
}

/* ---------------- Streaming JSON + Base64 Parser ---------------- */

typedef struct {
  bool in_string;
  bool escape;
  bool expect_data_val;
  bool in_data_b64;
  bool expect_err_msg;
  bool in_err_msg;
  char cur_str[48];
  size_t cur_str_len;
  char last_key[48];
  char err_buf[96];
  size_t err_len;
  uint32_t b64_acc;
  uint8_t b64_bits;
  bool b64_pad;
} gemini_json_stream_t;

static gemini_json_stream_t s_json_rx;

static void json_stream_reset(void)
{
  memset(&s_json_rx, 0, sizeof(s_json_rx));
}

static void json_stream_feed_byte(uint8_t ch)
{
  if (s_json_rx.in_data_b64) {
    if (ch == '"') {
      s_json_rx.in_data_b64 = false;
      s_json_rx.b64_acc     = 0U;
      s_json_rx.b64_bits    = 0U;
      s_json_rx.b64_pad     = false;
      return;
    }
    if (ch == '=') {
      s_json_rx.b64_pad = true;
      return;
    }
    if (!s_json_rx.b64_pad) {
      int v = b64_decode_char(ch);
      if (v >= 0) {
        s_json_rx.b64_acc  = (s_json_rx.b64_acc << 6) | (uint32_t)v;
        s_json_rx.b64_bits = (uint8_t)(s_json_rx.b64_bits + 6U);
        if (s_json_rx.b64_bits >= 8U) {
          s_json_rx.b64_bits = (uint8_t)(s_json_rx.b64_bits - 8U);
          uint8_t out_byte   = (uint8_t)((s_json_rx.b64_acc >> s_json_rx.b64_bits) & 0xFFU);
          speaker_push_24k_byte(out_byte);
        }
      }
    }
    return;
  }

  if (s_json_rx.in_err_msg) {
    if (s_json_rx.escape) {
      s_json_rx.escape = false;
      return;
    }
    if (ch == '\\') {
      s_json_rx.escape = true;
      return;
    }
    if (ch == '"') {
      s_json_rx.in_err_msg               = false;
      s_json_rx.err_buf[s_json_rx.err_len] = '\0';
      i2s_audio_bus_log_lock();
      SL_DEBUG_LOG_V2(ERROR, "[GEMINI] Server message: %s\r\n", s_json_rx.err_buf);
      i2s_audio_bus_log_unlock();
      s_json_rx.err_len = 0U;
      return;
    }
    if (s_json_rx.err_len < (sizeof(s_json_rx.err_buf) - 1U)) {
      s_json_rx.err_buf[s_json_rx.err_len++] = (char)ch;
    }
    return;
  }

  if (s_json_rx.in_string) {
    if (s_json_rx.escape) {
      s_json_rx.escape = false;
      return;
    }
    if (ch == '\\') {
      s_json_rx.escape = true;
      return;
    }
    if (ch == '"') {
      s_json_rx.in_string                      = false;
      s_json_rx.cur_str[s_json_rx.cur_str_len] = '\0';
      memcpy(s_json_rx.last_key, s_json_rx.cur_str, sizeof(s_json_rx.last_key));

      if (strcmp(s_json_rx.last_key, "setupComplete") == 0) {
        if (!s_setup_complete) {
          s_setup_complete = true;
          i2s_audio_bus_log_lock();
          SL_DEBUG_LOG_V2(INFO, "[GEMINI] setupComplete! Speak into mic now.\r\n");
          i2s_audio_bus_log_unlock();
        }
      } else if (strcmp(s_json_rx.last_key, "turnComplete") == 0) {
        speaker_submit_frame_padded();
        i2s_tx_task_flush();
        if (s_rx_audio_logged) {
          uint32_t dl_ms = osKernelGetTickCount() - s_turn_rx_start_ms;
          i2s_audio_bus_log_lock();
          SL_DEBUG_LOG_V2(INFO,
                          "[GEMINI] Turn RX done: %lu frames (%lums audio) in %lums (ws_drop=%lu, tx_drop=%lu)\r\n",
                          (unsigned long)s_turn_rx_frames,
                          (unsigned long)(s_turn_rx_frames * 8U),
                          (unsigned long)dl_ms,
                          (unsigned long)s_ws_rx_drops,
                          (unsigned long)s_tx_submit_drops);
          i2s_audio_bus_log_unlock();
          s_rx_audio_logged = false;
        }
      }
      return;
    }
    if (s_json_rx.cur_str_len < (sizeof(s_json_rx.cur_str) - 1U)) {
      s_json_rx.cur_str[s_json_rx.cur_str_len++] = (char)ch;
    }
    return;
  }

  if (ch == '"') {
    if (s_json_rx.expect_data_val) {
      s_json_rx.expect_data_val = false;
      s_json_rx.in_data_b64     = true;
      s_json_rx.b64_acc         = 0U;
      s_json_rx.b64_bits        = 0U;
      s_json_rx.b64_pad         = false;
      return;
    }
    if (s_json_rx.expect_err_msg) {
      s_json_rx.expect_err_msg = false;
      s_json_rx.in_err_msg     = true;
      s_json_rx.err_len        = 0U;
      return;
    }
    s_json_rx.in_string   = true;
    s_json_rx.cur_str_len = 0U;
    return;
  }

  if (ch == ':') {
    if (strcmp(s_json_rx.last_key, "data") == 0) {
      s_json_rx.expect_data_val = true;
    } else if (strcmp(s_json_rx.last_key, "message") == 0) {
      s_json_rx.expect_err_msg = true;
    }
    return;
  }

  if ((ch != ' ') && (ch != '\t') && (ch != '\r') && (ch != '\n')) {
    s_json_rx.expect_data_val = false;
    s_json_rx.expect_err_msg  = false;
  }
}

/* ---------------- Gemini Setup & Audio Streaming ---------------- */

static sl_status_t send_gemini_setup(void)
{
  int len = snprintf(s_json_tx_buf,
                     sizeof(s_json_tx_buf),
                     "{\"setup\":{"
                     "\"model\":\"%s\","
                     "\"generationConfig\":{\"responseModalities\":[\"AUDIO\"]},"
                     "\"systemInstruction\":{\"parts\":[{\"text\":\"%s\"}]}"
                     "}}",
                     GEMINI_MODEL,
                     GEMINI_SYSTEM_INSTRUCTION);
  if ((len <= 0) || ((size_t)len >= sizeof(s_json_tx_buf))) {
    return SL_STATUS_WOULD_OVERFLOW;
  }
  return ws_send_frame(GEMINI_WS_TEXT_OPCODE, (const uint8_t *)s_json_tx_buf, (size_t)len);
}

static sl_status_t send_gemini_audio_chunk(const int16_t *pcm16, uint32_t sample_count)
{
  size_t b64_len = base64_encode((const uint8_t *)pcm16,
                                 (size_t)sample_count * sizeof(int16_t),
                                 s_mic_b64_buf,
                                 sizeof(s_mic_b64_buf));
  if (b64_len == 0U) {
    return SL_STATUS_FAIL;
  }

  int json_len = snprintf(s_json_tx_buf,
                          sizeof(s_json_tx_buf),
                          "{\"realtimeInput\":{\"mediaChunks\":[{\"mimeType\":\"audio/pcm;rate=%u\",\"data\":\"%s\"}]}}",
                          (unsigned)GEMINI_INPUT_SAMPLE_RATE,
                          s_mic_b64_buf);
  if ((json_len <= 0) || ((size_t)json_len >= sizeof(s_json_tx_buf))) {
    return SL_STATUS_WOULD_OVERFLOW;
  }

  return ws_send_frame(GEMINI_WS_TEXT_OPCODE, (const uint8_t *)s_json_tx_buf, (size_t)json_len);
}

static void close_gemini_socket(void)
{
  s_ws_connected   = false;
  s_setup_complete = false;
  s_remote_closed  = true;

  int sock = s_sock;
  s_sock   = -1;
  if (sock >= 0) {
    (void)sli_si91x_shutdown(sock, SHUTDOWN_BY_ID);
  }
  speaker_submit_frame_padded();
  i2s_tx_task_flush();
}

static sl_status_t open_gemini_connection(void)
{
  s_remote_closed    = false;
  s_ws_connected     = false;
  s_setup_complete   = false;
  s_rx_audio_logged  = false;
  s_rx_audio_seen    = false;
  s_last_rx_audio_ms = 0U;
  s_session_start_ms = osKernelGetTickCount();
  s_tx_chunk_count   = 0U;
  s_rx_byte_count    = 0U;
  memset(&s_resampler, 0, sizeof(s_resampler));
  s_spk_fill = 0U;
  json_stream_reset();
  (void)xStreamBufferReset(s_ws_rx_stream);
  (void)xStreamBufferReset(s_mic_stream);

  sl_status_t status = SL_STATUS_OK;
  if (!s_ca_cert_loaded) {
    status = sl_net_set_credential(SL_NET_TLS_SERVER_CREDENTIAL_ID(GEMINI_TLS_CERT_INDEX),
                                   SL_NET_SIGNING_CERTIFICATE,
                                   g_google_root_ca_pem,
                                   sizeof(g_google_root_ca_pem) - 1U);
    if (status != SL_STATUS_OK) {
      i2s_audio_bus_log_lock();
      SL_DEBUG_LOG_V2(ERROR, "[GEMINI] CA cert load failed: 0x%lx\r\n", (unsigned long)status);
      i2s_audio_bus_log_unlock();
      return status;
    }
    s_ca_cert_loaded = true;
  }

  sl_ip_address_t server_ip = { 0 };
  status = sl_net_dns_resolve_hostname_v2(GEMINI_HOST, 5U, 2U, SL_NET_DNS_TYPE_IPV4, &server_ip);
  if (status != SL_STATUS_OK) {
    i2s_audio_bus_log_lock();
    SL_DEBUG_LOG_V2(ERROR, "[GEMINI] DNS failed (%s): 0x%lx\r\n", GEMINI_HOST, (unsigned long)status);
    i2s_audio_bus_log_unlock();
    return status;
  }

  i2s_audio_bus_log_lock();
  SL_DEBUG_LOG_V2(INFO,
                  "[GEMINI] DNS %s -> %u.%u.%u.%u\r\n",
                  GEMINI_HOST,
                  server_ip.ip.v4.bytes[0],
                  server_ip.ip.v4.bytes[1],
                  server_ip.ip.v4.bytes[2],
                  server_ip.ip.v4.bytes[3]);
  i2s_audio_bus_log_unlock();

  sli_si91x_set_remote_socket_termination_callback(on_socket_remote_close);

  int sock = sli_si91x_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP, on_socket_rx_data);
  if (sock < 0) {
    return SL_STATUS_ALLOCATION_FAILED;
  }

  sli_si91x_socket_t *sock_ctx = sli_get_si91x_socket(sock);
  if (sock_ctx == NULL) {
    (void)sli_si91x_shutdown(sock, SHUTDOWN_BY_ID);
    return SL_STATUS_FAIL;
  }

  sl_si91x_socket_selected_ciphers     = SL_SI91X_TLS_DEFAULT_CIPHERS | SL_SI91X_TLS_NEW_CIPHERS;
  sock_ctx->ssl_bitmap                 = SL_SI91X_ENABLE_TLS | SLI_SI91X_HIGH_PERFORMANCE_SOCKET;
  sock_ctx->certificate_index          = GEMINI_TLS_CERT_INDEX;
  sock_ctx->tcp_keepalive_initial_time = 60U;
  sock_ctx->max_tcp_retries            = 6U;

  size_t sni_len = strlen(GEMINI_HOST);
  sl_si91x_socket_type_length_value_t *sni_tlv =
    (sl_si91x_socket_type_length_value_t *)malloc(sizeof(sl_si91x_socket_type_length_value_t) + sni_len);
  if (sni_tlv == NULL) {
    (void)sli_si91x_shutdown(sock, SHUTDOWN_BY_ID);
    return SL_STATUS_ALLOCATION_FAILED;
  }
  sni_tlv->type   = SL_SI91X_TLS_EXTENSION_SNI_TYPE;
  sni_tlv->length = (uint16_t)sni_len;
  memcpy(sni_tlv->value, GEMINI_HOST, sni_len);
  status = sli_si91x_add_tls_extension(&sock_ctx->tls_extensions, sni_tlv);
  free(sni_tlv);
  if (status != SL_STATUS_OK) {
    (void)sli_si91x_shutdown(sock, SHUTDOWN_BY_ID);
    return status;
  }

  struct sockaddr_in server_addr = { 0 };
  server_addr.sin_family         = AF_INET;
  server_addr.sin_port           = GEMINI_PORT; // Si91x expects host byte order
  server_addr.sin_addr.s_addr    = server_ip.ip.v4.value;

  s_sock = sock;
  if (sli_si91x_connect(sock, (const struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
    int err              = errno;
    sl_status_t fw_stat  = sl_wifi_get_saved_firmware_status();
    i2s_audio_bus_log_lock();
    SL_DEBUG_LOG_V2(ERROR,
                    "[GEMINI] TLS connect failed (errno=%d, fw=0x%lx)\r\n",
                    err,
                    (unsigned long)fw_stat);
    i2s_audio_bus_log_unlock();
    close_gemini_socket();
    return SL_STATUS_FAIL;
  }

  status = ws_perform_handshake();
  if (status != SL_STATUS_OK) {
    close_gemini_socket();
    return status;
  }

  s_ws_connected = true;
  i2s_audio_bus_log_lock();
  SL_DEBUG_LOG_V2(INFO, "[GEMINI] WebSocket connected. Sending setup...\r\n");
  i2s_audio_bus_log_unlock();

  status = send_gemini_setup();
  if (status != SL_STATUS_OK) {
    close_gemini_socket();
    return status;
  }

  return SL_STATUS_OK;
}

/* ---------------- RTOS Worker Tasks ---------------- */

static void gemini_rx_worker(void *argument)
{
  (void)argument;

  while (1) {
    if (!s_ws_connected || s_remote_closed) {
      osDelay(50U);
      continue;
    }

    uint8_t hdr[2];
    if (!rx_read_exact(&hdr[0], 1U, 500U)) {
      continue;
    }
    if (!rx_read_exact(&hdr[1], 1U, 5000U)) {
      s_remote_closed = true;
      continue;
    }

    bool fin       = ((hdr[0] & GEMINI_WS_FIN_FLAG) != 0U);
    uint8_t opcode = (uint8_t)(hdr[0] & 0x0FU);
    bool masked    = ((hdr[1] & 0x80U) != 0U);
    uint64_t plen  = (uint64_t)(hdr[1] & 0x7FU);

    if (plen == 126U) {
      uint8_t ext[2];
      if (!rx_read_exact(ext, 2U, 2000U)) {
        s_remote_closed = true;
        continue;
      }
      plen = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
    } else if (plen == 127U) {
      uint8_t ext[8];
      if (!rx_read_exact(ext, 8U, 2000U)) {
        s_remote_closed = true;
        continue;
      }
      plen = 0U;
      for (size_t i = 0U; i < 8U; i++) {
        plen = (plen << 8) | (uint64_t)ext[i];
      }
    }

    uint8_t mask[4] = { 0 };
    if (masked && !rx_read_exact(mask, 4U, 2000U)) {
      s_remote_closed = true;
      continue;
    }

    if ((opcode == GEMINI_WS_CLOSE_OPCODE) || (opcode == GEMINI_WS_PING_OPCODE) || (opcode == GEMINI_WS_PONG_OPCODE)) {
      uint8_t ctrl[128];
      size_t ctrl_len = (plen <= 125U) ? (size_t)plen : 125U;
      if ((ctrl_len > 0U) && !rx_read_exact(ctrl, ctrl_len, 2000U)) {
        s_remote_closed = true;
        continue;
      }
      if (masked) {
        for (size_t i = 0U; i < ctrl_len; i++) {
          ctrl[i] ^= mask[i & 3U];
        }
      }
      // Drain any excess bytes above 125
      uint64_t extra = plen - ctrl_len;
      while (extra > 0U) {
        size_t step = (extra > sizeof(s_ws_rx_chunk)) ? sizeof(s_ws_rx_chunk) : (size_t)extra;
        size_t got  = rx_read_some(s_ws_rx_chunk, step, 2000U);
        if (got == 0U) {
          s_remote_closed = true;
          break;
        }
        extra -= got;
      }

      if (opcode == GEMINI_WS_PING_OPCODE) {
        (void)ws_send_frame(GEMINI_WS_PONG_OPCODE, ctrl, ctrl_len);
      } else if (opcode == GEMINI_WS_CLOSE_OPCODE) {
        uint16_t code = (ctrl_len >= 2U) ? (uint16_t)(((uint16_t)ctrl[0] << 8) | ctrl[1]) : 0U;
        char reason[126];
        size_t rlen = (ctrl_len > 2U) ? (ctrl_len - 2U) : 0U;
        if (rlen > 0U) {
          memcpy(reason, &ctrl[2], rlen);
        }
        reason[rlen] = '\0';
        i2s_audio_bus_log_lock();
        SL_DEBUG_LOG_V2(WARN,
                        "[GEMINI] WebSocket closed by server (code=%u, reason=%s, dt=%lums, tx=%lu, rx=%luB)\r\n",
                        (unsigned)code,
                        reason,
                        (unsigned long)(osKernelGetTickCount() - s_session_start_ms),
                        (unsigned long)s_tx_chunk_count,
                        (unsigned long)s_rx_byte_count);
        i2s_audio_bus_log_unlock();
        s_remote_closed = true;
      }
      continue;
    }

    // Stream text / binary / continuation payload directly into JSON + Base64 audio decoder
    uint64_t rem    = plen;
    uint64_t offset = 0U;
    while (rem > 0U) {
      size_t step = (rem > sizeof(s_ws_rx_chunk)) ? sizeof(s_ws_rx_chunk) : (size_t)rem;
      size_t got  = rx_read_some(s_ws_rx_chunk, step, 5000U);
      if (got == 0U) {
        s_remote_closed = true;
        break;
      }
      for (size_t i = 0U; i < got; i++) {
        uint8_t b = masked ? (uint8_t)(s_ws_rx_chunk[i] ^ mask[(offset + i) & 3U]) : s_ws_rx_chunk[i];
        json_stream_feed_byte(b);
      }
      offset += got;
      rem -= got;
    }

    if (fin) {
      json_stream_reset();
    }
  }
}

static void gemini_tx_worker(void *argument)
{
  (void)argument;

  (void)wifi_task_wait_connected(osWaitForever);

  if (strcmp(GEMINI_API_KEY, "YOUR_GEMINI_API_KEY") == 0) {
    i2s_audio_bus_log_lock();
    SL_DEBUG_LOG_V2(WARN, "[GEMINI] Set GEMINI_API_KEY in tasks/gemini_config.h to connect!\r\n");
    i2s_audio_bus_log_unlock();
    while (1) {
      osDelay(osWaitForever);
    }
  }

  while (1) {
    if (open_gemini_connection() != SL_STATUS_OK) {
      osDelay(GEMINI_CONNECT_RETRY_MS);
      continue;
    }

    uint32_t wait_start = osKernelGetTickCount();
    while (!s_setup_complete && !s_remote_closed) {
      if ((osKernelGetTickCount() - wait_start) > GEMINI_SETUP_WAIT_TIMEOUT_MS) {
        i2s_audio_bus_log_lock();
        SL_DEBUG_LOG_V2(ERROR, "[GEMINI] Timeout waiting for setupComplete\r\n");
        i2s_audio_bus_log_unlock();
        break;
      }
      osDelay(20U);
    }

    if (!s_setup_complete || s_remote_closed) {
      close_gemini_socket();
      osDelay(GEMINI_CONNECT_RETRY_MS);
      continue;
    }

    // Drain stale pre-session mic samples and start live streaming
    (void)xStreamBufferReset(s_mic_stream);
    size_t mic_bytes_needed = GEMINI_MIC_CHUNK_SAMPLES * sizeof(int16_t);
    size_t mic_bytes_got    = 0U;
    uint8_t *mic_dst        = (uint8_t *)s_mic_chunk_pcm;
    bool tx_audio_logged    = false;
    bool mic_paused         = false;

    while (s_ws_connected && !s_remote_closed) {
      if (is_speaker_busy()) {
        if (!mic_paused) {
          mic_paused = true;
          i2s_audio_bus_log_lock();
          SL_DEBUG_LOG_V2(INFO, "[GEMINI] Speaker playing, mic paused...\r\n");
          i2s_audio_bus_log_unlock();
        }
        mic_bytes_got = 0U;
        while (xStreamBufferReceive(s_mic_stream, mic_dst, mic_bytes_needed, 0U) > 0U) {
        }
        osDelay(20U);
        continue;
      }

      if (mic_paused) {
        mic_paused    = false;
        mic_bytes_got = 0U;
        while (xStreamBufferReceive(s_mic_stream, mic_dst, mic_bytes_needed, 0U) > 0U) {
        }
        i2s_audio_bus_log_lock();
        SL_DEBUG_LOG_V2(INFO, "[GEMINI] Speaker done, mic resumed.\r\n");
        i2s_audio_bus_log_unlock();
      }

      size_t n = xStreamBufferReceive(s_mic_stream,
                                      mic_dst + mic_bytes_got,
                                      mic_bytes_needed - mic_bytes_got,
                                      pdMS_TO_TICKS(100));
      mic_bytes_got += n;
      if (mic_bytes_got >= mic_bytes_needed) {
        mic_bytes_got  = 0U;
        sl_status_t st = send_gemini_audio_chunk(s_mic_chunk_pcm, GEMINI_MIC_CHUNK_SAMPLES);
        if (st != SL_STATUS_OK) {
          i2s_audio_bus_log_lock();
          SL_DEBUG_LOG_V2(ERROR, "[GEMINI] Send audio failed: 0x%lx\r\n", (unsigned long)st);
          i2s_audio_bus_log_unlock();
          break;
        }
        s_tx_chunk_count++;
        if (!tx_audio_logged) {
          tx_audio_logged = true;
          i2s_audio_bus_log_lock();
          SL_DEBUG_LOG_V2(INFO, "[GEMINI] Mic audio streaming...\r\n");
          i2s_audio_bus_log_unlock();
        }
      }
    }

    i2s_audio_bus_log_lock();
    SL_DEBUG_LOG_V2(INFO, "[GEMINI] Session ended, reconnecting in %ums...\r\n", (unsigned)GEMINI_CONNECT_RETRY_MS);
    i2s_audio_bus_log_unlock();
    close_gemini_socket();
    osDelay(GEMINI_CONNECT_RETRY_MS);
  }
}

/* ---------------- I2S RX Hook Override ---------------- */

void i2s_rx_on_frame_ready(const int16_t *samples, uint32_t sample_count)
{
  if (!s_setup_complete || s_remote_closed || (s_mic_stream == NULL) || is_speaker_busy()) {
    return;
  }

  int16_t mono[GEMINI_MONO_RX_FRAME_SAMPLES];
  uint32_t mono_count = sample_count / 2U;
  if (mono_count > GEMINI_MONO_RX_FRAME_SAMPLES) {
    mono_count = GEMINI_MONO_RX_FRAME_SAMPLES;
  }

  for (uint32_t i = 0U; i < mono_count; i++) {
    mono[i] = samples[2U * i];
  }

  // Non-blocking push so real-time I2S DMA task never stalls
  (void)xStreamBufferSend(s_mic_stream, mono, mono_count * sizeof(int16_t), 0U);
}

/* ---------------- Public API ---------------- */

sl_status_t gemini_live_task_start(void)
{
  if (s_gemini_tx_thread != NULL) {
    return SL_STATUS_ALREADY_INITIALIZED;
  }

  s_ws_tx_mutex = osMutexNew(NULL);
  if (s_ws_tx_mutex == NULL) {
    return SL_STATUS_ALLOCATION_FAILED;
  }

  s_mic_stream = xStreamBufferCreateStatic(GEMINI_MIC_STREAM_BYTES, 1U, s_mic_stream_storage, &s_mic_stream_struct);
  s_ws_rx_stream =
    xStreamBufferCreateStatic(GEMINI_WS_RX_STREAM_BYTES, 1U, s_ws_rx_stream_storage, &s_ws_rx_stream_struct);
  if ((s_mic_stream == NULL) || (s_ws_rx_stream == NULL)) {
    return SL_STATUS_ALLOCATION_FAILED;
  }

  s_gemini_rx_thread = osThreadNew(gemini_rx_worker, NULL, &s_gemini_rx_attr);
  s_gemini_tx_thread = osThreadNew(gemini_tx_worker, NULL, &s_gemini_tx_attr);
  if ((s_gemini_rx_thread == NULL) || (s_gemini_tx_thread == NULL)) {
    return SL_STATUS_ALLOCATION_FAILED;
  }

  return SL_STATUS_OK;
}

bool gemini_live_is_ready(void)
{
  return (s_ws_connected && s_setup_complete && !s_remote_closed);
}

#else

sl_status_t gemini_live_task_start(void)
{
  return SL_STATUS_OK;
}

bool gemini_live_is_ready(void)
{
  return false;
}

#endif // GEMINI_LIVE_ENABLE
