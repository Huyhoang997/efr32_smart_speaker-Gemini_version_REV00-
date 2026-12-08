#include "i2s_tx_task.h"
#include "audio_config.h"
#include "i2s_audio_bus.h"
#include "RTE_Device_917.h"
#include "cmsis_os2.h"
#include "rsi_i2s.h"
#include "rsi_rom_udma_wrapper.h"
#include "rsi_udma_wrapper.h"
#include "sl_core.h"
#include "sl_si91x_i2s.h"
#include "sl_si91x_i2s_config.h"
#include "sl_utility.h"
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

extern UDMA_RESOURCES UDMA0_Resources;
extern UDMA_Channel_Info udma0_chnl_info[32];
extern RSI_UDMA_HANDLE_T udmaHandle0;

#define AUDIO_TX_MONO_FRAME_SAMPLES (AUDIO_FRAME_SAMPLES / 2U)

/** Software ring buffer for incoming mono 16-bit PCM frames (zero CMSIS queue heap overhead) */
static int16_t s_tx_pool[AUDIO_TX_QUEUE_DEPTH][AUDIO_TX_MONO_FRAME_SAMPLES];
static uint16_t s_tx_sample_counts[AUDIO_TX_QUEUE_DEPTH];
static volatile uint32_t s_tx_ring_head  = 0U;
static volatile uint32_t s_tx_ring_tail  = 0U;
static volatile uint32_t s_tx_ring_count = 0U;
static osSemaphoreId_t s_tx_free_sem     = NULL;
static osMutexId_t s_tx_writer_mutex     = NULL;
static osThreadId_t s_tx_thread_handle   = NULL;

/** Continuous 32-bit hardware ping-pong TX DMA buffers + constant silence buffer */
static int32_t s_tx_hw_bufs[2][AUDIO_FRAME_SAMPLES];
static int32_t s_tx_silence_buf[AUDIO_FRAME_SAMPLES];
static volatile uint32_t s_tx_active_hw_idx = 0U;
static volatile uint32_t s_tx_fill_hw_idx   = 1U;
static volatile bool s_tx_hw_ready[2]       = { false, false };
static volatile uint32_t s_tx_dma_count     = 0U;
static volatile bool s_tone_active          = (AUDIO_STARTUP_BEEP_ENABLE == 1);
static volatile bool s_tx_playing           = false;
static volatile bool s_tx_turn_flushed      = false;
static volatile uint32_t s_tx_last_audio_ms = 0U;

static void i2s0_tx_udma_callback(uint32_t event, uint32_t ch);

static sl_status_t arm_i2s0_tx_dma(const int32_t *src_buf, uint32_t word_count)
{
  RSI_UDMA_CHA_CONFIG_DATA_T dma_ctrl = {
    .transferType       = UDMA_MODE_BASIC,
    .nextBurst          = 0,
    .rPower             = ARBSIZE_4,
    .totalNumOfDMATrans = (word_count - 1U) & 0x03FFU,
    .srcSize            = SRC_SIZE_32,
    .srcInc             = SRC_INC_32,
    .dstSize            = DST_SIZE_32,
    .dstInc             = DST_INC_NONE,
  };

  RSI_UDMA_CHA_CFG_T chnl_cfg = {
    .altStruct       = 0,
    .burstReq        = 1,
    .channelPrioHigh = UDMA0_CHNL_PRIO_LVL,
    .dmaCh           = RTE_I2S0_CHNL_UDMA_TX_CH,
    .periAck         = 0,
    .periphReq       = 0,
    .reqMask         = 0,
  };

  // Match SDK I2S_Send() order: set TX threshold, unmask TX FIFO empty, and enable channel before UDMA arm
  I2S0->CHANNEL_CONFIG[0].I2S_TXFCR_b.TXCHET = 0;
  I2S0->CHANNEL_CONFIG[0].I2S_IMR           &= ~F_TXFEM;
  I2S0->CHANNEL_CONFIG[0].I2S_IMR           |= F_TXFOM;
  I2S0->CHANNEL_CONFIG[0].I2S_TER_b.TXCHEN   = 0x1;

  if (UDMAx_ChannelConfigure(&UDMA0_Resources,
                             RTE_I2S0_CHNL_UDMA_TX_CH,
                             (uint32_t)src_buf,
                             (uint32_t)&(I2S0->I2S_TXDMA),
                             word_count,
                             dma_ctrl,
                             &chnl_cfg,
                             i2s0_tx_udma_callback,
                             udma0_chnl_info,
                             udmaHandle0) == -1) {
    return SL_STATUS_FAIL;
  }

  if (UDMAx_ChannelEnable(RTE_I2S0_CHNL_UDMA_TX_CH, &UDMA0_Resources, udmaHandle0) == -1) {
    return SL_STATUS_FAIL;
  }
  if (UDMAx_DMAEnable(&UDMA0_Resources, udmaHandle0) == -1) {
    return SL_STATUS_FAIL;
  }

  I2S0->I2S_IER_b.IEN   = 0x1;
  I2S0->I2S_ITER_b.TXEN = 0x1;
  I2S0->I2S_CER_b.CLKEN = ENABLE;

  return SL_STATUS_OK;
}

