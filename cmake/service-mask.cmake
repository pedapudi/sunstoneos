# Declared placement (include/a733_smp_placement.h; docs/designs/service-placement.md). Every value applies to every
# source of the build, so the default affinities and the interrupt routes agree in every object.
#
# The service cores (A733_SMP_SERVICE_MASK): OS service tasks created without an affinity. Empty keeps the header's
# default, core 0 alone.
set(SUNSTONE_SERVICE_MASK "" CACHE STRING "Service mask for OS tasks created without an affinity (empty: core 0 alone)")
if(NOT SUNSTONE_SERVICE_MASK STREQUAL "")
  add_compile_definitions(A733_SMP_SERVICE_MASK=${SUNSTONE_SERVICE_MASK})
endif()
# A dedicated core for the network owner (A733_SMP_NETWORK_CORE): the radio owner, which runs the network task, held
# 44 to 45% of core 0 during a 250 Mbit/s download, so a build whose OS image starts the network gives it core 5 with
# its interrupt. Other builds leave the owner on the service core.
option(SUNSTONE_A733_BLUETOOTH_MEASURE "Measure Bluetooth receive processing on core 0" OFF)
if(SUNSTONE_A733_BLUETOOTH_MEASURE)
  add_compile_definitions(A733_SMP_NETWORK_CORE=0u)
elseif(SUNSTONE_A733_OS_RADIO_SCAN)
  add_compile_definitions(A733_SMP_NETWORK_CORE=5u)
endif()
