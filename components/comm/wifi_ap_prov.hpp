#pragma once

#include <string>

namespace comm {

struct WifiCredentials {
  std::string ssid;
  std::string password;
};

// Load saved WiFi STA credentials from NVS. Returns false if missing or empty.
bool load_wifi_credentials(WifiCredentials &creds);

// Start the SoftAP web provisioning portal (espp::WifiAp + esp_http_server),
// block until valid credentials are submitted and saved to NVS, then stop
// the HTTP server and SoftAP.
void run_softap_provisioning(const std::string &status_msg = "");

} // namespace comm
