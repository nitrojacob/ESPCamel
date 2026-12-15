set(srcs "")
if(CONFIG_PERF_STATS_ENABLED)
  set(srcs "stats.cpp")
endif()

idf_component_register(
  SRCS
    ${srcs}
  INCLUDE_DIRS
    .
  PRIV_REQUIRES
    comm
    esp_timer
)
