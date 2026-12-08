#include "wifi_task.h"
#include "audio_config.h"
#include "i2s_audio_bus.h"
#include "sl_net.h"
#include "sl_net_default_values.h"
#include "sl_net_si91x.h"
#include "sl_net_wifi_types.h"
#include "sl_si91x_host_interface.h"
#include "sl_si91x_protocol_types.h"
#include "sl_utility.h"
#include "sl_wifi.h"
#include "sl_wifi_callback_framework.h"
#include "sl_wifi_device.h"
#include "sli_buffer_manager.h"
#include "sli_net_constants.h"
#include "sli_wifi.h"
#include "sli_wifi_constants.h"
#include "sli_wifi_utility.h"
#include "cmsis_os2.h"
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

static osThreadId_t s_wifi_thread_handle     = NULL;
static osEventFlagsId_t s_wifi_event_flags = NULL;
static volatile bool s_wifi_connected      = false;

#define WIFI_FLAG_CONNECTED (1U << 0)

static const osThreadAttr_t s_wifi_thread_attr = {
  .name       = "wifi_task",
  .attr_bits  = 0,
  .cb_mem     = NULL,
  .cb_size    = 0,
  .stack_mem  = NULL,
  .stack_size = WIFI_TASK_STACK_SIZE,
  .priority   = WIFI_TASK_PRIORITY,
  .tz_module  = 0,
};

static sl_status_t network_event_handler(sl_net_event_t event,
                                         sl_status_t status,
                                         void *data,
                                         uint32_t data_length)
{
  UNUSED_PARAMETER(data_length);

  switch (event) {
    case SL_NET_IP_ADDRESS_CHANGE_EVENT: {
      if ((status == SL_STATUS_OK) && (data != NULL)) {
        sl_ip_address_t *ip = (sl_ip_address_t *)data;
        i2s_audio_bus_log_lock();
        SL_DEBUG_LOG_V2(INFO,
                        "IP Address: %u.%u.%u.%u\r\n",
                        ip->ip.v4.bytes[0],
                        ip->ip.v4.bytes[1],
                        ip->ip.v4.bytes[2],
                        ip->ip.v4.bytes[3]);
        i2s_audio_bus_log_unlock();
      }
      break;
    }
    default:
      break;
  }

  return SL_STATUS_OK;
}

static sl_status_t wifi_command_engine_status_handler(sl_wifi_event_t event,
                                                      sl_status_t status_code,
                                                      void *data,
                                                      uint32_t data_length,
                                                      void *optional_arg)
{
  UNUSED_PARAMETER(data_length);
  UNUSED_PARAMETER(optional_arg);
  UNUSED_PARAMETER(data);

  SL_DEBUG_LOG_V2(DEBUG, "Event: 0x%llx\r\n", event);

  if (SL_WIFI_CHECK_IF_EVENT_FAILED(event)) {
    i2s_audio_bus_log_lock();
    SL_DEBUG_LOG_V2(ERROR, "Command engine status: FAILURE 0x%lx\r\n", status_code);
    i2s_audio_bus_log_unlock();
  } else {
    i2s_audio_bus_log_lock();
    SL_DEBUG_LOG_V2(INFO, "Command engine status: SUCCESS 0x%lx\r\n", status_code);
    i2s_audio_bus_log_unlock();
  }

  return SL_STATUS_OK;
}

static void configure_client_dhcp_profile(void)
{
  sl_net_wifi_client_profile_t profile = { 0 };
  if (sl_net_get_profile(SL_NET_WIFI_CLIENT_INTERFACE,
                         SL_NET_DEFAULT_WIFI_CLIENT_PROFILE_ID,
                         &profile)
      == SL_STATUS_OK) {
    profile.ip.host_name                               = NULL;
    profile.ip.dhcp_config.min_discover_retry_interval = 1U;
    profile.ip.dhcp_config.max_discover_retry_interval = 3U;
    profile.ip.dhcp_config.max_discover_retries        = 11U;
    profile.ip.dhcp_config.min_request_retry_interval  = 1U;
    profile.ip.dhcp_config.max_request_retry_interval  = 3U;
    profile.ip.dhcp_config.max_request_retries         = 4U;
    profile.ip.type = SL_IPV4;
    profile.ip.mode = SL_IP_MANAGEMENT_DHCP;
    (void)sl_net_set_profile(SL_NET_WIFI_CLIENT_INTERFACE,
                             SL_NET_DEFAULT_WIFI_CLIENT_PROFILE_ID,
                             &profile);
  }
}

