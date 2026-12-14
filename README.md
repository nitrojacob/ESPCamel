# ESPCamel
An ultra cheap and easy to build rover platform for robotic vision and naviagation research.

ESP32Cam for visual data capture and motor control. Visuals send over WiFi as RTSP stream. Vision processing, navigation happens on host computer. Steering commands send over WiFi back to ESP32Cam from host.

## Hardware Platform
The platform is similar to https://robu.in/product/keyestudio-esp32-cam-4wd-camera-monitoring-robot-car/. Or to https://randomnerdtutorials.com/esp32-cam-car-robot-web-server/. Although the USB to UART board is only required for the first flash. Then onwards, flashing over OTA and Logs over WiFi. Major components:
  * Gear motors with wheels
  * L293D or similar motor controller
  * ESP32Cam board with camera sensor and External WiFi antenna.
  * 5V usb power bank.

## Features
  * Current
    * Camera feed as RTSP stream
    * Motion control over WiFi (simulated steering mechanism over differential drive)
  * Under Test
    * Over the Air Firmware update (OTA)
  * Planned
    * ESP_LOG over wifi.
