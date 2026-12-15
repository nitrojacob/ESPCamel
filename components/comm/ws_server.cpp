#include "ws_server.hpp"

#include <mutex>
#include <unistd.h>
#include <utility>
#include <vector>

#include "logger.hpp"
#include "sdkconfig.h"

#if defined(CONFIG_DOWNSTREAM_PORT)
static constexpr uint16_t kServerPort = CONFIG_DOWNSTREAM_PORT;
#else
static constexpr uint16_t kServerPort = 9000;
#endif

static const char *TAG = "rover:ws_server";

namespace comm::ws_server {

namespace {

std::mutex s_mutex;
httpd_handle_t s_server = nullptr;
std::vector<CloseCallback> s_close_cbs;

struct AsyncTextWork {
  httpd_handle_t hd;
  int fd;
  std::string payload;
};

void on_client_close(httpd_handle_t /*hd*/, int sockfd) {
  std::vector<CloseCallback> cbs;
  {
    std::lock_guard<std::mutex> lock(s_mutex);
    cbs = s_close_cbs;
  }
  for (auto cb : cbs) {
    if (cb) {
      cb(sockfd);
    }
  }
  close(sockfd);
}

void async_send_worker(void *arg) {
  auto *work = static_cast<AsyncTextWork *>(arg);
  if (!work) {
    return;
  }
  if (work->hd && httpd_ws_get_fd_info(work->hd, work->fd) == HTTPD_WS_CLIENT_WEBSOCKET) {
    httpd_ws_frame_t pkt = {};
    pkt.type = HTTPD_WS_TYPE_TEXT;
    pkt.payload = reinterpret_cast<uint8_t *>(work->payload.data());
    pkt.len = work->payload.size();
    httpd_ws_send_frame_async(work->hd, work->fd, &pkt);
  }
  delete work;
}

bool start_locked(espp::Logger &logger) {
  if (s_server != nullptr) {
    return true;
  }
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = kServerPort;
  config.stack_size = 6144;
  config.core_id = 1;
  config.lru_purge_enable = true;
  config.close_fn = on_client_close;

  esp_err_t ret = httpd_start(&s_server, &config);
  if (ret != ESP_OK) {
    s_server = nullptr;
    logger.error("httpd_start failed on port {}: {}", kServerPort, (int)ret);
    return false;
  }
  logger.info("Shared HTTP/WebSocket server started on port {} (Core 1)", kServerPort);
  return true;
}

} // namespace

bool start() {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});
  std::lock_guard<std::mutex> lock(s_mutex);
  return start_locked(logger);
}

bool register_ws_handler(const char *uri, esp_err_t (*handler)(httpd_req_t *req), void *user_ctx) {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});
  std::lock_guard<std::mutex> lock(s_mutex);
  if (!start_locked(logger)) {
    return false;
  }
  httpd_uri_t ws_uri = {};
  ws_uri.uri = uri;
  ws_uri.method = HTTP_GET;
  ws_uri.handler = handler;
  ws_uri.user_ctx = user_ctx;
  ws_uri.is_websocket = true;
  esp_err_t ret = httpd_register_uri_handler(s_server, &ws_uri);
  if (ret != ESP_OK) {
    logger.error("Failed to register WebSocket URI '{}': {}", uri, (int)ret);
    return false;
  }
  logger.info("Registered WebSocket endpoint '{}'", uri);
  return true;
}

void register_close_callback(CloseCallback cb) {
  if (!cb) {
    return;
  }
  std::lock_guard<std::mutex> lock(s_mutex);
  s_close_cbs.push_back(cb);
}

bool send_text_async(int fd, std::string payload) {
  httpd_handle_t hd = nullptr;
  {
    std::lock_guard<std::mutex> lock(s_mutex);
    hd = s_server;
  }
  if (!hd || fd < 0) {
    return false;
  }
  auto *work = new AsyncTextWork{hd, fd, std::move(payload)};
  esp_err_t ret = httpd_queue_work(hd, async_send_worker, work);
  if (ret != ESP_OK) {
    delete work;
    return false;
  }
  return true;
}

} // namespace comm::ws_server
