# The cores on which an OS service task created without an affinity may run (A733_SMP_SERVICE_MASK,
# include/a733_smp_placement.h; docs/designs/service-placement.md). Empty keeps the header's default, the service core
# alone. A value applies to every source of the build, so the default affinity agrees in every object. Applications'
# tasks created without an affinity run on the A55 cores outside the mask and the network core.
set(SUNSTONE_SERVICE_MASK "" CACHE STRING "Service mask for OS tasks created without an affinity (empty: core 0 alone)")
if(NOT SUNSTONE_SERVICE_MASK STREQUAL "")
  add_compile_definitions(A733_SMP_SERVICE_MASK=${SUNSTONE_SERVICE_MASK})
endif()
# The network core (A733_SMP_NETWORK_CORE): a build whose OS image starts the network runs the network service alone on
# core 5 and keeps applications' default placement off it. With FreeRTOS+TCP the service there is the IP task, and the
# radio owner stays on core 0. With the network task (SUNSTONE_NETWORK_TASK), which runs inside the radio owner and has
# no IP task, the radio owner and its interrupt take the network core (A733_SMP_RADIO_CORE), so the network's work
# leaves core 0. Every source of the build sees both, so the default affinity and the route agree in every object.
if(SUNSTONE_A733_OS_RADIO_SCAN)
  set(sunstone_network_core 5u)
  add_compile_definitions(A733_SMP_NETWORK_CORE=${sunstone_network_core})
  if(SUNSTONE_NETWORK_TASK)
    add_compile_definitions(A733_SMP_RADIO_CORE=${sunstone_network_core})
  endif()
endif()
