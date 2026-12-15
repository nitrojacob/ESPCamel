#include "stats.hpp"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "logger.hpp"
#include "sdkconfig.h"
#include "ws_server.hpp"

static const char *TAG = "rover:stat";

namespace stats {

namespace {

struct DropEvent {
  int64_t ts_ms;
  uint32_t cooldown_ms;
};

constexpr size_t kMaxDropEventsPerInterval = 32;

std::mutex s_clients_mutex;
std::vector<int> s_clients;

std::atomic<uint32_t> s_frames_sent{0};
std::mutex s_drop_mutex;
uint32_t s_frame_drops = 0;
uint32_t s_cooldown_total_ms = 0;
std::vector<DropEvent> s_drop_events;

std::atomic<bool> s_started{false};

void remove_client(int fd) {
  std::lock_guard<std::mutex> lock(s_clients_mutex);
  s_clients.erase(std::remove(s_clients.begin(), s_clients.end(), fd), s_clients.end());
}

void on_ws_close(int fd) {
  remove_client(fd);
}

esp_err_t stat_ws_handler(httpd_req_t *req) {
  if (req->method == HTTP_GET) {
    int fd = httpd_req_to_sockfd(req);
    if (fd >= 0) {
      std::lock_guard<std::mutex> lock(s_clients_mutex);
      if (std::find(s_clients.begin(), s_clients.end(), fd) == s_clients.end()) {
        s_clients.push_back(fd);
      }
    }
    return ESP_OK;
  }

  httpd_ws_frame_t ws_pkt = {};
  esp_err_t ret = httpd_ws_recv_frame(req, &ws_pkt, 0);
  if (ret != ESP_OK) {
    remove_client(httpd_req_to_sockfd(req));
    return ret;
  }

  if (ws_pkt.len > 0) {
    std::vector<uint8_t> buf(ws_pkt.len + 1, 0);
    ws_pkt.payload = buf.data();
    ret = httpd_ws_recv_frame(req, &ws_pkt, ws_pkt.len);
    if (ret != ESP_OK) {
      remove_client(httpd_req_to_sockfd(req));
      return ret;
    }
  }

  if (ws_pkt.type == HTTPD_WS_TYPE_CLOSE) {
    remove_client(httpd_req_to_sockfd(req));
  }
  return ESP_OK;
}

const char *state_char(eTaskState state) {
  switch (state) {
  case eRunning:
    return "X";
  case eReady:
    return "R";
  case eBlocked:
    return "B";
  case eSuspended:
    return "S";
  case eDeleted:
    return "D";
  default:
    return "?";
  }
}

void append_json_escaped(std::string &out, const char *str) {
  if (!str) {
    return;
  }
  for (const unsigned char *p = reinterpret_cast<const unsigned char *>(str); *p; ++p) {
    unsigned char c = *p;
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(static_cast<char>(c));
    } else if (c >= 0x20) {
      out.push_back(static_cast<char>(c));
    }
  }
}

void append_fmt(std::string &out, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void append_fmt(std::string &out, const char *fmt, ...) {
  char buf[256];
  va_list args;
  va_start(args, fmt);
  int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  if (n > 0) {
    out.append(buf, std::min<size_t>(static_cast<size_t>(n), sizeof(buf) - 1));
  }
}

void stat_task(void * /*arg*/) {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});
  const TickType_t kIntervalTicks = pdMS_TO_TICKS(CONFIG_STAT_PUBLISH_INTERVAL_MS);
  const TickType_t kRetryDelay = pdMS_TO_TICKS(2000);

  comm::ws_server::register_close_callback(on_ws_close);
  while (!comm::ws_server::register_ws_handler("/stat", stat_ws_handler)) {
    logger.error("Failed to register /stat WebSocket handler; retrying...");
    vTaskDelay(kRetryDelay);
  }

