#include "motion.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <strings.h>

#include "sdkconfig.h"
#include "logger.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/timers.h"

#include "esp_http_server.h"
#include "cJSON.h"
#include <vector>
#include "wheel.h"
#include "ota_update.hpp"
#include "ws_server.hpp"

static const char *TAG = "rover:motion";

namespace motion {

// Message passed from WebSocket handler or stop timer to the motion task.
struct MotionMsg {
  static constexpr size_t kMaxPayload = 256;
  char payload[kMaxPayload];
  size_t len{0};
  bool from_stop_timer{false};
  // Tracks which WebSocket command sequence armed the stop timer so stale timer
  // expirations queued concurrently on Tmr Svc are ignored if a newer command arrived.
  uint32_t command_seq{0};
};

static QueueHandle_t motion_queue = nullptr;
static std::atomic<uint32_t> s_latest_command_seq{0};
static TimerHandle_t s_stop_timer = nullptr;

static void stop_timer_callback(TimerHandle_t timer) {
  static constexpr const char kStopJson[] = "{\"cmd\":\"stop\"}";
  MotionMsg msg{};
  memcpy(msg.payload, kStopJson, sizeof(kStopJson));
  msg.len = sizeof(kStopJson) - 1;
  msg.from_stop_timer = true;
  msg.command_seq =
      static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pvTimerGetTimerID(timer)));
  if (motion_queue) {
    if (xQueueSend(motion_queue, &msg, 0) != pdTRUE) {
      wheel_update(WHEEL_STOP, 0, 0);
    }
  }
}

static void cancel_pending_stop_timer() {
  if (s_stop_timer != nullptr && xTimerIsTimerActive(s_stop_timer) != pdFALSE) {
    xTimerStop(s_stop_timer, pdMS_TO_TICKS(50));
  }
}

// WebSocket handler: receives text frames (plain text or JSON), pushes to queue,
// and sends back a small JSON ack.
static esp_err_t ws_handler(httpd_req_t *req) {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});
  httpd_ws_frame_t ws_pkt;

  if (req->method == HTTP_GET) {
    logger.info("Handshake done, the new connection was opened");
    return ESP_OK;
  }

  memset(&ws_pkt, 0, sizeof(ws_pkt));
  ws_pkt.type = HTTPD_WS_TYPE_TEXT;

  ws_pkt.payload = nullptr;
  ws_pkt.len = 0;

  // first call with NULL to obtain required length for a single frame
  esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
  if (ret == ESP_OK && ws_pkt.len > 0) {
    // allocate a heap buffer large enough for the entire frame, receive into it,
    // then copy up to MotionMsg::kMaxPayload-1 into the fixed-size msg buffer.
    size_t required = ws_pkt.len;
    MotionMsg msg{};
    uint8_t *cbuf = (uint8_t *)malloc(required + 1);
    if (!cbuf) {
      logger.error("Failed to allocate cbuf of size {}", required + 1);
      return ESP_FAIL;
    }
    ws_pkt.payload = cbuf;
    ws_pkt.len = required;
    ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
    if (ret != ESP_OK) {
      logger.warn("ws recv failed: {}", (int)ret);
      free(cbuf);
      return ESP_FAIL;
    }

    // null-terminate the received buffer and copy into fixed-size msg
    cbuf[ws_pkt.len] = '\0';
    size_t copy_len = (ws_pkt.len > (msg.kMaxPayload - 1)) ? (msg.kMaxPayload - 1) : ws_pkt.len;
    memcpy(msg.payload, cbuf, copy_len);
    msg.payload[copy_len] = '\0';
    msg.len = copy_len;

    // free the heap buffer now that we've copied what we need
    free(cbuf);

    // forward raw payload (copied into msg) to motion task; parsing will be done there
    if (msg.len > 0) {
      if (motion_queue) {
        msg.from_stop_timer = false;
        msg.command_seq = s_latest_command_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (xQueueSend(motion_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
          logger.warn("motion_queue full, dropping message");
        }
      } else {
        logger.warn("motion_queue not created");
      }

      // ack
      cJSON *resp = cJSON_CreateObject();
      cJSON_AddStringToObject(resp, "status", "queued");
      char *resp_str = cJSON_PrintUnformatted(resp);
      httpd_ws_frame_t out_pkt;
      memset(&out_pkt, 0, sizeof(out_pkt));
      out_pkt.type = HTTPD_WS_TYPE_TEXT;
      out_pkt.payload = (uint8_t *)resp_str;
      out_pkt.len = strlen(resp_str);
      httpd_ws_send_frame(req, &out_pkt);
      free(resp_str);
      cJSON_Delete(resp);
    }

    return ESP_OK;
  } else if (ret == ESP_FAIL) {
    // client closed connection
    logger.info("Websocket client closed connection");
    return ESP_OK;
  } else {
    // no data or other error
    logger.warn("ws recv returned {}", (int)ret);
    return ret;
  }
}