static sl_status_t request_dhcp_broadcast_v4(sl_net_ip_configuration_t *ip_config)
{
  sli_si91x_req_ipv4_params_t ip_req = { 0 };
  sl_wifi_buffer_t *buffer           = NULL;

  ip_req.vap_id                         = SL_WIFI_CLIENT_VAP_ID;
  ip_req.dhcp_mode                      = SLI_NET_DHCP; // Broadcast DHCP offer fallback for mobile hotspots
  ip_req.dhcp_discover_rtr_interval_min = ip_config->dhcp_config.min_discover_retry_interval;
  ip_req.dhcp_request_rtr_interval_min  = ip_config->dhcp_config.min_request_retry_interval;
  ip_req.dhcp_discover_rtr_interval_max = ip_config->dhcp_config.max_discover_retry_interval;
  ip_req.dhcp_request_rtr_interval_max  = ip_config->dhcp_config.max_request_retry_interval;
  ip_req.dhcp_discover_max_retries      = ip_config->dhcp_config.max_discover_retries;
  ip_req.dhcp_request_max_retries       = ip_config->dhcp_config.max_request_retries;

  sl_status_t status = sli_wifi_send_command(SLI_WIFI_REQ_IPCONFV4,
                                             SLI_SI91X_NETWORK_CMD,
                                             &ip_req,
                                             sizeof(sli_si91x_req_ipv4_params_t),
                                             SLI_WIFI_WAIT_FOR_RESPONSE(SLI_WIFI_WAIT_FOR_EVER),
                                             NULL,
                                             (void **)&buffer);
  if (status != SL_STATUS_OK) {
    if (buffer != NULL) {
      (void)sli_buffer_manager_free_buffer(buffer);
    }
    return status;
  }

  sl_wifi_system_packet_t *packet        = (sl_wifi_system_packet_t *)sli_wifi_host_get_buffer_data(buffer, 0, NULL);
  const sli_si91x_rsp_ipv4_params_t *rsp = (const sli_si91x_rsp_ipv4_params_t *)packet->data;
  memcpy(ip_config->ip.v4.ip_address.bytes, (const uint8_t *)rsp->ipaddr, sizeof(sl_ipv4_address_t));
  memcpy(ip_config->ip.v4.netmask.bytes, (const uint8_t *)rsp->netmask, sizeof(sl_ipv4_address_t));
  memcpy(ip_config->ip.v4.gateway.bytes, (const uint8_t *)rsp->gateway, sizeof(sl_ipv4_address_t));
  (void)sli_buffer_manager_free_buffer(buffer);

  sli_wifi_ip_address_info_t ip_info = { 0 };
  ip_info.flags                      = SLI_WIFI_IPV4_AVAILABLE;
  memcpy(ip_info.ipv4_address, ip_config->ip.v4.ip_address.bytes, sizeof(sl_ipv4_address_t));
  return sli_wifi_send_ip_address_info(SL_WIFI_CLIENT_INTERFACE, &ip_info);
}

