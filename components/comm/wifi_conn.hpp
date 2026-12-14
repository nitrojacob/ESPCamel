#pragma once

#include <string>

namespace comm {

// Initialize NVS (if enabled), start WiFi STA, disable WiFi power save,
// and block until the station connects and obtains a valid IPv4 address.
// Keeps the underlying WifiSta instance alive across app_main() return.
std::string wifi_connect(void);

} // namespace comm