  std::vector<TaskStatus_t> tasks;
  std::unordered_map<UBaseType_t, configRUN_TIME_COUNTER_TYPE> prev_runtime;
  configRUN_TIME_COUNTER_TYPE prev_total_runtime = 0;
  int64_t prev_ts_us = 0;
  bool has_baseline = false;

  TickType_t last_wake = xTaskGetTickCount();
  for (;;) {
    vTaskDelayUntil(&last_wake, kIntervalTicks);

    std::vector<int> clients;
    {
      std::lock_guard<std::mutex> lock(s_clients_mutex);
      clients = s_clients;
    }

    if (clients.empty()) {
      has_baseline = false;
      prev_runtime.clear();
      s_frames_sent.store(0, std::memory_order_relaxed);
      std::lock_guard<std::mutex> dlock(s_drop_mutex);
      s_frame_drops = 0;
      s_cooldown_total_ms = 0;
      s_drop_events.clear();
      continue;
    }

    UBaseType_t num_tasks = uxTaskGetNumberOfTasks();
    if (tasks.size() < static_cast<size_t>(num_tasks) + 8) {
      tasks.resize(static_cast<size_t>(num_tasks) + 8);
    }

    configRUN_TIME_COUNTER_TYPE total_runtime = 0;
    UBaseType_t count = uxTaskGetSystemState(tasks.data(), tasks.size(), &total_runtime);
    int64_t now_us = esp_timer_get_time();

    if (!has_baseline) {
      prev_runtime.clear();
      for (UBaseType_t i = 0; i < count; ++i) {
        prev_runtime[tasks[i].xTaskNumber] = tasks[i].ulRunTimeCounter;
      }
      prev_total_runtime = total_runtime;
      prev_ts_us = now_us;
      has_baseline = true;
      s_frames_sent.store(0, std::memory_order_relaxed);
      std::lock_guard<std::mutex> dlock(s_drop_mutex);
      s_frame_drops = 0;
      s_cooldown_total_ms = 0;
      s_drop_events.clear();
      continue;
    }

    configRUN_TIME_COUNTER_TYPE total_dt = total_runtime - prev_total_runtime;
    int64_t dt_us = now_us - prev_ts_us;
    prev_total_runtime = total_runtime;
    prev_ts_us = now_us;

    struct TaskSample {
      const char *name;
      UBaseType_t id;
      eTaskState state;
      UBaseType_t prio;
      int core;
      uint32_t stack_min_b;
      uint64_t run_us;
      double cpu_pct;
    };

    std::vector<TaskSample> samples;
    samples.reserve(count);
    std::unordered_map<UBaseType_t, configRUN_TIME_COUNTER_TYPE> next_runtime;
    next_runtime.reserve(count);

    for (UBaseType_t i = 0; i < count; ++i) {
      const TaskStatus_t &t = tasks[i];
      auto it = prev_runtime.find(t.xTaskNumber);
      configRUN_TIME_COUNTER_TYPE delta_run =
          (it != prev_runtime.end()) ? (t.ulRunTimeCounter - it->second) : t.ulRunTimeCounter;
      next_runtime[t.xTaskNumber] = t.ulRunTimeCounter;

      int core = -1;
#if configTASKLIST_INCLUDE_COREID == 1
      if (t.xCoreID == 0 || t.xCoreID == 1) {
        core = static_cast<int>(t.xCoreID);
      }
#endif
      double pct = (total_dt > 0)
                       ? (100.0 * static_cast<double>(delta_run) / static_cast<double>(total_dt))
                       : 0.0;
      samples.push_back(TaskSample{
          .name = t.pcTaskName,
          .id = t.xTaskNumber,
          .state = t.eCurrentState,
          .prio = t.uxCurrentPriority,
          .core = core,
          .stack_min_b = static_cast<uint32_t>(t.usStackHighWaterMark * sizeof(StackType_t)),
          .run_us = static_cast<uint64_t>(delta_run),
          .cpu_pct = pct,
      });
    }
    prev_runtime = std::move(next_runtime);

    std::sort(samples.begin(), samples.end(),
              [](const TaskSample &a, const TaskSample &b) { return a.run_us > b.run_us; });

    uint32_t frames_sent = s_frames_sent.exchange(0, std::memory_order_relaxed);
    uint32_t frame_drops = 0;
    uint32_t cooldown_ms = 0;
    std::vector<DropEvent> drop_events;
    {
      std::lock_guard<std::mutex> dlock(s_drop_mutex);
      frame_drops = s_frame_drops;
      cooldown_ms = s_cooldown_total_ms;
      drop_events = std::move(s_drop_events);
      s_frame_drops = 0;
      s_cooldown_total_ms = 0;
      s_drop_events.clear();
    }

    std::string json;
    json.reserve(2560);
    append_fmt(json,
               "{\"ts_ms\":%lld,\"dt_us\":%lld,\"total_dt_us\":%llu,"
               "\"frames_sent\":%lu,\"frame_drops\":%lu,\"cooldown_ms\":%lu,",
               static_cast<long long>(now_us / 1000), static_cast<long long>(dt_us),
               static_cast<unsigned long long>(total_dt), static_cast<unsigned long>(frames_sent),
               static_cast<unsigned long>(frame_drops), static_cast<unsigned long>(cooldown_ms));

    json += "\"drop_events\":[";
    for (size_t i = 0; i < drop_events.size(); ++i) {
      if (i > 0) {
        json.push_back(',');
      }
      append_fmt(json, "{\"ts_ms\":%lld,\"cooldown_ms\":%lu}",
                 static_cast<long long>(drop_events[i].ts_ms),
                 static_cast<unsigned long>(drop_events[i].cooldown_ms));
    }

    append_fmt(json,
               "],\"heap\":{\"internal_free\":%lu,\"internal_largest\":%lu,\"psram_free\":%lu},"
               "\"tasks\":[",
               static_cast<unsigned long>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
               static_cast<unsigned long>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
               static_cast<unsigned long>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));