static void wifi_worker(void *argument)
{
  UNUSED_PARAMETER(argument);

  // Vietnam (VN) maps to SL_WIFI_REGION_EU in WiseConnect (2.4 GHz Ch 1..13, 20 dBm)
  sl_wifi_device_configuration_t wifi_cfg     = sl_wifi_default_client_configuration;
  wifi_cfg.band                               = SL_WIFI_BAND_MODE_2_4GHZ;
  wifi_cfg.region_code                        = SL_WIFI_REGION_EU;
  wifi_cfg.boot_config.custom_feature_bit_map |= SL_SI91X_CUSTOM_FEAT_SOC_CLK_CONFIG_160MHZ;
  wifi_cfg.boot_config.ext_custom_feature_bit_map |=
    (SL_SI91X_EXT_FEAT_SSL_VERSIONS_SUPPORT | SL_SI91X_EXT_FEAT_RSA_KEY_WITH_4096_SUPPORT
     | SL_SI91X_EXT_FEAT_SSL_CERT_WITH_4096_KEY_SUPPORT);
  wifi_cfg.boot_config.ext_tcp_ip_feature_bit_map |=
    (SL_SI91X_EXT_TCP_IP_FEAT_SSL_HEAP_SIZE | SL_SI91X_EXT_TCP_IP_FEAT_SSL_MEMORY_CLOUD
     | SL_SI91X_CONFIG_FEAT_EXTENSION_VALID);

  sl_status_t status = sl_net_init(SL_NET_WIFI_CLIENT_INTERFACE, &wifi_cfg, NULL, network_event_handler);
  if (status == SL_STATUS_SI91X_FEATURE_NOT_AVAILABLE) {
    // FCC-locked modules reject manual region set and auto-adopt the connected AP's country IE
    wifi_cfg.region_code = SL_WIFI_IGNORE_REGION;
    status               = sl_net_init(SL_NET_WIFI_CLIENT_INTERFACE, &wifi_cfg, NULL, network_event_handler);
  }

  sl_wifi_firmware_version_t fw = { 0 };
sl_status_t fw_status = sl_wifi_get_firmware_version(&fw);
i2s_audio_bus_log_lock();
if (fw_status == SL_STATUS_OK) {
  SL_DEBUG_LOG_V2(INFO,
                  "FW: chip=%u rom=%u major=%u minor=%u sec=%u patch=%u cust=%u build=%u\r\n",
                  fw.chip_id, fw.rom_id, fw.major, fw.minor,
                  fw.security_version, fw.patch_num, fw.customer_id, fw.build_num);
} else {
  SL_DEBUG_LOG_V2(ERROR, "Get FW version failed: 0x%lx\r\n", (unsigned long)fw_status);
}
i2s_audio_bus_log_unlock();


  if (status != SL_STATUS_OK) {
    i2s_audio_bus_log_lock();
    SL_DEBUG_LOG_V2(ERROR, "Failed to start Wi-Fi Client interface: 0x%lx\r\n", (unsigned long)status);
    i2s_audio_bus_log_unlock();
  } else {
    sl_wifi_set_callback_v2(SL_WIFI_COMMAND_ENGINE_STATUS_EVENTS, wifi_command_engine_status_handler, NULL);
    configure_client_dhcp_profile();

    i2s_audio_bus_log_lock();
    SL_DEBUG_LOG_V2(INFO,
                    "Wi-Fi Client init OK (SSID=%s, region=VN/EU). Connecting...\r\n",
                    DEFAULT_WIFI_CLIENT_PROFILE_SSID);
    i2s_audio_bus_log_unlock();

    while (1) {
      sl_net_wifi_client_profile_t profile = { 0 };
      status = sl_net_get_profile(SL_NET_WIFI_CLIENT_INTERFACE,
                                  SL_NET_DEFAULT_WIFI_CLIENT_PROFILE_ID,
                                  &profile);
      if (status == SL_STATUS_OK) {
        status = sl_wifi_connect(SL_WIFI_CLIENT_2_4GHZ_INTERFACE, &profile.config, SLI_WIFI_CONNECT_TIMEOUT);
      }
      if (status != SL_STATUS_OK) {
        i2s_audio_bus_log_lock();
        SL_DEBUG_LOG_V2(ERROR,
                        "Wi-Fi join failed (%s): 0x%lx, retrying in 3s...\r\n",
                        DEFAULT_WIFI_CLIENT_PROFILE_SSID,
                        (unsigned long)status);
        i2s_audio_bus_log_unlock();
        osDelay(3000U);
        continue;
      }

      i2s_audio_bus_log_lock();
      SL_DEBUG_LOG_V2(INFO, "Wi-Fi L2 joined (%s)! Requesting DHCP...\r\n", DEFAULT_WIFI_CLIENT_PROFILE_SSID);
      i2s_audio_bus_log_unlock();

      // Let 4G phone hotspot tether/DHCP daemon finish binding the newly associated client
      osDelay(2000U);

      status = sl_si91x_configure_ip_address(&profile.ip, SL_WIFI_CLIENT_VAP_ID);
      if (status != SL_STATUS_OK) {
        i2s_audio_bus_log_lock();
        SL_DEBUG_LOG_V2(ERROR,
                        "DHCP (unicast) failed: 0x%lx, trying broadcast DHCP...\r\n",
                        (unsigned long)status);
        i2s_audio_bus_log_unlock();

        status = request_dhcp_broadcast_v4(&profile.ip);
        if (status != SL_STATUS_OK) {
          SL_DEBUG_LOG_V2(ERROR, "Broadcast DHCP failed: 0x%lx\r\n", (unsigned long)status);
        } else {
          SL_DEBUG_LOG_V2(INFO, "Broadcast DHCP OK\r\n");
        }
      }

      if (status == SL_STATUS_OK) {
        (void)sl_net_set_profile(SL_NET_WIFI_CLIENT_INTERFACE,
                                 SL_NET_DEFAULT_WIFI_CLIENT_PROFILE_ID,
                                 &profile);
        i2s_audio_bus_log_lock();
        SL_DEBUG_LOG_V2(INFO,
                        "Wi-Fi connected (%s) IP: %u.%u.%u.%u GW: %u.%u.%u.%u\r\n",
                        DEFAULT_WIFI_CLIENT_PROFILE_SSID,
                        profile.ip.ip.v4.ip_address.bytes[0],
                        profile.ip.ip.v4.ip_address.bytes[1],
                        profile.ip.ip.v4.ip_address.bytes[2],
                        profile.ip.ip.v4.ip_address.bytes[3],
                        profile.ip.ip.v4.gateway.bytes[0],
                        profile.ip.ip.v4.gateway.bytes[1],
                        profile.ip.ip.v4.gateway.bytes[2],
                        profile.ip.ip.v4.gateway.bytes[3]);
        i2s_audio_bus_log_unlock();
        s_wifi_connected = true;
        if (s_wifi_event_flags != NULL) {
          (void)osEventFlagsSet(s_wifi_event_flags, WIFI_FLAG_CONNECTED);
        }
        break;
      }

      i2s_audio_bus_log_lock();
      SL_DEBUG_LOG_V2(ERROR,
                      "DHCP failed (broadcast): 0x%lx, disconnecting & retrying in 3s...\r\n",
                      (unsigned long)status);
      i2s_audio_bus_log_unlock();

      (void)sl_wifi_disconnect(SL_WIFI_CLIENT_2_4GHZ_INTERFACE);
      osDelay(3000U);
    }
  }

  // FreeRTOS tasks must never return (returning invokes prvTaskExitError and disables interrupts)
  while (1) {
#if defined(SL_CATALOG_POWER_MANAGER_PRESENT)
    sl_power_manager_sleep();
#else
    osDelay(osWaitForever);
#endif
  }
}

