#ifndef I2S_TX_TASK_H
#define I2S_TX_TASK_H

#include "sl_status.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize TX queues, shared I2S bus (if needed), and spawn the Speaker I2S TX task.
 */
sl_status_t i2s_tx_task_start(void);

/**
 * @brief Queue a frame of 16-bit PCM samples to play out on the I2S speaker.
 *
 * @param[in] samples       Pointer to 16-bit PCM samples.
 * @param[in] sample_count  Number of 16-bit samples (must be even and <= AUDIO_FRAME_SAMPLES).
 * @param[in] timeout_ms    Max wait time if TX queue is full (0 for non-blocking).
 *
 * @retval SL_STATUS_OK               Frame queued cleanly.
 * @retval SL_STATUS_NOT_INITIALIZED  TX task not started yet.
 * @retval SL_STATUS_INVALID_PARAMETER Invalid pointer, zero/odd length, or exceeds AUDIO_FRAME_SAMPLES.
 * @retval SL_STATUS_FULL             TX buffer pool full within timeout.
 */
sl_status_t i2s_tx_task_submit_frame(const int16_t *samples, uint32_t sample_count, uint32_t timeout_ms);

/**
 * @brief Returns true while startup beep + echo decay tail are active (suppress loopback echo).
 */
bool i2s_tx_task_is_tone_active(void);

/**
 * @brief Returns true while speaker TX queue/DMA is playing or within echo decay holdoff.
 */
bool i2s_tx_task_is_playing(void);

/**
 * @brief Immediately release pre-buffered speaker audio for playback (called on turnComplete/close).
 */
void i2s_tx_task_flush(void);

#ifdef __cplusplus
}
#endif

#endif // I2S_TX_TASK_H
