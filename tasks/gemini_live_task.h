#ifndef GEMINI_LIVE_TASK_H
#define GEMINI_LIVE_TASK_H

#include "sl_status.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the Gemini Live API WebSocket TLS client tasks (TX mic stream + RX speaker stream).
 */
sl_status_t gemini_live_task_start(void);

/**
 * @brief Returns true when WebSocket is connected and Gemini setupComplete has been received.
 */
bool gemini_live_is_ready(void);

#ifdef __cplusplus
}
#endif

#endif // GEMINI_LIVE_TASK_H
