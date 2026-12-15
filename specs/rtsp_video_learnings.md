# RTSP MJPEG Video Streaming & Latency Learnings

## 1. RTSP Transport & Client Buffering
- **UDP-only RTSP server:** `espp::RtspServer` (`managed_components/espp__rtsp`) only supports `RTP/AVP/UDP` and rejects TCP-interleaved RTSP (`461 Unsupported Transport` / `TCP transport is not supported`).
- **OpenCV/FFmpeg host setup (`tools/test_video.py`):**
  - `OPENCV_FFMPEG_CAPTURE_OPTIONS` must be set **before** `import cv2` with `rtsp_transport;udp|fflags;nobuffer|flags;low_delay|max_delay;0`, plus `cap.set(cv2.CAP_PROP_BUFFERSIZE, 1)` to prevent host-side decode/jitter buffering.

---

## 2. Isolation Findings (RF Baseline vs. Camera Load)
- **ESP-IDF `iperf` baseline on the same board:**
  - TCP TX (`iperf -c <host> -i 3 -t 60`): **10.87 Mbits/sec** average (`3.21–16.42 Mbits/sec` across 3 s intervals).
  - UDP TX (`iperf -u -c <host> -i 3 -t 30`): **9.60 Mbits/sec** on ESP32 (`4.39–13.5 Mbits/sec` received on host, `0.537–1.473 ms` jitter).
  - Both TCP and UDP `iperf` exhibited periodic **~12-second** throughput dips (`9–12s`, `21–24s`, `33–36s`, `45–48s`, `57–60s`), proving the raw Wi-Fi RF link had `~20–50x` more headroom than QVGA MJPEG needs (~300–500 kbps).
- **Camera A/B dummy-frame test (`CONFIG_CAMERA_DUMMY_TEST_FRAME`):**
  - Skipping `init_camera()` and streaming a static 3,816-byte `320x240` JPEG from internal RAM (`components/vision/dummy_frame.hpp`) produced **zero** `TX backpressure` / `ENOMEM` warnings even before Wi-Fi/task optimizations, confirming that camera/PSRAM/Wi-Fi contention—not `RtspServer` itself—caused the collapse.

---

## 3. Fixes Applied (Keeping `CAMERA_FB_IN_PSRAM`)

### A. Core Separation & Task Priorities
- **Core 0 (Networking):** `CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_0=y`, `CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU0=y`, `CONFIG_LWIP_TCPIP_TASK_PRIO=23`.
- **Core 1 (Camera & App):**
  - `CONFIG_CAMERA_CORE1=y` (`cam_task`), `init_camera()` trampoline (`camera_init_task` on Core 1 so camera I2S DMA ISRs attach to Core 1 instead of Core 0), `camera_task` pinned to Core 1 (`tskIDLE_PRIORITY + 3`), and `motion_task` pinned to Core 1 (`tskIDLE_PRIORITY + 5`).
- **Fixing `RtspServer` idle-priority starvation:**
  - `espp::RtspServer` spawns `RTSP Accept Tas` and `RtspSessionTask` via `espp::Task` defaults at priority `0` (`tskIDLE_PRIORITY`).
  - `components/vision/camera.cpp` promotes both to `tskIDLE_PRIORITY + 4` using `xTaskGetHandle()` / `vTaskPrioritySet()` (querying `< 16`-character FreeRTOS names to satisfy `configASSERT(strlen(name) < configMAX_TASK_NAME_LEN)`).

### B. Preventing Latency Queueing (Framebuffer & Wi-Fi TX)
- **Framebuffer freshness in PSRAM:** Changed `camera_config` from `.fb_count = 1`, `CAMERA_GRAB_WHEN_EMPTY` to **`.fb_count = 2`, `.grab_mode = CAMERA_GRAB_LATEST`** while retaining `.fb_location = CAMERA_FB_IN_PSRAM`. `CAMERA_GRAB_WHEN_EMPTY` held stale frames across `RtspServer` cooldowns; `CAMERA_GRAB_LATEST` overwrites unread buffers so `esp_camera_fb_get()` always returns the latest frame.
- **No Wi-Fi TX bufferbloat:** Capped `CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM=16` (previously tested at `64`, which allowed ~10–16 frames of stale packets to queue silently for seconds before `ENOMEM` triggered). With a small TX pool, congestion hits `ENOMEM` fast in `UdpSocket::send()`, drops excess frames via `RtspServer` cooldown (`get_capture_cooldown()` / `get_recommended_capture_period()`), and snaps straight back to low latency after transient dips.

### C. PSRAM Contention, Camera XCLK & Wi-Fi/lwIP Throughput (`sdkconfig` + `camera.cpp`)
- **`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096`:** Raising this from `512` kept `RtspServer`'s ~1 KB RTP packet buffers in internal DRAM instead of spilling them into PSRAM alongside `cam_task` framebuffer writes (`CONFIG_SPIRAM_CACHE_WORKAROUND=y`), while camera framebuffers stay in PSRAM (`CAMERA_FB_IN_PSRAM`).
- **Camera XCLK (`10 MHz`):** Lowered `.xclk_freq_hz` from `20000000` (whose 123rd odd harmonic at `2460 MHz` lands directly inside Wi-Fi Channel 11 at `2462 MHz`) to `10000000`.
- **Wi-Fi / lwIP / OS performance (`sdkconfig`):**
  - `CONFIG_ESP_WIFI_AMPDU_TX_ENABLED=y` with `CONFIG_ESP_WIFI_TX_BA_WIN=32` (aggregates multi-packet JPEG frames instead of sending separate MAC TXOPs per packet).
  - `CONFIG_LWIP_IRAM_OPTIMIZATION=y`, `CONFIG_COMPILER_OPTIMIZATION_PERF=y`, and `CONFIG_FREERTOS_HZ=1000` (required for `RtspServer`'s 1 ms burst delay and 10 ms session polling).

---

## 4. Residual Behavior & Future Headroom
- **Periodic ~12 s burst drops:** Occasional short `TX backpressure: 12 - 'Not enough space'` bursts still appear roughly every ~12 s (e.g., `203.5 s` -> `215.4 s`), matching the ~12 s external RF/channel dip seen in `iperf`. Latency recovers immediately once the dip clears because neither the framebuffer nor the Wi-Fi TX queue buffers stale frames.
- **Further options if zero bursts are needed without sacrificing latency:**
  1. Increase `RtspServer::Config::max_data_size` from `1000` to `1300` (`1452 B` max UDP payload < `1472 B` LAN MTU), reducing a ~6 KB frame from 7 UDP packets to 5 packets.
  2. Bump `CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM` modestly (e.g. `16` -> `24`) to absorb brief ~200–300 ms dips without queueing seconds of backlog.
  3. Investigate external Wi-Fi factors (AP channel away from Channel 11, host on Ethernet rather than Wi-Fi background scans, antenna solder joint).
