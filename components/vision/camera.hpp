#ifndef __CAMERA_HPP__
#define __CAMERA_HPP__

#include "freertos/FreeRTOS.h"
#include <string>

esp_err_t init_camera(void);

// Start the camera task which hosts the RTSP server and streams frames.
// priority: FreeRTOS task priority. stack_size: bytes for the task stack.
void start_camera_task(UBaseType_t priority = tskIDLE_PRIORITY + 1, uint32_t stack_size = 8192,
					   const std::string &ip = std::string(), int port = 0);


#endif // __CAMERA_HPP__
