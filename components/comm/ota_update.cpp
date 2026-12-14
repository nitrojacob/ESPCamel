#include "ota_update.hpp"

#include <string>
#include <memory>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_err.h"
#include "esp_https_ota.h"
#include "esp_http_client.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include "ca_cert.h"

static const char *TAG = "rover:ota";

struct OtaTaskArg {
  std::string url;
};

static void ota_task(void *arg) {
  OtaTaskArg *a = static_cast<OtaTaskArg *>(arg);
  // set GPIO33 to low before OTA download (user request)
  gpio_config_t io_conf = {};
  // bit mask for GPIO33
  io_conf.pin_bit_mask = (1ULL << GPIO_NUM_33);
  io_conf.mode = GPIO_MODE_OUTPUT;
  io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
  io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
  io_conf.intr_type = GPIO_INTR_DISABLE;
  gpio_config(&io_conf);
  gpio_set_level(GPIO_NUM_33, 0);
  // Prepare HTTP client config for the OTA
  esp_http_client_config_t http_cfg = {};
  http_cfg.url = a->url.c_str();
  http_cfg.cert_pem = ca_cert_pem;

  // Wrap into OTA config
  esp_https_ota_config_t ota_cfg = {};
  ota_cfg.http_config = &http_cfg;

  // Use default cert bundle from IDF; if custom cert is required, extend the
  // http_cfg (e.g., .cert_pem) accordingly.

  esp_err_t err = esp_https_ota(&ota_cfg);
  if (err == ESP_OK) {
    ESP_LOGI(TAG, "OTA successful, restarting...");
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
  } else {
    ESP_LOGE(TAG, "OTA failed: %d", err);
  }

  delete a;
  vTaskDelete(nullptr);
}

bool ota_start_from_url(const char *url) {
  // Minimal validation
  if (!url || url[0] == '\0') return false;
  // allocate arg
  OtaTaskArg *arg = new OtaTaskArg();
  arg->url = std::string(url);
  BaseType_t res = xTaskCreatePinnedToCore(ota_task, "ota_task", 8 * 1024, arg, tskIDLE_PRIORITY + 3, nullptr, tskNO_AFFINITY);
  return (res == pdPASS);
}
