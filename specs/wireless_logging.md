# Wireless Logging Research & Design Notes

## 1. Current Logging Paths in ESPCamel

ESPCamel currently emits logs through **two separate frontends** that both terminate on `stdout` / UART0:

1. **ESP-IDF `ESP_LOG*` (`vprintf` -> `stdout`)**
   - Used by ESP-IDF subsystems (`wifi`, `lwip`, `esp_netif`, `cam_hal`), `components/comm/ota_update.cpp`, and `init_camera_impl()` in `components/vision/camera.cpp`.
   - Interceptable via `esp_log_set_vprintf()`.

2. **`espp::Logger` (`fmt::print` -> `stdout`)**
   - Implemented in `managed_components/espp__logger/include/logger.hpp` using `fmt::print(...)` directly to `stdout`.
   - Used by application modules (`main/main.cpp`, `components/motion/motion.cpp`, `components/vision/camera.cpp`, `components/comm/wifi_conn.cpp`, `components/comm/wifi_ap_prov.cpp`) and internally by `espp::BaseComponent` subclasses (`espp::RtspServer`, `espp::RtspSession`, `espp::UdpSocket`, `espp::TcpSocket`, `espp::WifiAp`, `espp::Task`).
   - **Important**: `espp::Logger` bypasses `esp_log_set_vprintf()`.

---

## 2. Migrating Application Code to `ESP_LOG*`

- **Scope**: ~38 `espp::Logger` call sites across 5 project files (`main.cpp`: 2, `motion.cpp`: 15, `camera.cpp`: 8 + 1 `fmt::format`, `wifi_conn.cpp`: 9, `wifi_ap_prov.cpp`: 4).
- **Pros**:
  - Unified ESP-IDF log formatting and runtime filtering via `esp_log_level_set()`.
  - Drops direct `espp/logger` manifest dependencies from `main` and `motion`.
- **Limitation**:
  - As long as `vision` uses `espp/rtsp` and `comm` uses `espp/wifi` (`espp::WifiAp`), `espp::BaseComponent` still keeps `espp__logger` and `espp__format` linked in the binary, and `[RTSP Server]`, `[RtspSession]`, `[UdpSocket]`, and `[TcpSocket]` logs will still go through `fmt::print` to `stdout`.

---

## 3. Off-the-Shelf Solutions Surveyed

There is **no official Espressif lightweight LAN log-streamer** (UDP/TCP syslog) in the `espressif/` or `espp/` namespaces.

| Source | Component / Repo | Transport | Pros | Limitations for ESPCamel |
| :--- | :--- | :--- | :--- | :--- |
| Official Espressif | `espressif/esp_insights` (`v1.3.8`, IDF `>=5.1`) | MQTT / HTTPS | Production remote diagnostics, crash dumps, metrics | Heavyweight cloud agent (`esp_diagnostics`, `cbor`, `rmaker_common`); overkill for LAN console |
| ESP Registry | `achimpieters/esp32-udp-logger` (`v1.0.3`, IDF `>=5.4`) | UDP (broadcast/unicast) + mDNS | Drop-in, auto-starts on IP, simple `nc -ul` receiver | Hooks `esp_log_set_vprintf()` only — misses `espp::Logger` (`fmt::print`) |
| ESP Registry | `jimmyw/esp_logger` (`v0.0.1`, IDF `>=4.4`) | Syslog | Buffering and filtering | Hooks `esp_log_set_vprintf()` only — misses `espp::Logger` |
| Community GitHub | `nopnop2002/esp-idf-net-logging` | UDP / TCP / MQTT / HTTP / SSE | Widely used reference implementation with FreeRTOS buffering | Hooks `esp_log_set_vprintf()` only — misses `espp::Logger` |
| Community GitHub | `VedantParanjape/esp-wifi-logger` | UDP / TCP / WebSockets | Simple `vprintf` redirection | Hooks `esp_log_set_vprintf()` only — misses `espp::Logger` |

---

## 4. Recommended Architecture for ESPCamel

To capture **100% of logs** (`ESP_LOG*` + `espp::Logger`) without dropping `[RTSP Server]` / `[UdpSocket]` diagnostics:

```text
ESP_LOG* (vprintf) ──┐
                     ├──▶ stdout / VFS tee ──▶ UART0 (preserved)
espp::Logger (fmt) ──┘           │
                                 ▼ (non-blocking write, drop if full)
                        FreeRTOS RingBuffer
                                 │
                                 ▼ (low-priority task on Core 1 / unpinned)
                      UDP / TCP / WebSocket TX
```

### Transport Choices
- **UDP stream (lightest)**: `sendto()` log chunks to `<host-ip>:<port>` (view with `nc -ul <port>`). Zero connection state; drops harmlessly if no host listener is active.
- **TCP socket or WebSocket `/logs`**: Listen on a dedicated TCP port (`nc <esp-ip> <port>`) or attach a `/logs` WebSocket route to the existing `esp_http_server` on port `9000` (`components/motion/motion.cpp`). Reliable and idle when no client is connected.

### Mandatory Safety Rules
1. **Never send over a socket inside the log/stdout hook**: `wifi` and `lwIP` emit `ESP_LOG*` themselves; synchronous `sendto()`/`send()` inside the hook causes infinite recursion or lwIP/Wi-Fi lock deadlocks. Always copy into a non-blocking ringbuffer and transmit from a separate background task.
2. **Never block callers when the buffer is full**: Drop incoming log bytes when the ringbuffer is full so logging never stalls `cam_task`, `wifi`, or `RtspSessionTask`.
3. **Boot-time buffering**: Pre-IP boot logs are only visible over Wi-Fi if buffered in RAM (PSRAM or internal ringbuffer) until `comm::wifi_connect()` obtains an IP.
4. **Bandwidth awareness**: Keep log verbosity at `INFO`/`WARN` when RTSP video is active so wireless logs do not compete with RTP UDP bursts on constrained RF links.
