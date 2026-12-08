#ifndef WIFI_TASK_H
#define WIFI_TASK_H

#include "sl_status.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the Wi-Fi Client management RTOS task.
 */
sl_status_t wifi_task_start(void);

/**
 * @brief Returns true once Wi-Fi has joined and obtained a valid DHCP IPv4 address.
 */
bool wifi_task_is_connected(void);

/**
 * @brief Block until Wi-Fi is connected with an IPv4 address or timeout expires.
 */
sl_status_t wifi_task_wait_connected(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif // WIFI_TASK_H
