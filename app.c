/***************************************************************************/ /**
 * @file
 * @brief Application entry orchestrating Wi-Fi, I2S RX (mic), and I2S TX (speaker) tasks
 *******************************************************************************
 * # License
 * <b>Copyright 2022 Silicon Laboratories Inc. www.silabs.com</b>
 *******************************************************************************
 *
 * SPDX-License-Identifier: Zlib
 *
 * The licensor of this software is Silicon Laboratories Inc. Your use of this
 * software is governed by the terms of Silicon Laboratories Inc. Software License.
 *
 ******************************************************************************/

#include "app.h"
#include "gemini_live_task.h"
#include "i2s_audio_bus.h"
#include "i2s_rx_task.h"
#include "i2s_tx_task.h"
#include "sl_utility.h"
#include "wifi_task.h"

void app_init(void)
{
  sl_status_t status = i2s_audio_bus_init();
  if (status != SL_STATUS_OK) {
    SL_DEBUG_LOG_V2(ERROR, "Failed to init shared I2S audio bus: 0x%lx\r\n", (unsigned long)status);
  }

  status = wifi_task_start();
  if (status != SL_STATUS_OK) {
    SL_DEBUG_LOG_V2(ERROR, "Failed to start Wi-Fi task: 0x%lx\r\n", (unsigned long)status);
  }

  status = i2s_rx_task_start();
  if (status != SL_STATUS_OK) {
    SL_DEBUG_LOG_V2(ERROR, "Failed to start I2S RX (mic) task: 0x%lx\r\n", (unsigned long)status);
  }

  status = i2s_tx_task_start();
  if (status != SL_STATUS_OK) {
    SL_DEBUG_LOG_V2(ERROR, "Failed to start I2S TX (speaker) task: 0x%lx\r\n", (unsigned long)status);
  }

  status = gemini_live_task_start();
  if (status != SL_STATUS_OK) {
    SL_DEBUG_LOG_V2(ERROR, "Failed to start Gemini Live task: 0x%lx\r\n", (unsigned long)status);
  }
}
