# The cores on which an OS service task created without an affinity may run (A733_SMP_SERVICE_MASK,
# include/a733_smp_placement.h; docs/designs/service-placement.md). Empty keeps the header's default, the service core
# alone. A value applies to every source of the build, so the default affinity agrees in every object.
set(SUNSTONE_SERVICE_MASK "" CACHE STRING "Service mask for OS tasks created without an affinity (empty: core 0 alone)")
if(NOT SUNSTONE_SERVICE_MASK STREQUAL "")
  add_compile_definitions(A733_SMP_SERVICE_MASK=${SUNSTONE_SERVICE_MASK})
endif()
# The network core (A733_SMP_NETWORK_CORE): a build whose OS image starts the network runs the IP task alone on core 5
# and keeps applications' default placement off it. Every source of the build sees it, so the default affinity agrees in
# every object.
if(SUNSTONE_A733_OS_RADIO_SCAN)
  add_compile_definitions(A733_SMP_NETWORK_CORE=5u)
endif()
