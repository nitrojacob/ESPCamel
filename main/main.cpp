#include "freertos/FreeRTOS.h"

#include "sdkconfig.h"

#include "logger.hpp"

#include "camera.hpp"
#include "motion.hpp"
#include "wifi_conn.hpp"

static const char *TAG = "rover:main";

extern "C" void app_main(void) {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});

  logger.info("Rover main started..");
  motion::motion_init();
#if !CONFIG_CAMERA_DUMMY_TEST_FRAME
  if (ESP_OK != init_camera()) {
    return;
  }
  logger.info("Camera initialized");
#else
  logger.warn("Camera A/B isolation test active: skipping init_camera()");
#endif

  std::string ip_address = comm::wifi_connect();

  // Start camera task which will host the RTSP server and stream frames.
  const int server_port = CONFIG_RTSP_SERVER_PORT;
  start_camera_task(tskIDLE_PRIORITY + 3, 8192, ip_address, server_port);

  // start the motion websocket listener task (separate FreeRTOS task)
  motion::start_motion_listener(tskIDLE_PRIORITY + 5, 8192);
}
