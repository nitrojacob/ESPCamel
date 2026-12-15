#pragma once

#include <cstdint>
#include "sdkconfig.h"

namespace stats {

#if CONFIG_PERF_STATS_ENABLED
/// Register the /stat WebSocket endpoint and start the periodic task-stats publisher.
void start_stat_service();

/// Record a video frame pushed to RTSP and any backpressure cooldown/drop observed.
void record_frame_sent();
void record_frame_drop(uint32_t cooldown_ms);
#else
inline void start_stat_service() {}
inline void record_frame_sent() {}
inline void record_frame_drop(uint32_t /*cooldown_ms*/) {}
#endif

} // namespace stats
