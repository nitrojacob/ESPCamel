#include "wifi_ap_prov.hpp"

#include <cctype>
#include <memory>
#include <string>
#include <string_view>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "esp_http_server.h"
#include "esp_wifi.h"
#include "nvs.h"

#include "logger.hpp"
#include "nvs.hpp"
#include "wifi.hpp"
#include "wifi_ap.hpp"

static const char *TAG = "rover:wifi_prov";

namespace comm {

namespace {

constexpr const char *kWifiNvsNamespace = "wifi_cfg";
constexpr const char *kWifiNvsKeySsid = "ssid";
constexpr const char *kWifiNvsKeyPassword = "password";

constexpr EventBits_t kProvisionedBit = BIT0;

bool load_nvs_string(nvs_handle_t handle, const char *key, std::string &out) {
  size_t required_size = 0;
  esp_err_t err = nvs_get_str(handle, key, nullptr, &required_size);
  if (err != ESP_OK || required_size == 0) {
    return false;
  }
  out.resize(required_size);
  err = nvs_get_str(handle, key, out.data(), &required_size);
  if (err != ESP_OK) {
    out.clear();
    return false;
  }
  if (!out.empty() && out.back() == '\0') {
    out.pop_back();
  }
  return true;
}

bool save_credentials_to_nvs(const WifiCredentials &creds, espp::Logger &logger) {
  espp::Nvs nvs;
  std::error_code ec;
  nvs.set_var(kWifiNvsNamespace, kWifiNvsKeySsid, creds.ssid, ec);
  if (ec) {
    logger.error("Failed to save SSID to NVS: {}", ec.message());
    return false;
  }
  nvs.set_var(kWifiNvsNamespace, kWifiNvsKeyPassword, creds.password, ec);
  if (ec) {
    logger.error("Failed to save password to NVS: {}", ec.message());
    return false;
  }
  return true;
}

std::string url_decode(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (size_t i = 0; i < input.size(); ++i) {
    char c = input[i];
    if (c == '+') {
      out.push_back(' ');
    } else if (c == '%' && i + 2 < input.size() &&
               std::isxdigit(static_cast<unsigned char>(input[i + 1])) &&
               std::isxdigit(static_cast<unsigned char>(input[i + 2]))) {
      auto hex_val = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
        return 10 + (ch - 'A');
      };
      char decoded = static_cast<char>((hex_val(input[i + 1]) << 4) | hex_val(input[i + 2]));
      out.push_back(decoded);
      i += 2;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string html_escape(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (char c : input) {
    switch (c) {
    case '&': out += "&amp;"; break;
    case '<': out += "&lt;"; break;
    case '>': out += "&gt;"; break;
    case '"': out += "&quot;"; break;
    case '\'': out += "&#39;"; break;
    default: out.push_back(c); break;
    }
  }
  return out;
}

bool parse_form_credentials(std::string_view body, WifiCredentials &creds) {
  bool got_ssid = false;
  creds.ssid.clear();
  creds.password.clear();

  size_t pos = 0;
  while (pos <= body.size()) {
    size_t amp = body.find('&', pos);
    std::string_view pair =
        (amp == std::string_view::npos) ? body.substr(pos) : body.substr(pos, amp - pos);
    size_t eq = pair.find('=');
    if (eq != std::string_view::npos) {
      std::string key = url_decode(pair.substr(0, eq));
      std::string val = url_decode(pair.substr(eq + 1));
      if (key == "ssid") {
        creds.ssid = std::move(val);
        got_ssid = true;
      } else if (key == "password") {
        creds.password = std::move(val);
      }
    }
    if (amp == std::string_view::npos) {
      break;
    }
    pos = amp + 1;
  }

  return got_ssid && !creds.ssid.empty() && creds.ssid.size() <= 32 && creds.password.size() <= 64;
}

struct ProvisionContext {
  espp::Logger *logger;
  EventGroupHandle_t events;
  std::string last_status;
};

esp_err_t setup_get_handler(httpd_req_t *req) {
  auto *ctx = static_cast<ProvisionContext *>(req->user_ctx);
  std::string status_html;
  if (ctx && !ctx->last_status.empty()) {
    status_html = "<p style='color:#b00'><strong>" + html_escape(ctx->last_status) + "</strong></p>";
  }

  std::string page =
      "<!DOCTYPE html><html><head><meta charset='utf-8'>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>ESPCamel Wi-Fi Setup</title>"
      "<style>body{font-family:sans-serif;max-width:420px;margin:2rem auto;padding:0 1rem}"
      "input,button{width:100%;padding:.6rem;margin:.4rem 0 1rem;box-sizing:border-box}"
      "button{background:#1976d2;color:#fff;border:0;border-radius:4px;font-size:1rem}</style>"
      "</head><body><h2>ESPCamel Wi-Fi Setup</h2>" +
      status_html +
      "<form method='POST' action='/save'>"
      "<label>Wi-Fi SSID<input name='ssid' maxlength='32' required></label>"
      "<label>Password<input name='password' type='password' maxlength='64'></label>"
      "<button type='submit'>Save &amp; Connect</button>"
      "</form></body></html>";

  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, page.c_str(), page.size());
}

esp_err_t save_post_handler(httpd_req_t *req) {
  auto *ctx = static_cast<ProvisionContext *>(req->user_ctx);
  if (req->content_len <= 0 || req->content_len > 512) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form payload");
    return ESP_OK;
  }

  std::string body(static_cast<size_t>(req->content_len), '\0');
  size_t received = 0;
  while (received < body.size()) {
    int ret = httpd_req_recv(req, body.data() + received, body.size() - received);
    if (ret <= 0) {
      if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
        continue;
      }
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to read request body");
      return ESP_FAIL;
    }
    received += static_cast<size_t>(ret);
  }