// Task to register the /motion WebSocket endpoint and process queued commands.
static void motion_task(void *arg) {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});
  const TickType_t kRetryDelay = pdMS_TO_TICKS(2000);

  if (!motion_queue) {
    motion_queue = xQueueCreate(8, sizeof(MotionMsg));
    if (!motion_queue) {
      logger.error("Failed to create motion_queue");
      vTaskDelete(nullptr);
      return;
    }
  }

  if (!s_stop_timer) {
    s_stop_timer = xTimerCreate(
        "motion_stop",
        pdMS_TO_TICKS(100),
        pdFALSE,
        nullptr,
        stop_timer_callback);
    if (!s_stop_timer) {
      logger.error("Failed to create motion_stop timer");
    }
  }

  while (!comm::ws_server::register_ws_handler("/motion", ws_handler)) {
    logger.error("Failed to register /motion WebSocket handler; retrying...");
    vTaskDelay(kRetryDelay);
  }

  for (;;) {
    MotionMsg msg;
    if (xQueueReceive(motion_queue, &msg, portMAX_DELAY) == pdTRUE) {
      if (msg.from_stop_timer &&
          msg.command_seq != s_latest_command_seq.load(std::memory_order_acquire)) {
        continue;
      }
      cancel_pending_stop_timer();

      std::string payload(msg.payload, msg.len);

      bool parsed = false;
      char cmd_buf[64] = {0};
      bool has_cmd = false;
      int value_int = 0;
      bool has_value = false;
      int speed_int = 100;
      bool has_speed = false;
      int time_ms = 0;
      bool has_time = false;

      cJSON *json = cJSON_ParseWithLength(payload.c_str(), payload.size());
      if (json) {
        cJSON *jcmd = cJSON_GetObjectItemCaseSensitive(json, "cmd");
        if (cJSON_IsString(jcmd) && (jcmd->valuestring != nullptr)) {
          strncpy(cmd_buf, jcmd->valuestring, sizeof(cmd_buf) - 1);
          has_cmd = true;
        }
        cJSON *jval = cJSON_GetObjectItemCaseSensitive(json, "value");
        if (cJSON_IsNumber(jval)) {
          value_int = jval->valueint;
          has_value = true;
        }
        cJSON *jspeed = cJSON_GetObjectItemCaseSensitive(json, "speed");
        if (cJSON_IsNumber(jspeed)) {
          speed_int = jspeed->valueint;
          has_speed = true;
        }
        cJSON *jtime = cJSON_GetObjectItemCaseSensitive(json, "time_ms");
        if (cJSON_IsNumber(jtime)) {
          time_ms = jtime->valueint;
          has_time = true;
        }
        // Special case: ota command expects a 'url' string in the JSON payload.
        if (strcasecmp(cmd_buf, "ota") == 0) {
          cJSON *jurl = cJSON_GetObjectItemCaseSensitive(json, "url");
          if (cJSON_IsString(jurl) && (jurl->valuestring != nullptr)) {
            std::string url(jurl->valuestring);
            logger.info("Starting OTA from URL: {}", url);
            if (!ota_start_from_url(url.c_str())) {
              logger.error("Failed to start OTA task");
            }
          } else {
            logger.warn("OTA command missing 'url' string field");
          }
        }
        if (has_cmd) {
          logger.info("Motion message received: {} val={}({}) speed={}({}) time_ms={}({})",
                      cmd_buf, value_int, has_value ? "set" : "def",
                      speed_int, has_speed ? "set" : "def",
                      time_ms, has_time ? "set" : "def");
          parsed = true;
        }
        cJSON_Delete(json);
      }

      if (parsed) {
        int speed_to_use = has_speed ? speed_int : 100;
        bool is_moving_cmd = false;
        if (strcasecmp(cmd_buf, "forward") == 0) {
          wheel_update(WHEEL_FORWARD, has_value ? value_int : 0, speed_to_use);
          is_moving_cmd = true;
        } else if (strcasecmp(cmd_buf, "backward") == 0) {
          wheel_update(WHEEL_BACKWARD, has_value ? value_int : 0, speed_to_use);
          is_moving_cmd = true;
        } else if (strcasecmp(cmd_buf, "stop") == 0) {
          wheel_update(WHEEL_STOP, 0, 0);
        } else {
          wheel_update(WHEEL_STOP, 0, 0);
        }

        if (is_moving_cmd && time_ms > 0 &&
            msg.command_seq == s_latest_command_seq.load(std::memory_order_acquire)) {
          TickType_t ticks = std::max<TickType_t>(1, pdMS_TO_TICKS(time_ms));
          if (s_stop_timer != nullptr) {
            vTimerSetTimerID(
                s_stop_timer,
                reinterpret_cast<void *>(static_cast<uintptr_t>(msg.command_seq)));
          }
          if (s_stop_timer == nullptr ||
              xTimerChangePeriod(s_stop_timer, ticks, pdMS_TO_TICKS(50)) != pdPASS) {
            logger.error("Failed to arm one-shot stop timer ({} ms); stopping for safety",
                         time_ms);
            cancel_pending_stop_timer();
            wheel_update(WHEEL_STOP, 0, 0);
          }
        }
      }
    }
  }

  vTaskDelete(nullptr);
}

void start_motion_listener(UBaseType_t priority, uint32_t stack_size) {
  BaseType_t res = xTaskCreatePinnedToCore(
      motion_task,
      "motion",
      stack_size,
      nullptr,
      priority,
      nullptr,
      1);
  if (res != pdPASS) {
    espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::ERROR});
    logger.error("Failed to create motion task (xTaskCreatePinnedToCore returned {} )", (int)res);
  }
}

void motion_init(void)
{
  wheel_init();
}

} // namespace motion
