# Only a lifecycle diagnostic can reserve the performance mailbox in place of USB.
set(rate_source "${SUNSTONE_SOURCE_ROOT}/apps/thermal-perf/accel-rates.c")
target_sources(sunstone-a733-os-core PRIVATE "${rate_source}")
target_link_options(sunstone-a733-os-core INTERFACE -Wl,--wrap=os_perf_usb)
set_property(TARGET ${SUNSTONE_APPLICATION} APPEND PROPERTY SUNSTONE_APPLICATION_INPUTS
  "${rate_source}" "${SUNSTONE_SOURCE_ROOT}/apps/thermal-perf/accel-rates.h")
