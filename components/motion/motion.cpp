#include "motion.hpp"

#include <array>
#include <charconv>
#include <cstring>
#include <strings.h>

#include "sdkconfig.h"
#include "logger.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "esp_http_server.h"
#include "cJSON.h"
#include <vector>
#include "wheel.h"
#include "ota_update.hpp"

#if defined(CONFIG_DOWNSTREAM_PORT)
static constexpr int kDownstreamPort = CONFIG_DOWNSTREAM_PORT;
#else
// If the project does not provide a config for the downstream port, use 9000.
static constexpr int kDownstreamPort = 9000;
#endif

static const char *TAG = "rover:motion";

namespace motion {

// Message passed from WebSocket handler to the motion task. Contains the raw
// payload (text or JSON). Motion task will parse and act on it.
struct MotionMsg {
  static constexpr size_t kMaxPayload = 256;
  char payload[kMaxPayload];
  size_t len{0};
};

static QueueHandle_t motion_queue = nullptr;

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

// Task to start the http server which hosts the websocket endpoint. The task
// will retry starting the server on failure and never exit.
static void motion_task(void *arg) {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});
  const TickType_t kShortBackoff = pdMS_TO_TICKS(200);
  const TickType_t kLongBackoff = pdMS_TO_TICKS(2000);

  for (;;) {
    logger.info("Starting HTTP/WebSocket server on port {}", kDownstreamPort);
    httpd_handle_t server = nullptr;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = kDownstreamPort;
    esp_err_t ret = httpd_start(&server, &config);
    if (ret != ESP_OK) {
      logger.error("httpd_start failed: {}. retrying...", (int)ret);
      vTaskDelay(kLongBackoff);
      continue;
    }

    // register websocket URI
    httpd_uri_t ws_uri = {};
    ws_uri.uri = "/motion";
    ws_uri.method = HTTP_GET;
    ws_uri.handler = ws_handler;
    ws_uri.user_ctx = nullptr;
    ws_uri.is_websocket = true;
    ret = httpd_register_uri_handler(server, &ws_uri);
    if (ret != ESP_OK) {
      logger.error("register ws handler failed: {}. shutting down server and retrying...", (int)ret);
      httpd_stop(server);
      vTaskDelay(kLongBackoff);
      continue;
    }

    // server started successfully; sleep here — httpd handles the connections.
    // create queue for motion messages
    if (!motion_queue) {
      motion_queue = xQueueCreate(8, sizeof(MotionMsg));
      if (!motion_queue) {
        logger.error("Failed to create motion_queue");
      }
    }

    // processing loop: dequeue messages, parse JSON/plain-text, and log cmd/value
    while (server) {
      MotionMsg msg;
      if (motion_queue && xQueueReceive(motion_queue, &msg, kLongBackoff) == pdTRUE) {
        std::string payload(msg.payload, msg.len);

        bool parsed = false;
        char cmd_buf[64] = {0};
        bool has_cmd = false;
        int value_int = 0;
        bool has_value = false;
        int speed_int = 100;
        bool has_speed = false;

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
          // Special case: ota command expects a 'url' string in the JSON payload.
          if (strcasecmp(cmd_buf, "ota") == 0) {
            // try to parse url from payload JSON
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
            if (has_value && has_speed) {
              logger.info("Motion message received: {} {} speed={}", cmd_buf, value_int, speed_int);
            } else if (has_value) {
              logger.info("Motion message received: {} {}", cmd_buf, value_int);
            } else if (has_speed) {
              logger.info("Motion message received: {} speed={}", cmd_buf, speed_int);
            } else {
              logger.info("Motion message received: {}", cmd_buf);
            }
            parsed = true;
          }
          cJSON_Delete(json);
        }

        if (parsed) {
          // Map known command strings to wheel API. If unknown, stop.
          int speed_to_use = has_speed ? speed_int : 100;
          if (strcasecmp(cmd_buf, "forward") == 0) {
            wheel_update(WHEEL_FORWARD, has_value ? value_int : 0, speed_to_use);
          } else if (strcasecmp(cmd_buf, "backward") == 0) {
            wheel_update(WHEEL_BACKWARD, has_value ? value_int : 0, speed_to_use);
          } else if (strcasecmp(cmd_buf, "stop") == 0) {
            wheel_update(WHEEL_STOP, 0, 0);
          } else {
            // unknown command -> stop for safety
            wheel_update(WHEEL_STOP, 0, 0);
          }
        }
      }
      // otherwise loop and keep server running
    }

    // cleanup if we exit loop
    if (server) httpd_stop(server);
    vTaskDelay(kLongBackoff);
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
      tskNO_AFFINITY);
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