static sl_status_t reset_and_arm_i2s0_tx_dma(const int32_t *src_buf, uint32_t word_count)
{
  (void)UDMAx_ChannelDisable(RTE_I2S0_CHNL_UDMA_TX_CH, &UDMA0_Resources, udmaHandle0);
  I2S0->I2S_ITER_b.TXEN                     = 0x0;
  I2S0->CHANNEL_CONFIG[0].I2S_TER_b.TXCHEN  = 0x0;
  I2S0->CHANNEL_CONFIG[0].I2S_TFF_b.TXCHFR  = 0x1;
  I2S0->I2S_RTXDMA_b.RTXDMA                 = 0x1;
  return arm_i2s0_tx_dma(src_buf, word_count);
}

/**
 * @brief Immediately re-arm TX DMA inside ISR so BCLK/LRC never stop or glitch for MAX98357A.
 */
static void i2s0_tx_udma_callback(uint32_t event, uint32_t ch)
{
  (void)ch;
  osThreadId_t tid = s_tx_thread_handle;

  if ((event & UDMA_EVENT_XFER_DONE) != 0U) {
    s_tx_dma_count++;
    uint32_t next_idx = s_tx_active_hw_idx ^ 1U;
    s_tx_fill_hw_idx  = s_tx_active_hw_idx;

    if (s_tx_hw_ready[next_idx]) {
      s_tx_hw_ready[next_idx] = false;
      s_tx_active_hw_idx      = next_idx;
      (void)arm_i2s0_tx_dma(s_tx_hw_bufs[next_idx], AUDIO_FRAME_SAMPLES);
    } else {
      // Keep continuous clock + silence running when queue is idle
      s_tx_active_hw_idx = next_idx;
      (void)arm_i2s0_tx_dma(s_tx_silence_buf, AUDIO_FRAME_SAMPLES);
    }

    if (tid != NULL) {
      (void)osThreadFlagsSet(tid, I2S_BUS_FLAG_TX_DONE);
    }
  }
  if (((event & UDMA_EVENT_ERROR) != 0U) && (tid != NULL)) {
    (void)osThreadFlagsSet(tid, I2S_BUS_FLAG_TX_ERR);
  }
}

static const osThreadAttr_t s_tx_thread_attr = {
  .name       = "i2s_tx",
  .attr_bits  = 0,
  .cb_mem     = NULL,
  .cb_size    = 0,
  .stack_mem  = NULL,
  .stack_size = I2S_TX_TASK_STACK_SIZE,
  .priority   = I2S_TX_TASK_PRIORITY,
  .tz_module  = 0,
};

static uint32_t ms_to_ticks(uint32_t timeout_ms)
{
  if (timeout_ms == osWaitForever) {
    return osWaitForever;
  }
  if (timeout_ms == 0U) {
    return 0U;
  }
  uint32_t freq  = osKernelGetTickFreq();
  uint32_t ticks = (timeout_ms * freq + 999U) / 1000U;
  return (ticks == 0U) ? 1U : ticks;
}

static void pack_mono_pcm16_to_i2s32(int32_t *dst, const int16_t *mono_src, uint32_t mono_sample_count)
{
  if (mono_sample_count > AUDIO_TX_MONO_FRAME_SAMPLES) {
    mono_sample_count = AUDIO_TX_MONO_FRAME_SAMPLES;
  }
  for (uint32_t i = 0U; i < mono_sample_count; i++) {
    int32_t word   = ((int32_t)mono_src[i]) << 16;
    dst[2U * i]    = word;
    dst[2U * i + 1U] = word;
  }
  for (uint32_t i = mono_sample_count * 2U; i < AUDIO_FRAME_SAMPLES; i++) {
    dst[i] = 0;
  }
}

