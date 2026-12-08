#ifndef I2S_RX_TASK_H
#define I2S_RX_TASK_H

#include "sl_status.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize shared I2S bus (if needed) and spawn the I2S RX (mic) RTOS task.
 */
sl_status_t i2s_rx_task_start(void);

/**
 * @brief Application hook invoked whenever a full DMA frame of RX PCM samples arrives.
 *
 * Weakly defined in i2s_rx_task.c; override in another file to forward mic audio to Wi-Fi.
 */
void i2s_rx_on_frame_ready(const int16_t *samples, uint32_t sample_count);

#ifdef __cplusplus
}
#endif

#endif // I2S_RX_TASK_H
