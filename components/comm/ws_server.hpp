#pragma once

#include <string>
#include "esp_err.h"
#include "esp_http_server.h"

namespace comm::ws_server {

using CloseCallback = void (*)(int fd);

/// Start the shared HTTP/WebSocket server if not already running.
bool start();

/// Register a WebSocket URI handler (starts the server on demand).
bool register_ws_handler(const char *uri, esp_err_t (*handler)(httpd_req_t *req),
                         void *user_ctx = nullptr);

/// Register a callback invoked when any client socket closes.
void register_close_callback(CloseCallback cb);

/// Asynchronously send a WebSocket text frame to a connected client fd.
bool send_text_async(int fd, std::string payload);

} // namespace comm::ws_server