#if (AUDIO_STARTUP_BEEP_ENABLE == 1)
static void queue_startup_test_beep(void)
{
  // 440 Hz sine wave copied to both L & R channels (125 buffers * 8 ms = 1.0 s)
  int16_t beep_buf[AUDIO_TX_MONO_FRAME_SAMPLES];
  const float two_pi_f_fs = 6.2831853f * 440.0f / 16000.0f;
  float phase             = 0.0f;

#if (AUDIO_DEBUG_STATS_ENABLE == 1)
  i2s_audio_bus_log_lock();
  SL_DEBUG_LOG_V2(INFO, "[I2S_TX] Playing 440 Hz startup speaker test tone...\r\n");
  i2s_audio_bus_log_unlock();
#endif

  for (uint32_t blk = 0U; blk < 125U; blk++) {
    for (uint32_t i = 0U; i < AUDIO_TX_MONO_FRAME_SAMPLES; i++) {
      beep_buf[i] = (int16_t)(12000.0f * sinf(phase));
      phase += two_pi_f_fs;
      if (phase >= 6.2831853f) {
        phase -= 6.2831853f;
      }
    }

    uint32_t flags = osThreadFlagsWait(I2S_BUS_FLAG_TX_DONE | I2S_BUS_FLAG_TX_ERR, osFlagsWaitAny, 200U);
    if ((flags & osFlagsError) != 0U) {
      i2s_audio_bus_log_lock();
      SL_DEBUG_LOG_V2(ERROR, "[I2S_TX] Startup beep DMA timeout\r\n");
      i2s_audio_bus_log_unlock();
      break;
    }

    uint32_t idx = s_tx_fill_hw_idx;
    pack_mono_pcm16_to_i2s32(s_tx_hw_bufs[idx], beep_buf, AUDIO_TX_MONO_FRAME_SAMPLES);
    s_tx_hw_ready[idx] = true;
  }

#if (AUDIO_DEBUG_STATS_ENABLE == 1)
  i2s_audio_bus_log_lock();
  SL_DEBUG_LOG_V2(INFO, "[I2S_TX] Startup tone done.\r\n");
  i2s_audio_bus_log_unlock();
#endif
}
#endif

