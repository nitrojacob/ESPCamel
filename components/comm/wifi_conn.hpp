#pragma once

#include <string>

namespace comm {

// Initialize NVS, load saved WiFi STA credentials from NVS, and connect.
// If no credentials exist or STA connection fails after retries, falls back to
// a SoftAP web provisioning portal (espp::WifiAp + esp_http_server), saves the
// submitted credentials to NVS, and retries STA connection until it obtains
// a valid IPv4 address.
// Keeps the underlying WifiSta instance alive across app_main() return.
std::string wifi_connect(void);

} // namespace comm
