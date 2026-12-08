#include "i2s_rx_task.h"
#include "audio_config.h"
#include "i2s_audio_bus.h"
#include "i2s_tx_task.h"
#include "RTE_Device_917.h"
#include "cmsis_os2.h"
#include "rsi_i2s.h"
#include "rsi_rom_udma_wrapper.h"
#include "rsi_udma_wrapper.h"
#include "sl_si91x_i2s.h"
#include "sl_si91x_i2s_config.h"
#include "sl_utility.h"
#include <stddef.h>
#include <stdlib.h>

extern UDMA_RESOURCES UDMA0_Resources;
extern UDMA_Channel_Info udma0_chnl_info[32];
extern RSI_UDMA_HANDLE_T udmaHandle0;

/** Ping-pong 32-bit hardware RX DMA buffers + unpacked 16-bit PCM output buffer */
static int32_t s_rx_hw_bufs[2][AUDIO_FRAME_SAMPLES];
static int16_t s_rx_pcm_buf[AUDIO_FRAME_SAMPLES];
static volatile uint32_t s_rx_active_idx = 0U;
static volatile uint32_t s_rx_done_idx   = 0U;
static osThreadId_t s_rx_thread_handle   = NULL;

static void i2s0_rx_udma_callback(uint32_t event, uint32_t ch);

static sl_status_t arm_i2s0_rx_dma(int32_t *dst_buf, uint32_t word_count)
{
  RSI_UDMA_CHA_CONFIG_DATA_T dma_ctrl = {
    .transferType       = UDMA_MODE_BASIC,
    .nextBurst          = 0,
    .rPower             = ARBSIZE_1,
    .totalNumOfDMATrans = (word_count - 1U) & 0x03FFU,
    .srcSize            = SRC_SIZE_32,
    .srcInc             = SRC_INC_NONE,
    .dstSize            = DST_SIZE_32,
    .dstInc             = DST_INC_32,
  };

  RSI_UDMA_CHA_CFG_T chnl_cfg = {
    .altStruct       = 0,
    .burstReq        = 1,
    .channelPrioHigh = UDMA0_CHNL_PRIO_LVL,
    .dmaCh           = RTE_I2S0_CHNL_UDMA_RX_CH,
    .periAck         = 0,
    .periphReq       = 0,
    .reqMask         = 0,
  };

  if (UDMAx_ChannelConfigure(&UDMA0_Resources,
                             RTE_I2S0_CHNL_UDMA_RX_CH,
                             (uint32_t)&(I2S0->I2S_RXDMA),
                             (uint32_t)dst_buf,
                             word_count,
                             dma_ctrl,
                             &chnl_cfg,
                             i2s0_rx_udma_callback,
                             udma0_chnl_info,
                             udmaHandle0) == -1) {
    return SL_STATUS_FAIL;
  }

  if (UDMAx_ChannelEnable(RTE_I2S0_CHNL_UDMA_RX_CH, &UDMA0_Resources, udmaHandle0) == -1) {
    return SL_STATUS_FAIL;
  }
  if (UDMAx_DMAEnable(&UDMA0_Resources, udmaHandle0) == -1) {
    return SL_STATUS_FAIL;
  }

  I2S0->CHANNEL_CONFIG[0].I2S_IMR   &= ~F_RXDAM;
  I2S0->CHANNEL_CONFIG[0].I2S_IMR   |= F_RXFOM;
  I2S0->CHANNEL_CONFIG[0].I2S_RFCR_b.RXCHDT = 1;
  I2S0->CHANNEL_CONFIG[0].I2S_RER_b.RXCHEN  = 0x1;
  I2S0->I2S_IRER_b.RXEN                     = 0x1;
  I2S0->I2S_CER_b.CLKEN                     = ENABLE;

  return SL_STATUS_OK;
}

static void i2s0_rx_udma_callback(uint32_t event, uint32_t ch)
{
  (void)ch;
  osThreadId_t tid = s_rx_thread_handle;

  if ((event & UDMA_EVENT_XFER_DONE) != 0U) {
    s_rx_done_idx   = s_rx_active_idx;
    s_rx_active_idx ^= 1U;
    (void)arm_i2s0_rx_dma(s_rx_hw_bufs[s_rx_active_idx], AUDIO_FRAME_SAMPLES);
    if (tid != NULL) {
      (void)osThreadFlagsSet(tid, I2S_BUS_FLAG_RX_DONE);
    }
  }
  if (((event & UDMA_EVENT_ERROR) != 0U) && (tid != NULL)) {
    (void)osThreadFlagsSet(tid, I2S_BUS_FLAG_RX_ERR);
  }
}

static const osThreadAttr_t s_rx_thread_attr = {
  .name       = "i2s_rx",
  .attr_bits  = 0,
  .cb_mem     = NULL,
  .cb_size    = 0,
  .stack_mem  = NULL,
  .stack_size = I2S_RX_TASK_STACK_SIZE,
  .priority   = I2S_RX_TASK_PRIORITY,
  .tz_module  = 0,
};

__attribute__((weak)) void i2s_rx_on_frame_ready(const int16_t *samples, uint32_t sample_count)
{
#if (AUDIO_ENABLE_RX_TO_TX_LOOPBACK == 1)
  (void)i2s_tx_task_submit_frame(samples, sample_count, 0U);
#else
  (void)samples;
  (void)sample_count;
#endif
}

static int32_t s_dc_l_q8 = 0;
static int32_t s_dc_r_q8 = 0;