static void i2s_tx_worker(void *argument)
{
  (void)argument;

  bool playback_active         = false;
  uint32_t idle_empty_ms       = 0U;
  uint32_t turn_played_frames  = 0U;
  uint32_t turn_underrun_ticks = 0U;
#if (AUDIO_DEBUG_STATS_ENABLE == 1)
  uint32_t audio_frames_played = 0U;
#endif

  i2s_audio_bus_register_tx_thread(osThreadGetId());

  s_tx_active_hw_idx = 0U;
  s_tx_fill_hw_idx   = 1U;
  s_tx_hw_ready[0]   = false;
  s_tx_hw_ready[1]   = false;

  if (reset_and_arm_i2s0_tx_dma(s_tx_silence_buf, AUDIO_FRAME_SAMPLES) != SL_STATUS_OK) {
    SL_DEBUG_LOG_V2(ERROR, "[I2S_TX] Initial TX DMA start failed!\r\n");
  }

#if (AUDIO_STARTUP_BEEP_ENABLE == 1)
  s_tone_active = true;
  queue_startup_test_beep();
  // Let speaker beep echo decay and drain any stale RX frames before enabling mic loopback
  osDelay(ms_to_ticks(120U));
  CORE_irqState_t irq_state = CORE_EnterAtomic();
  uint32_t drained          = s_tx_ring_count;
  s_tx_ring_head            = 0U;
  s_tx_ring_tail            = 0U;
  s_tx_ring_count           = 0U;
  CORE_ExitAtomic(irq_state);
  for (uint32_t d = 0U; d < drained; d++) {
    (void)osSemaphoreRelease(s_tx_free_sem);
  }
  s_tone_active = false;
#endif

  while (1) {
    uint32_t flags = osThreadFlagsWait(I2S_BUS_FLAG_TX_DONE | I2S_BUS_FLAG_TX_ERR, osFlagsWaitAny, 500U);
    if (flags == osFlagsErrorTimeout) {
      i2s_audio_bus_log_lock();
      SL_DEBUG_LOG_V2(ERROR,
                      "[I2S_TX] DMA timeout! ISR=0x%lx IMR=0x%lx ITER=%lu Re-arming...\r\n",
                      (unsigned long)I2S0->CHANNEL_CONFIG[0].I2S_ISR,
                      (unsigned long)I2S0->CHANNEL_CONFIG[0].I2S_IMR,
                      (unsigned long)I2S0->I2S_ITER);
      i2s_audio_bus_log_unlock();
      (void)reset_and_arm_i2s0_tx_dma(s_tx_silence_buf, AUDIO_FRAME_SAMPLES);
      continue;
    }
    if (((flags & osFlagsError) == 0U) && ((flags & I2S_BUS_FLAG_TX_ERR) != 0U)) {
      i2s_audio_bus_log_lock();
      SL_DEBUG_LOG_V2(ERROR, "[I2S_TX] DMA error (flags=0x%lx)\r\n", (unsigned long)flags);
      i2s_audio_bus_log_unlock();
    }

    // Buffer until turnComplete flush, 2.24s deep pre-buffer, or 500ms RX stall fallback
    bool turn_flushed = s_tx_turn_flushed;
    uint32_t queued   = s_tx_ring_count;
    if (!playback_active) {
      if ((queued > 0U)
          && ((queued >= AUDIO_TX_PREBUFFER_FRAMES) || turn_flushed
              || ((osKernelGetTickCount() - s_tx_last_audio_ms) >= AUDIO_TX_PREBUFFER_FLUSH_MS))) {
        playback_active   = true;
        s_tx_turn_flushed = false;
        idle_empty_ms     = 0U;
      } else if ((queued == 0U) && turn_flushed) {
        s_tx_turn_flushed = false;
      }
    }

    // Check if an audio frame is waiting; if so, pack it into the free hardware half-buffer
    if (playback_active && (queued > 0U)) {
      uint32_t read_idx   = s_tx_ring_head;
      uint32_t mono_count = s_tx_sample_counts[read_idx];
      uint32_t fill_idx   = s_tx_fill_hw_idx;
      idle_empty_ms       = 0U;
      turn_played_frames++;
      s_tx_last_audio_ms  = osKernelGetTickCount();
      s_tx_playing        = true;
#if (AUDIO_DEBUG_STATS_ENABLE == 1)
      int16_t tx_l0   = s_tx_pool[read_idx][0];
      int16_t tx_r0   = tx_l0;
      int32_t tx_peak = 0;
      for (uint32_t i = 0U; i < mono_count; i++) {
        int32_t s = s_tx_pool[read_idx][i];
        int32_t a = (s < 0) ? -s : s;
        if (a > tx_peak) {
          tx_peak = a;
        }
      }
#endif
      pack_mono_pcm16_to_i2s32(s_tx_hw_bufs[fill_idx], s_tx_pool[read_idx], mono_count);
      s_tx_hw_ready[fill_idx] = true;

      CORE_irqState_t irq_state = CORE_EnterAtomic();
      s_tx_ring_head            = (read_idx + 1U) % AUDIO_TX_QUEUE_DEPTH;
      if (s_tx_ring_count > 0U) {
        s_tx_ring_count--;
      }
      queued = s_tx_ring_count;
      CORE_ExitAtomic(irq_state);

      (void)osSemaphoreRelease(s_tx_free_sem);

#if (AUDIO_DEBUG_STATS_ENABLE == 1)
      if ((++audio_frames_played % AUDIO_DEBUG_LOG_EVERY_FRAMES) == 0U) {
        i2s_audio_bus_log_lock();
        SL_DEBUG_LOG_V2(INFO,
                        "[TX #%lu] L=%d R=%d p=%ld\r\n",
                        (unsigned long)audio_frames_played,
                        (int)tx_l0,
                        (int)tx_r0,
                        (long)tx_peak);
        i2s_audio_bus_log_unlock();
      }
#endif
    } else if (playback_active && (queued == 0U)) {
      turn_underrun_ticks++;
      idle_empty_ms += 8U;
      if (idle_empty_ms >= AUDIO_TX_IDLE_RESET_MS) {
        uint32_t reset_ticks = AUDIO_TX_IDLE_RESET_MS / 8U;
        uint32_t mid_gaps    = (turn_underrun_ticks > reset_ticks) ? (turn_underrun_ticks - reset_ticks) : 0U;
        i2s_audio_bus_log_lock();
        SL_DEBUG_LOG_V2(INFO,
                        "[I2S_TX] Turn: played=%lu (%lums), mid_underruns=%lu (%lums)\r\n",
                        (unsigned long)turn_played_frames,
                        (unsigned long)(turn_played_frames * 8U),
                        (unsigned long)mid_gaps,
                        (unsigned long)(mid_gaps * 8U));
        i2s_audio_bus_log_unlock();
        playback_active     = false;
        s_tx_turn_flushed   = false;
        idle_empty_ms       = 0U;
        turn_played_frames  = 0U;
        turn_underrun_ticks = 0U;
      }
    }

    if (s_tx_playing && (queued == 0U) && !s_tx_hw_ready[0] && !s_tx_hw_ready[1]) {
      if ((osKernelGetTickCount() - s_tx_last_audio_ms) >= AUDIO_TX_MIC_HOLDOFF_MS) {
        s_tx_playing = false;
      }
    }
  }
}

