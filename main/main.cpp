#include "freertos/FreeRTOS.h"

#include "sdkconfig.h"

#include "logger.hpp"

#include "camera.hpp"
#include "motion.hpp"
#include "ota_update.hpp"
#include "stats.hpp"
#include "wifi_conn.hpp"

static const char *TAG = "rover:main";

extern "C" void app_main(void) {
  espp::Logger logger({.tag = TAG, .level = espp::Logger::Verbosity::INFO});

  logger.info("Rover main started..");
  motion::motion_init();
  std::string ip_address = comm::wifi_connect();

  comm::start_ota_service();
  camera_init(ip_address);
  stats::start_stat_service();

  // start the motion websocket listener task (separate FreeRTOS task)
  motion::start_motion_listener(tskIDLE_PRIORITY + CONFIG_MOTION_TASK_PRIORITY_OFFSET, 8192);
}