    for (size_t i = 0; i < samples.size(); ++i) {
      const TaskSample &s = samples[i];
      if (i > 0) {
        json.push_back(',');
      }
      json += "{\"name\":\"";
      append_json_escaped(json, s.name);
      append_fmt(json,
                 "\",\"id\":%lu,\"state\":\"%s\",\"prio\":%lu,\"core\":%d,"
                 "\"stack_min_b\":%lu,\"run_us\":%llu,\"cpu_pct\":%.2f}",
                 static_cast<unsigned long>(s.id), state_char(s.state),
                 static_cast<unsigned long>(s.prio), s.core,
                 static_cast<unsigned long>(s.stack_min_b),
                 static_cast<unsigned long long>(s.run_us), s.cpu_pct);
    }
    json += "]}";

    for (int fd : clients) {
      comm::ws_server::send_text_async(fd, json);
    }
  }
}

} // namespace

void start_stat_service() {
  if (s_started.exchange(true)) {
    return;
  }
  BaseType_t res = xTaskCreatePinnedToCore(
      stat_task,
      "stat",
      4096,
      nullptr,
      tskIDLE_PRIORITY + CONFIG_STAT_TASK_PRIORITY_OFFSET,
      nullptr,
      1);
  if (res != pdPASS) {
    s_started = false;
    espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::ERROR});
    logger.error("Failed to create stat task (returned {})", (int)res);
  }
}

void record_frame_sent() {
  s_frames_sent.fetch_add(1, std::memory_order_relaxed);
}

void record_frame_drop(uint32_t cooldown_ms) {
  int64_t ts_ms = esp_timer_get_time() / 1000;
  std::lock_guard<std::mutex> lock(s_drop_mutex);
  s_frame_drops++;
  s_cooldown_total_ms += cooldown_ms;
  if (s_drop_events.size() < kMaxDropEventsPerInterval) {
    s_drop_events.push_back(DropEvent{.ts_ms = ts_ms, .cooldown_ms = cooldown_ms});
  }
}

} // namespace stats
