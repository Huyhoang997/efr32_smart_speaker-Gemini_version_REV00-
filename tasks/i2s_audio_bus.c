#include "i2s_audio_bus.h"
#include "audio_config.h"
#include "SAI.h"
#include "rsi_i2s.h"
#include <stdbool.h>
#include <stddef.h>

static sl_i2s_handle_t s_i2s_handle = NULL;
static bool s_bus_initialized       = false;
static osMutexId_t s_init_mutex     = NULL;
static osMutexId_t s_log_mutex      = NULL;

static volatile osThreadId_t s_rx_thread_id = NULL;
static volatile osThreadId_t s_tx_thread_id = NULL;

/**
 * @brief Fallback central callback if higher-level sl_si91x_i2s_* transfers are used.
 */
static void i2s0_shared_event_handler(uint32_t event)
{
  osThreadId_t rx_tid = s_rx_thread_id;
  osThreadId_t tx_tid = s_tx_thread_id;

  if (rx_tid != NULL) {
    uint32_t rx_flags = 0U;
    if ((event & SL_I2S_RECEIVE_COMPLETE) != 0U) {
      rx_flags |= I2S_BUS_FLAG_RX_DONE;
    }
    if ((event & (SL_I2S_RX_OVERFLOW | SL_I2S_FRAME_ERROR)) != 0U) {
      rx_flags |= I2S_BUS_FLAG_RX_ERR;
    }
    if (rx_flags != 0U) {
      (void)osThreadFlagsSet(rx_tid, rx_flags);
    }
  }

  if (tx_tid != NULL) {
    uint32_t tx_flags = 0U;
    if ((event & SL_I2S_SEND_COMPLETE) != 0U) {
      tx_flags |= I2S_BUS_FLAG_TX_DONE;
    }
    if ((event & (SL_I2S_TX_UNDERFLOW | SL_I2S_FRAME_ERROR)) != 0U) {
      tx_flags |= I2S_BUS_FLAG_TX_ERR;
    }
    if (tx_flags != 0U) {
      (void)osThreadFlagsSet(tx_tid, tx_flags);
    }
  }
}

static sl_status_t configure_i2s_direction(sl_i2s_xfer_type_t direction)
{
  sl_i2s_xfer_config_t cfg = {
    .mode          = SL_I2S_MASTER,
    .protocol      = SL_I2S_PROTOCOL,
    .resolution    = AUDIO_I2S_RESOLUTION,
    .sampling_rate = AUDIO_I2S_SAMPLE_RATE,
    .sync          = SL_I2S_ASYNC,
    .data_size     = AUDIO_I2S_DATA_SIZE,
    .transfer_type = direction,
  };
  return sl_si91x_i2s_config_transmit_receive(s_i2s_handle, &cfg);
}

sl_status_t i2s_audio_bus_init(void)
{
  if (s_bus_initialized) {
    return SL_STATUS_OK;
  }

  if (s_init_mutex == NULL) {
    s_init_mutex = osMutexNew(NULL);
    if (s_init_mutex == NULL) {
      return SL_STATUS_ALLOCATION_FAILED;
    }
  }

  if (s_log_mutex == NULL) {
    s_log_mutex = osMutexNew(NULL);
    if (s_log_mutex == NULL) {
      return SL_STATUS_ALLOCATION_FAILED;
    }
  }

  if (osMutexAcquire(s_init_mutex, osWaitForever) != osOK) {
    return SL_STATUS_FAIL;
  }

  sl_status_t status = SL_STATUS_OK;
  if (!s_bus_initialized) {
    status = sl_si91x_i2s_init(AUDIO_I2S_INSTANCE, &s_i2s_handle);
    if (status == SL_STATUS_OK) {
      status = sl_si91x_i2s_configure_power_mode(s_i2s_handle, SL_I2S_FULL_POWER);
    }
    if (status == SL_STATUS_OK) {
      status = sl_si91x_i2s_register_event_callback(s_i2s_handle, i2s0_shared_event_handler);
    }
    if (status == SL_STATUS_OK) {
      status = configure_i2s_direction(SL_I2S_TRANSMIT);
    }
    if (status == SL_STATUS_OK) {
      status = configure_i2s_direction(AUDIO_I2S_RX_TRANSFER_TYPE);
    }
    if (status == SL_STATUS_OK) {
      // Force un-gated 32-BCLK/channel (64 BCLK/frame) for continuous MAX98357A + INMP441 clocks
      I2S0->I2S_CCR_b.SCLKG = SCLKG_NO_GATE;
      I2S0->I2S_CCR_b.WSS   = WSS_32_CYCLES;
      s_bus_initialized     = true;
    }
  }

  (void)osMutexRelease(s_init_mutex);
  return status;
}

sl_i2s_handle_t i2s_audio_bus_get_handle(void)
{
  return s_i2s_handle;
}

void i2s_audio_bus_register_rx_thread(osThreadId_t thread_id)
{
  s_rx_thread_id = thread_id;
}

void i2s_audio_bus_register_tx_thread(osThreadId_t thread_id)
{
  s_tx_thread_id = thread_id;
}

void i2s_audio_bus_log_lock(void)
{
  if (s_log_mutex != NULL) {
    (void)osMutexAcquire(s_log_mutex, osWaitForever);
  }
}

void i2s_audio_bus_log_unlock(void)
{
  if (s_log_mutex != NULL) {
    (void)osMutexRelease(s_log_mutex);
  }
}
