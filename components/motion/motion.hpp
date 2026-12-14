#pragma once

#include "freertos/FreeRTOS.h"
#include <cstdint>

namespace motion {
//Stops the wheels
void motion_init(void);
// Start the motion listener task which hosts the WebSocket /motion endpoint.
// priority: FreeRTOS task priority. stack_size: bytes for the task stack.
void start_motion_listener(UBaseType_t priority = tskIDLE_PRIORITY + 1, uint32_t stack_size = 4096);
} // namespace motion