  WifiCredentials creds;
  if (!parse_form_credentials(body, creds)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid SSID or password");
    return ESP_OK;
  }

  if (!save_credentials_to_nvs(creds, *ctx->logger)) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to save credentials");
    return ESP_OK;
  }

  ctx->logger->info("Saved WiFi credentials for SSID '{}' to NVS", creds.ssid);
  std::string resp =
      "<!DOCTYPE html><html><head><meta charset='utf-8'>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>Saved</title></head><body>"
      "<h3>Saved credentials for " +
      html_escape(creds.ssid) +
      "</h3><p>Connecting to Wi-Fi now. You may close this page.</p>"
      "</body></html>";

  httpd_resp_set_type(req, "text/html");
  httpd_resp_send(req, resp.c_str(), resp.size());

  xEventGroupSetBits(ctx->events, kProvisionedBit);
  return ESP_OK;
}

} // namespace

bool load_wifi_credentials(WifiCredentials &creds) {
  nvs_handle_t handle = 0;
  esp_err_t err = nvs_open(kWifiNvsNamespace, NVS_READONLY, &handle);
  if (err != ESP_OK) {
    return false;
  }
  std::string ssid;
  std::string password;
  bool has_ssid = load_nvs_string(handle, kWifiNvsKeySsid, ssid);
  load_nvs_string(handle, kWifiNvsKeyPassword, password);
  nvs_close(handle);

  if (!has_ssid || ssid.empty()) {
    return false;
  }
  creds.ssid = std::move(ssid);
  creds.password = std::move(password);
  return true;
}

void run_softap_provisioning(const std::string &status_msg) {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});

  // Ensure Wi-Fi starts cleanly in pure AP mode (not leftover STA/APSTA mode).
  if (espp::WifiBase::is_initialized()) {
    esp_wifi_set_mode(WIFI_MODE_AP);
  }

  auto wifi_ap = std::make_unique<espp::WifiAp>(espp::WifiAp::Config{
      .ssid = CONFIG_WIFI_PROVISION_AP_SSID,
      .password = "",
      .channel = 1,
      .max_number_of_stations = 4,
  });

  std::string ap_ip = wifi_ap->get_ip_address();
  logger.warn("SoftAP provisioning active: connect to '{}' and open http://{}/",
              CONFIG_WIFI_PROVISION_AP_SSID, ap_ip.empty() ? "192.168.4.1" : ap_ip);

  EventGroupHandle_t events = xEventGroupCreate();
  ProvisionContext ctx{.logger = &logger, .events = events, .last_status = status_msg};

  httpd_handle_t server = nullptr;
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  ESP_ERROR_CHECK(httpd_start(&server, &config));

  httpd_uri_t get_root = {};
  get_root.uri = "/";
  get_root.method = HTTP_GET;
  get_root.handler = setup_get_handler;
  get_root.user_ctx = &ctx;

  httpd_uri_t post_save = {};
  post_save.uri = "/save";
  post_save.method = HTTP_POST;
  post_save.handler = save_post_handler;
  post_save.user_ctx = &ctx;

  ESP_ERROR_CHECK(httpd_register_uri_handler(server, &get_root));
  ESP_ERROR_CHECK(httpd_register_uri_handler(server, &post_save));

  xEventGroupWaitBits(events, kProvisionedBit, pdTRUE, pdFALSE, portMAX_DELAY);

  // Give the HTTP response a moment to flush to the browser before stopping AP.
  vTaskDelay(pdMS_TO_TICKS(500));
  httpd_stop(server);
  vEventGroupDelete(events);
  wifi_ap.reset();
}

} // namespace comm