static int16_t clamp_pcm16(int32_t sample)
{
  if (sample > 32767) {
    return 32767;
  }
  if (sample < -32767) {
    return -32767;
  }
  return (int16_t)sample;
}

static int32_t remove_dc_q8(int32_t raw_sample, int32_t *dc_q8)
{
  *dc_q8 += ((raw_sample * 256) - *dc_q8) / 256;
  return raw_sample - (*dc_q8 / 256);
}

static void i2s_rx_worker(void *argument)
{
  (void)argument;

#if (AUDIO_DEBUG_STATS_ENABLE == 1)
  uint32_t rx_frames = 0U;
#endif
  int32_t peak_l     = 0;
  int32_t peak_r     = 0;

  i2s_audio_bus_register_rx_thread(osThreadGetId());

  s_rx_active_idx    = 0U;
  sl_status_t status = arm_i2s0_rx_dma(s_rx_hw_bufs[s_rx_active_idx], AUDIO_FRAME_SAMPLES);
  if (status != SL_STATUS_OK) {
    i2s_audio_bus_log_lock();
    SL_DEBUG_LOG_V2(ERROR, "I2S RX initial DMA failed: 0x%lx\r\n", (unsigned long)status);
    i2s_audio_bus_log_unlock();
  }

  while (1) {
    uint32_t flags = osThreadFlagsWait(I2S_BUS_FLAG_RX_DONE | I2S_BUS_FLAG_RX_ERR, osFlagsWaitAny, 1000U);
    if (flags == osFlagsErrorTimeout) {
      i2s_audio_bus_log_lock();
      SL_DEBUG_LOG_V2(ERROR, "[I2S_RX] timeout waiting DMA! CLKEN=%u\r\n", (unsigned)I2S0->I2S_CER_b.CLKEN);
      i2s_audio_bus_log_unlock();
      (void)arm_i2s0_rx_dma(s_rx_hw_bufs[s_rx_active_idx], AUDIO_FRAME_SAMPLES);
      continue;
    }
    if ((flags & osFlagsError) != 0U) {
      continue;
    }
    if ((flags & I2S_BUS_FLAG_RX_ERR) != 0U) {
      i2s_audio_bus_log_lock();
      SL_DEBUG_LOG_V2(ERROR, "[I2S_RX] DMA error (flags=0x%lx)\r\n", (unsigned long)flags);
      i2s_audio_bus_log_unlock();
    }

    if ((flags & I2S_BUS_FLAG_RX_DONE) != 0U) {
      const int32_t *hw_buf = s_rx_hw_bufs[s_rx_done_idx];

      // Convert top 16 MSB bits of INMP441 24-bit-in-32-bit slot, strip DC, mix L+R, and apply safe linear gain
      for (uint32_t k = 0U; k < (AUDIO_FRAME_SAMPLES / 2U); k++) {
        int32_t raw_l = (int16_t)(hw_buf[2U * k] >> 16);
        int32_t raw_r = (int16_t)(hw_buf[2U * k + 1U] >> 16);

        int32_t abs_l = (raw_l < 0) ? -raw_l : raw_l;
        int32_t abs_r = (raw_r < 0) ? -raw_r : raw_r;
        if (abs_l > peak_l) {
          peak_l = abs_l;
        }
        if (abs_r > peak_r) {
          peak_r = abs_r;
        }

        int32_t hp_l   = remove_dc_q8(raw_l, &s_dc_l_q8);
        int32_t hp_r   = remove_dc_q8(raw_r, &s_dc_r_q8);
        int32_t mix_in = (hp_l + hp_r) / 2;
        int32_t abs_m  = (mix_in < 0) ? -mix_in : mix_in;

        // Soft noise gate to keep idle room hiss quiet
        if (abs_m < AUDIO_MIC_NOISE_GATE) {
          mix_in /= 4;
        }

        int16_t out_16            = clamp_pcm16(mix_in * AUDIO_MIC_LOOPBACK_GAIN);
        s_rx_pcm_buf[2U * k]      = out_16;
        s_rx_pcm_buf[2U * k + 1U] = out_16;
      }

#if (AUDIO_DEBUG_STATS_ENABLE == 1)
      if ((++rx_frames % AUDIO_DEBUG_LOG_EVERY_FRAMES) == 0U) {
        int16_t raw_l0 = (int16_t)(hw_buf[0] >> 16);
        int16_t raw_r0 = (int16_t)(hw_buf[1] >> 16);
        i2s_audio_bus_log_lock();
        SL_DEBUG_LOG_V2(INFO,
                        "[RX #%lu] L=%d R=%d p=%ld,%ld\r\n",
                        (unsigned long)rx_frames,
                        (int)raw_l0,
                        (int)raw_r0,
                        (long)peak_l,
                        (long)peak_r);
        i2s_audio_bus_log_unlock();
        peak_l = 0;
        peak_r = 0;
      }
#endif
      if (!i2s_tx_task_is_tone_active()) {
        i2s_rx_on_frame_ready(s_rx_pcm_buf, AUDIO_FRAME_SAMPLES);
      }
    }
  }
}

sl_status_t i2s_rx_task_start(void)
{
  if (s_rx_thread_handle != NULL) {
    return SL_STATUS_ALREADY_INITIALIZED;
  }

  sl_status_t status = i2s_audio_bus_init();
  if (status != SL_STATUS_OK) {
    return status;
  }

  s_rx_thread_handle = osThreadNew(i2s_rx_worker, NULL, &s_rx_thread_attr);
  if (s_rx_thread_handle == NULL) {
    return SL_STATUS_ALLOCATION_FAILED;
  }
  return SL_STATUS_OK;
}
