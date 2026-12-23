# Declared placement (include/a733_smp_placement.h; docs/designs/service-placement.md). Every value applies to every
# source of the build, so the default affinities and the interrupt routes agree in every object.
#
# The service cores (A733_SMP_SERVICE_MASK): OS service tasks created without an affinity. Empty keeps the header's
# default, core 0 alone.
set(SUNSTONE_SERVICE_MASK "" CACHE STRING "Service mask for OS tasks created without an affinity (empty: core 0 alone)")
if(NOT SUNSTONE_SERVICE_MASK STREQUAL "")
  add_compile_definitions(A733_SMP_SERVICE_MASK=${SUNSTONE_SERVICE_MASK})
endif()
# Heavy movable OS owners (radio, USB2, video decode/encode, G2D, deinterlace, SSH, Python) share the elastic A55
# pool (cores 1..5 minus declared real-time cores and core 1 while the NPU is open or declared), with their interrupts
# routed statically to core 0. Disabling SUNSTONE_A733_ELASTIC_POOL restores the dedicated core-5 radio placement for
# board comparison.
option(SUNSTONE_A733_BLUETOOTH_MEASURE "Measure Bluetooth receive processing on core 0" OFF)
option(SUNSTONE_A733_ELASTIC_POOL "Run heavy movable OS owners on the elastic A55 pool with static core-0 interrupts" ON)
if(SUNSTONE_A733_BLUETOOTH_MEASURE)
  add_compile_definitions(A733_SMP_NETWORK_CORE=0u)
elseif(SUNSTONE_A733_OS AND SUNSTONE_A733_ELASTIC_POOL)
  add_compile_definitions(A733_SMP_ELASTIC_POOL=1)
elseif(SUNSTONE_A733_OS AND SUNSTONE_RADIO)
  add_compile_definitions(A733_SMP_NETWORK_CORE=5u)
endif()
# INTID 194, the radio module's line, goes to the service core while the radio owner keeps its dedicated core
# (A733_SMP_RADIO_IRQ_CORE): the handler on core 0 then wakes the owner on core 5 across cores. This measures what that
# split costs the radio and core 0 before the design makes it the default (docs/designs/service-placement.md). It has
# no effect where the owner is on the service core already.
option(SUNSTONE_A733_RADIO_IRQ_ON_SERVICE_CORE "Route the radio interrupt (INTID 194) to the service core, with the radio owner on its own core" OFF)
if(SUNSTONE_A733_RADIO_IRQ_ON_SERVICE_CORE)
  add_compile_definitions(A733_SMP_RADIO_IRQ_ON_SERVICE_CORE=1)
endif()
