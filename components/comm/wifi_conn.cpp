#include "wifi_conn.hpp"

#include <memory>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#if CONFIG_ESP32_WIFI_NVS_ENABLED
#include "nvs_flash.h"
#endif

#include "esp_wifi.h"

#include "logger.hpp"
#include "wifi_sta.hpp"

static const char *TAG = "rover:wifi";

namespace comm {

static constexpr EventBits_t kWifiConnectedBit = BIT0;
static constexpr EventBits_t kWifiFailBit = BIT1;

// Persisted at namespace scope so app_main() can return without destroying
// WifiSta and tearing down WiFi.
static std::unique_ptr<espp::WifiSta> s_wifi_sta;
static EventGroupHandle_t s_wifi_events = nullptr;

std::string wifi_connect(void) {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});

  if (s_wifi_sta && s_wifi_sta->is_connected()) {
    std::string existing_ip = s_wifi_sta->get_ip();
    if (!existing_ip.empty() && existing_ip != "0.0.0.0") {
      return existing_ip;
    }
  }

#if CONFIG_ESP32_WIFI_NVS_ENABLED
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);
#endif

  if (!s_wifi_events) {
    s_wifi_events = xEventGroupCreate();
  }
  xEventGroupClearBits(s_wifi_events, kWifiConnectedBit | kWifiFailBit);

  s_wifi_sta = std::make_unique<espp::WifiSta>(espp::WifiSta::Config{
      .ssid = CONFIG_ESP_WIFI_SSID,
      .password = CONFIG_ESP_WIFI_PASSWORD,
      .num_connect_retries = CONFIG_ESP_MAXIMUM_RETRY,
      .on_disconnected =
          []() {
            if (s_wifi_events) {
              xEventGroupClearBits(s_wifi_events, kWifiConnectedBit);
              xEventGroupSetBits(s_wifi_events, kWifiFailBit);
            }
          },
      .on_got_ip =
          [](ip_event_got_ip_t *ip_evt) {
            if (ip_evt && s_wifi_events) {
              xEventGroupClearBits(s_wifi_events, kWifiFailBit);
              xEventGroupSetBits(s_wifi_events, kWifiConnectedBit);
            }
          },
  });
  logger.info("Wifi STA config done, SSID: {}", CONFIG_ESP_WIFI_SSID);

  esp_err_t err = esp_wifi_set_ps(WIFI_PS_NONE);
  if (err != ESP_OK) {
    logger.error("Could not disable WiFi power save: {}", err);
  }

  std::string ip_address;
  for (;;) {
    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events,
        kWifiConnectedBit | kWifiFailBit,
        pdFALSE,
        pdFALSE,
        portMAX_DELAY);

    if (bits & kWifiConnectedBit) {
      ip_address = s_wifi_sta->get_ip();
      if (!ip_address.empty() && ip_address != "0.0.0.0") {
        break;
      }
      xEventGroupClearBits(s_wifi_events, kWifiConnectedBit);
      vTaskDelay(pdMS_TO_TICKS(100));
    }

    if (bits & kWifiFailBit) {
      logger.warn("WiFi connection failed after {} retries; retrying...",
                  CONFIG_ESP_MAXIMUM_RETRY);
      xEventGroupClearBits(s_wifi_events, kWifiFailBit);
      vTaskDelay(pdMS_TO_TICKS(2000));
      s_wifi_sta->connect();
    }
  }

  logger.info("WiFi STA connected, IP address: {}", ip_address);
  return ip_address;
}

} // namespace comm
