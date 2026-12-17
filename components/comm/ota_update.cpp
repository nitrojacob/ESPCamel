#include "ota_update.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_system.h"

#include "ca_cert.h"
#include "ws_server.hpp"

static const char *TAG = "rover:ota";

namespace comm {

namespace {

struct OtaTaskArg {
  std::string url;
};

std::atomic<bool> s_ota_running{false};
std::atomic<bool> s_service_started{false};
std::atomic<int> s_client_fd{-1};

void init_status_led() {
  gpio_config_t io_conf = {};
  io_conf.pin_bit_mask = (1ULL << GPIO_NUM_33);
  io_conf.mode = GPIO_MODE_OUTPUT;
  io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
  io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
  io_conf.intr_type = GPIO_INTR_DISABLE;
  gpio_config(&io_conf);
}

void blink_status_led(int count, int on_ms, int off_ms) {
  // GPIO 33 on Ai-Thinker ESP32-CAM is active-low (0 = ON, 1 = OFF).
  for (int i = 0; i < count; ++i) {
    gpio_set_level(GPIO_NUM_33, 0);
    vTaskDelay(pdMS_TO_TICKS(on_ms));
    gpio_set_level(GPIO_NUM_33, 1);
    vTaskDelay(pdMS_TO_TICKS(off_ms));
  }
}

std::string make_status_json(const char *status, const char *message, esp_err_t err = ESP_OK) {
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "status", status);
  if (message) {
    cJSON_AddStringToObject(root, "message", message);
  }
  if (err != ESP_OK) {
    cJSON_AddNumberToObject(root, "err", static_cast<int>(err));
  }
  char *printed = cJSON_PrintUnformatted(root);
  std::string out = printed ? printed : "{}";
  if (printed) {
    cJSON_free(printed);
  }
  cJSON_Delete(root);
  return out;
}

std::string make_version_json() {
  const esp_app_desc_t *desc = esp_app_get_description();
  cJSON *root = cJSON_CreateObject();
  cJSON_AddStringToObject(root, "status", "version");
  cJSON_AddStringToObject(root, "version", desc->version);
  cJSON_AddStringToObject(root, "project", desc->project_name);
  cJSON_AddStringToObject(root, "date", desc->date);
  cJSON_AddStringToObject(root, "time", desc->time);
  cJSON_AddStringToObject(root, "idf_ver", desc->idf_ver);

  char sha_hex[17] = {};
  for (size_t i = 0; i < 8; ++i) {
    std::snprintf(&sha_hex[i * 2], 3, "%02x", desc->app_elf_sha256[i]);
  }
  cJSON_AddStringToObject(root, "sha256", sha_hex);

  char *printed = cJSON_PrintUnformatted(root);
  std::string out = printed ? printed : "{}";
  if (printed) {
    cJSON_free(printed);
  }
  cJSON_Delete(root);
  return out;
}

void send_sync_ws_text(httpd_req_t *req, const std::string &payload) {
  httpd_ws_frame_t out_pkt = {};
  out_pkt.type = HTTPD_WS_TYPE_TEXT;
  out_pkt.payload = reinterpret_cast<uint8_t *>(const_cast<char *>(payload.data()));
  out_pkt.len = payload.size();
  httpd_ws_send_frame(req, &out_pkt);
}

void notify_client_async(const char *status, const char *message, esp_err_t err = ESP_OK) {
  int fd = s_client_fd.load(std::memory_order_acquire);
  if (fd >= 0) {
    comm::ws_server::send_text_async(fd, make_status_json(status, message, err));
  }
}

void on_ws_close(int fd) {
  int expected = fd;
  s_client_fd.compare_exchange_strong(expected, -1, std::memory_order_acq_rel);
}

void ota_task(void *arg) {
  auto *a = static_cast<OtaTaskArg *>(arg);

  init_status_led();
  // Active-low LED ON solid while OTA is downloading/flashing.
  gpio_set_level(GPIO_NUM_33, 0);

  esp_http_client_config_t http_cfg = {};
  http_cfg.url = a->url.c_str();
  http_cfg.cert_pem = ca_cert_pem;
  http_cfg.skip_cert_common_name_check = true;

  esp_https_ota_config_t ota_cfg = {};
  ota_cfg.http_config = &http_cfg;

  ESP_LOGI(TAG, "Starting OTA from URL: %s", a->url.c_str());
  esp_err_t err = esp_https_ota(&ota_cfg);
  if (err == ESP_OK) {
    ESP_LOGI(TAG, "OTA successful, restarting...");
    notify_client_async("success", "OTA successful, restarting...");
    // 5 fast blinks (~1 s) provide clear LED completion feedback and let the
    // queued WebSocket frame flush before rebooting.
    blink_status_led(5, 100, 100);
    esp_restart();
  } else {
    ESP_LOGE(TAG, "OTA failed: %d (%s)", (int)err, esp_err_to_name(err));
    notify_client_async("failed", esp_err_to_name(err), err);
    // 3 slow blinks signal failure on GPIO 33 before turning LED off.
    blink_status_led(3, 250, 250);
    s_ota_running.store(false, std::memory_order_release);
  }

  delete a;
  vTaskDelete(nullptr);
}

bool start_ota_from_url(const std::string &url) {
  if (url.empty()) {
    return false;
  }
  auto *arg = new OtaTaskArg{url};
  BaseType_t res = xTaskCreatePinnedToCore(
      ota_task, "ota_task", 8 * 1024, arg, tskIDLE_PRIORITY + 3, nullptr, tskNO_AFFINITY);
  if (res != pdPASS) {
    delete arg;
    return false;
  }
  return true;
}

esp_err_t ota_ws_handler(httpd_req_t *req) {
  if (req->method == HTTP_GET) {
    int fd = httpd_req_to_sockfd(req);
    if (!s_ota_running.load(std::memory_order_acquire)) {
      s_client_fd.store(fd, std::memory_order_release);
    }
    ESP_LOGI(TAG, "OTA WebSocket client connected (fd=%d)", fd);
    return ESP_OK;
  }

  httpd_ws_frame_t ws_pkt = {};
  esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
  if (ret != ESP_OK) {
    on_ws_close(httpd_req_to_sockfd(req));
    return ret;
  }

  if (ws_pkt.type == HTTPD_WS_TYPE_CLOSE) {
    on_ws_close(httpd_req_to_sockfd(req));
    return ESP_OK;
  }
  if (ws_pkt.len == 0) {
    return ESP_OK;
  }

  std::vector<uint8_t> buf(ws_pkt.len + 1, 0);
  ws_pkt.payload = buf.data();
  ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
  if (ret != ESP_OK) {
    on_ws_close(httpd_req_to_sockfd(req));
    return ret;
  }

  cJSON *json = cJSON_ParseWithLength(reinterpret_cast<const char *>(buf.data()), ws_pkt.len);
  if (!json) {
    send_sync_ws_text(req, make_status_json("error", "Invalid JSON payload", ESP_ERR_INVALID_ARG));
    return ESP_OK;
  }

  cJSON *jcmd = cJSON_GetObjectItemCaseSensitive(json, "cmd");
  if (cJSON_IsString(jcmd) && jcmd->valuestring) {
    if (strcasecmp(jcmd->valuestring, "version") == 0 ||
        strcasecmp(jcmd->valuestring, "get_version") == 0) {
      cJSON_Delete(json);
      send_sync_ws_text(req, make_version_json());
      return ESP_OK;
    }
    if (strcasecmp(jcmd->valuestring, "ota") != 0) {
      cJSON_Delete(json);
      send_sync_ws_text(req, make_status_json("error", "Unsupported command", ESP_ERR_NOT_SUPPORTED));
      return ESP_OK;
    }
  }

  cJSON *jurl = cJSON_GetObjectItemCaseSensitive(json, "url");
  if (!cJSON_IsString(jurl) || !jurl->valuestring || jurl->valuestring[0] == '\0') {
    cJSON_Delete(json);
    send_sync_ws_text(req, make_status_json("error", "Missing 'url' field", ESP_ERR_INVALID_ARG));
    return ESP_OK;
  }

  std::string url(jurl->valuestring);
  cJSON_Delete(json);

  if (s_ota_running.exchange(true, std::memory_order_acq_rel)) {
    send_sync_ws_text(req, make_status_json("error", "OTA already in progress", ESP_ERR_INVALID_STATE));
    return ESP_OK;
  }

  s_client_fd.store(httpd_req_to_sockfd(req), std::memory_order_release);

  if (!start_ota_from_url(url)) {
    s_ota_running.store(false, std::memory_order_release);
    send_sync_ws_text(req, make_status_json("error", "Failed to start OTA task", ESP_ERR_NO_MEM));
    return ESP_OK;
  }

  send_sync_ws_text(req, make_status_json("started", url.c_str()));
  return ESP_OK;
}

} // namespace

void start_ota_service() {
  if (s_service_started.exchange(true)) {
    return;
  }
  comm::ws_server::register_close_callback(on_ws_close);
  if (!comm::ws_server::register_ws_handler("/ota", ota_ws_handler)) {
    s_service_started = false;
    ESP_LOGE(TAG, "Failed to register /ota WebSocket endpoint");
  }
}

} // namespace comm
