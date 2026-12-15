#include "wifi_conn.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"

#include "logger.hpp"
#include "nvs.hpp"
#include "wifi.hpp"
#include "wifi_ap_prov.hpp"

static const char *TAG = "rover:wifi";

namespace comm {

namespace {

constexpr EventBits_t kWifiConnectedBit = BIT0;
constexpr EventBits_t kWifiFailBit = BIT1;

constexpr TickType_t kStaConnectTimeout = pdMS_TO_TICKS(30000);

EventGroupHandle_t s_wifi_events = nullptr;
esp_netif_t *s_sta_netif = nullptr;
esp_event_handler_instance_t s_sta_any_id = nullptr;
esp_event_handler_instance_t s_sta_got_ip = nullptr;
std::atomic<int> s_retry_num{0};
std::atomic<bool> s_connected{false};
std::atomic<bool> s_stopping{false};

void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    s_connected = false;
    esp_wifi_connect();
  } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
    if (s_stopping) {
      return;
    }
    if (s_connected) {
      s_connected = false;
      esp_wifi_connect();
      return;
    }
    int attempt = s_retry_num.fetch_add(1);
    if (attempt < CONFIG_ESP_MAXIMUM_RETRY) {
      esp_wifi_connect();
    } else if (s_wifi_events) {
      xEventGroupClearBits(s_wifi_events, kWifiConnectedBit);
      xEventGroupSetBits(s_wifi_events, kWifiFailBit);
    }
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    s_retry_num = 0;
    s_connected = true;
    if (s_wifi_events) {
      xEventGroupClearBits(s_wifi_events, kWifiFailBit);
      xEventGroupSetBits(s_wifi_events, kWifiConnectedBit);
    }
  }
}

std::string get_sta_ip() {
  if (!s_sta_netif) {
    return "";
  }
  esp_netif_ip_info_t ip_info{};
  if (esp_netif_get_ip_info(s_sta_netif, &ip_info) != ESP_OK) {
    return "";
  }
  char buf[16];
  std::snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip_info.ip));
  return std::string(buf);
}

void cleanup_sta_handlers() {
  s_stopping = true;
  if (s_sta_any_id) {
    esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s_sta_any_id);
    s_sta_any_id = nullptr;
  }
  if (s_sta_got_ip) {
    esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, s_sta_got_ip);
    s_sta_got_ip = nullptr;
  }
  esp_wifi_stop();
  s_connected = false;
  s_stopping = false;
}

bool try_sta_connect(const WifiCredentials &creds, espp::Logger &logger, std::string &ip_out) {
  auto &wifi = espp::Wifi::get();
  if (!wifi.init()) {
    logger.error("Could not initialize WiFi stack");
    return false;
  }
  s_sta_netif = wifi.get_sta_netif();
  if (!s_sta_netif) {
    logger.error("Could not get STA netif");
    return false;
  }

  s_retry_num = 0;
  s_connected = false;
  s_stopping = false;
  xEventGroupClearBits(s_wifi_events, kWifiConnectedBit | kWifiFailBit);

  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, nullptr, &s_sta_any_id));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, nullptr, &s_sta_got_ip));

  wifi_config_t wifi_config{};
  std::memcpy(wifi_config.sta.ssid, creds.ssid.data(),
              std::min(creds.ssid.size(), sizeof(wifi_config.sta.ssid)));
  if (!creds.password.empty()) {
    std::memcpy(wifi_config.sta.password, creds.password.data(),
                std::min(creds.password.size(), sizeof(wifi_config.sta.password)));
  } else {
    wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;
  }

  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
  ESP_ERROR_CHECK(esp_wifi_start());

  // Use native ESP-IDF hardware auto-rate adaptation (do not call
  // esp_wifi_config_80211_tx_rate) and disable modem sleep for low latency.
  esp_err_t err = esp_wifi_set_ps(WIFI_PS_NONE);
  if (err != ESP_OK) {
    logger.error("Could not disable WiFi power save: {}", err);
  }
  logger.info("Wifi STA started (auto-rate), SSID: {}", creds.ssid);

  TickType_t deadline = xTaskGetTickCount() + kStaConnectTimeout;
  for (;;) {
    TickType_t now = xTaskGetTickCount();
    if (now >= deadline) {
      logger.warn("Timed out waiting for WiFi IP on SSID '{}'", creds.ssid);
      break;
    }

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_events,
        kWifiConnectedBit | kWifiFailBit,
        pdFALSE,
        pdFALSE,
        deadline - now);

    if (bits & kWifiConnectedBit) {
      std::string ip = get_sta_ip();
      if (!ip.empty() && ip != "0.0.0.0") {
        ip_out = std::move(ip);
        return true;
      }
      xEventGroupClearBits(s_wifi_events, kWifiConnectedBit);
      vTaskDelay(pdMS_TO_TICKS(100));
    }

    if (bits & kWifiFailBit) {
      logger.warn("WiFi STA failed to connect to '{}' after {} retries",
                  creds.ssid, CONFIG_ESP_MAXIMUM_RETRY);
      break;
    }

    if (bits == 0) {
      logger.warn("Timed out waiting for WiFi connection on SSID '{}'", creds.ssid);
      break;
    }
  }

  cleanup_sta_handlers();
  return false;
}

} // namespace

std::string wifi_connect(void) {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});

  if (s_connected) {
    std::string existing_ip = get_sta_ip();
    if (!existing_ip.empty() && existing_ip != "0.0.0.0") {
      return existing_ip;
    }
  }

  espp::Nvs nvs;
  std::error_code ec;
  nvs.init(ec);
  if (ec) {
    logger.error("NVS init failed: {}", ec.message());
    ESP_ERROR_CHECK(ESP_FAIL);
  }

  if (!s_wifi_events) {
    s_wifi_events = xEventGroupCreate();
  }

  std::string status_msg;
  for (;;) {
    WifiCredentials creds;
    if (load_wifi_credentials(creds)) {
      std::string ip_address;
      if (try_sta_connect(creds, logger, ip_address)) {
        logger.info("WiFi STA connected, IP address: {}", ip_address);
        return ip_address;
      }
      status_msg = "Failed to connect to '" + creds.ssid + "'. Please re-enter credentials.";
    } else {
      logger.info("No WiFi credentials stored in NVS; starting SoftAP provisioning");
    }

    run_softap_provisioning(status_msg);
    status_msg.clear();
  }
}

} // namespace comm