sl_status_t i2s_tx_task_start(void)
{
  if (s_tx_thread_handle != NULL) {
    return SL_STATUS_ALREADY_INITIALIZED;
  }

  sl_status_t status = i2s_audio_bus_init();
  if (status != SL_STATUS_OK) {
    return status;
  }

  memset(s_tx_silence_buf, 0, sizeof(s_tx_silence_buf));
  s_tx_ring_head  = 0U;
  s_tx_ring_tail  = 0U;
  s_tx_ring_count = 0U;

  s_tx_free_sem     = osSemaphoreNew(AUDIO_TX_QUEUE_DEPTH, AUDIO_TX_QUEUE_DEPTH, NULL);
  s_tx_writer_mutex = osMutexNew(NULL);
  if ((s_tx_free_sem == NULL) || (s_tx_writer_mutex == NULL)) {
    return SL_STATUS_ALLOCATION_FAILED;
  }

  s_tx_thread_handle = osThreadNew(i2s_tx_worker, NULL, &s_tx_thread_attr);
  if (s_tx_thread_handle == NULL) {
    return SL_STATUS_ALLOCATION_FAILED;
  }
  return SL_STATUS_OK;
}

sl_status_t i2s_tx_task_submit_frame(const int16_t *samples, uint32_t sample_count, uint32_t timeout_ms)
{
  if ((s_tx_free_sem == NULL) || (s_tx_writer_mutex == NULL) || (s_tx_thread_handle == NULL)) {
    return SL_STATUS_NOT_INITIALIZED;
  }
  if ((samples == NULL) || (sample_count == 0U) || (sample_count > AUDIO_FRAME_SAMPLES) || ((sample_count % 2U) != 0U)) {
    return SL_STATUS_INVALID_PARAMETER;
  }

  if (osSemaphoreAcquire(s_tx_free_sem, ms_to_ticks(timeout_ms)) != osOK) {
    return SL_STATUS_FULL;
  }

  if (osMutexAcquire(s_tx_writer_mutex, osWaitForever) != osOK) {
    (void)osSemaphoreRelease(s_tx_free_sem);
    return SL_STATUS_FAIL;
  }

  uint32_t write_idx  = s_tx_ring_tail;
  uint32_t mono_count = sample_count / 2U;
  for (uint32_t i = 0U; i < mono_count; i++) {
    s_tx_pool[write_idx][i] = samples[2U * i];
  }
  s_tx_sample_counts[write_idx] = (uint16_t)mono_count;

  CORE_irqState_t irq_state = CORE_EnterAtomic();
  s_tx_ring_tail            = (write_idx + 1U) % AUDIO_TX_QUEUE_DEPTH;
  s_tx_ring_count++;
  s_tx_last_audio_ms = osKernelGetTickCount();
  s_tx_playing       = true;
  CORE_ExitAtomic(irq_state);

  (void)osMutexRelease(s_tx_writer_mutex);
  return SL_STATUS_OK;
}

bool i2s_tx_task_is_tone_active(void)
{
  return s_tone_active;
}

bool i2s_tx_task_is_playing(void)
{
  return s_tx_playing;
}

void i2s_tx_task_flush(void)
{
  if (s_tx_ring_count > 0U) {
    s_tx_turn_flushed = true;
  }
}
