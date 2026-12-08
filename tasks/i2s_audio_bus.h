#ifndef I2S_AUDIO_BUS_H
#define I2S_AUDIO_BUS_H

#include "cmsis_os2.h"
#include "sl_si91x_i2s.h"
#include "sl_status.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Thread flags signaled from the I2S0 ISR dispatcher to RX / TX tasks */
#define I2S_BUS_FLAG_RX_DONE    (1U << 0)
#define I2S_BUS_FLAG_RX_ERR     (1U << 1)
#define I2S_BUS_FLAG_TX_DONE    (1U << 0)
#define I2S_BUS_FLAG_TX_ERR     (1U << 1)

/**
 * @brief Initialize the shared I2S0 peripheral once for both RX (mic) and TX (speaker).
 *
 * Safe to call multiple times; subsequent calls return SL_STATUS_OK immediately.
 */
sl_status_t i2s_audio_bus_init(void);

/**
 * @brief Get the initialized shared I2S0 driver handle.
 */
sl_i2s_handle_t i2s_audio_bus_get_handle(void);

/**
 * @brief Register RX and TX thread handles to receive DMA completion flags.
 */
void i2s_audio_bus_register_rx_thread(osThreadId_t thread_id);
void i2s_audio_bus_register_tx_thread(osThreadId_t thread_id);

/**
 * @brief Serialize debug prints across RX and TX audio tasks so UART lines do not interleave.
 */
void i2s_audio_bus_log_lock(void);
void i2s_audio_bus_log_unlock(void);

#ifdef __cplusplus
}
#endif

#endif // I2S_AUDIO_BUS_H
