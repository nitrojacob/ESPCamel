#include <algorithm>
#include <chrono>
#include <functional>
#include <iterator>
#include <thread>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#if CONFIG_ESP32_WIFI_NVS_ENABLED
#include "nvs_flash.h"
#endif

#include "logger.hpp"
#include "task.hpp"
#include "wifi_sta.hpp"

#include "rtsp_client.hpp"
#include "rtsp_server.hpp"

#include "esp_camera.h"
#include "camera.hpp"

#include "motion.hpp"

#ifndef portTICK_RATE_MS
#define portTICK_RATE_MS portTICK_PERIOD_MS
#endif

static const char *TAG = "rover:main";


using namespace std::chrono_literals;
using namespace std::placeholders;

extern "C" void app_main(void) {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});

  logger.info("Rover main started..");
  motion::motion_init();
  if(ESP_OK != init_camera()) {
    return;
  }
  logger.info("Camera initialized");

#if CONFIG_ESP32_WIFI_NVS_ENABLED
  // Initialize NVS
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);
#endif

  std::string ip_address;
  // Start WiFi in Station (STA) mode
  espp::WifiSta wifi_sta({.ssid = CONFIG_ESP_WIFI_SSID,
                         .password = CONFIG_ESP_WIFI_PASSWORD});
  logger.info("Wifi STA config done, SSID: {}", CONFIG_ESP_WIFI_SSID);

  esp_err_t err = esp_wifi_set_ps(WIFI_PS_NONE);
  if (err != ESP_OK) {
    logger.error("Could not disable WiFi power save: {}", err);
  }


  ip_address = wifi_sta.get_ip();
  // Wait briefly for the STA to connect and obtain its IP
  for (int i = 0; i < 50 && ip_address.empty(); ++i) {
    if (wifi_sta.is_connected()) {
      ip_address = wifi_sta.get_ip();
    }
    if (ip_address.empty()) {
      std::this_thread::sleep_for(100ms);
    }
  }
  logger.info("WiFi STA started, IP address: {}", ip_address);

  // Start camera task which will host the RTSP server and stream frames.
  const int server_port = CONFIG_RTSP_SERVER_PORT;
  start_camera_task(tskIDLE_PRIORITY + 1, 8192, ip_address, server_port);

  // start the motion websocket listener task (separate FreeRTOS task)
  motion::start_motion_listener(tskIDLE_PRIORITY + 5, 8192);

  // Camera task will stream frames in the background.
  // main can proceed to other work (motion task runs separately).

  // Prevent app_main from returning. Returning would run destructors for
  // stack-local C++ objects (for example the WifiSta instance) which will
  // deinitialize WiFi. Instead, block this task forever so the app keeps
  // running and background FreeRTOS tasks stay alive.
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(10000));
  }
}