sl_status_t wifi_task_start(void)
{
  if (s_wifi_thread_handle != NULL) {
    return SL_STATUS_ALREADY_INITIALIZED;
  }

  if (s_wifi_event_flags == NULL) {
    s_wifi_event_flags = osEventFlagsNew(NULL);
    if (s_wifi_event_flags == NULL) {
      return SL_STATUS_ALLOCATION_FAILED;
    }
  }

  s_wifi_thread_handle = osThreadNew(wifi_worker, NULL, &s_wifi_thread_attr);
  if (s_wifi_thread_handle == NULL) {
    return SL_STATUS_ALLOCATION_FAILED;
  }
  return SL_STATUS_OK;
}

bool wifi_task_is_connected(void)
{
  return s_wifi_connected;
}

sl_status_t wifi_task_wait_connected(uint32_t timeout_ms)
{
  if (s_wifi_connected) {
    return SL_STATUS_OK;
  }
  if (s_wifi_event_flags == NULL) {
    return SL_STATUS_NOT_INITIALIZED;
  }

  uint32_t ticks = (timeout_ms == osWaitForever)
                     ? osWaitForever
                     : ((timeout_ms == 0U) ? 0U : ((timeout_ms * osKernelGetTickFreq() + 999U) / 1000U));
  uint32_t flags = osEventFlagsWait(s_wifi_event_flags, WIFI_FLAG_CONNECTED, osFlagsNoClear | osFlagsWaitAny, ticks);
  if ((flags & osFlagsError) != 0U) {
    return (flags == osFlagsErrorTimeout) ? SL_STATUS_TIMEOUT : SL_STATUS_FAIL;
  }
  return SL_STATUS_OK;
}
