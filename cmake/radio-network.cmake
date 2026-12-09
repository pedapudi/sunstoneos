set(SUNSTONE_TCP_DIR "" CACHE PATH "External authenticated FreeRTOS+TCP source")
set(SUNSTONE_RSN_DIR "" CACHE PATH "External authenticated wpa_supplicant source")
set(SUNSTONE_NETWORK_C_HEADERS "" CACHE PATH "Freestanding toolchain C headers")
if(SUNSTONE_TCP_DIR AND SUNSTONE_RSN_DIR)
  get_filename_component(network_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  execute_process(COMMAND "${Python3_EXECUTABLE}" "${network_root}/checks/radio-network.py"
    --verify-source "${SUNSTONE_TCP_DIR}" RESULT_VARIABLE network_verify)
  if(NOT network_verify EQUAL 0)
    message(FATAL_ERROR "FreeRTOS+TCP source authentication failed")
  endif()
  if(NOT COMMAND sunstone_enable_radio_security)
    include("${network_root}/cmake/radio-security.cmake")
  endif()
  get_target_property(network_base_sources kernel-check SOURCES)
  list(REMOVE_ITEM network_base_sources checks/kernel.c checks/fp-context.S)
  set(network_sources)
  foreach(source IN LISTS network_base_sources)
    if(NOT IS_ABSOLUTE "${source}")
      set(source "${network_root}/${source}")
    endif()
    list(APPEND network_sources "${source}")
  endforeach()
  file(GLOB tcp_sources "${SUNSTONE_TCP_DIR}/source/*.c")
  # A minimal incoming SYN can be shorter than its option-bearing SYN-ACK.
  set(tcp_return "${CMAKE_CURRENT_BINARY_DIR}/FreeRTOS_TCP_Transmission_IPv4.c")
  apply_build_patch("${tcp_return}" "${SUNSTONE_TCP_DIR}/source/FreeRTOS_TCP_Transmission_IPv4.c"
    "${network_root}/patches/freertos-tcp-ipv4-return-checksum.patch")
  list(REMOVE_ITEM tcp_sources "${SUNSTONE_TCP_DIR}/source/FreeRTOS_TCP_Transmission_IPv4.c")
  list(APPEND tcp_sources "${tcp_return}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${SUNSTONE_TCP_DIR}/source/FreeRTOS_TCP_Transmission_IPv4.c"
    "${network_root}/patches/freertos-tcp-ipv4-return-checksum.patch")
  # A datagram whose next hop has no ARP entry waits for the ARP reply instead of being dropped, and a received segment
# is acknowledged when an earlier ACK is still postponed (at least every second segment). TCP data waits in its stream
# while the network interface has no room for another frame (sunstone_net_tx_room). The IP task's event queue and
# the network buffers' descriptors take their storage from sunstone_net_memory when the stack starts, and the unit
# exports the IP task's entry so that the OS can start it at EL1.
  foreach(held ARP:freertos-tcp-arp-hold UDP_IPv4:freertos-tcp-udp-arp-hold
    TCP_Transmission:freertos-tcp-send IP:freertos-tcp-event-queue-ledger)
    string(REPLACE ":" ";" held "${held}")
    list(GET held 0 held_unit)
    list(GET held 1 held_patch)
    apply_build_patch("${CMAKE_CURRENT_BINARY_DIR}/FreeRTOS_${held_unit}.c" "${SUNSTONE_TCP_DIR}/source/FreeRTOS_${held_unit}.c"
      "${network_root}/patches/${held_patch}.patch")
    list(REMOVE_ITEM tcp_sources "${SUNSTONE_TCP_DIR}/source/FreeRTOS_${held_unit}.c")
    list(APPEND tcp_sources "${CMAKE_CURRENT_BINARY_DIR}/FreeRTOS_${held_unit}.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${SUNSTONE_TCP_DIR}/source/FreeRTOS_${held_unit}.c" "${network_root}/patches/${held_patch}.patch")
  endforeach()
# DNS runs in the IP task; use its actual nonblocking socket internals.
set_property(SOURCE "${SUNSTONE_TCP_DIR}/source/FreeRTOS_DNS.c" APPEND PROPERTY
  COMPILE_DEFINITIONS DNS_BindSocket=sunstone_net_dns_bind DNS_CloseSocket=sunstone_net_dns_close)
  apply_build_patch("${CMAKE_CURRENT_BINARY_DIR}/BufferAllocation_1.c"
    "${SUNSTONE_TCP_DIR}/source/portable/BufferManagement/BufferAllocation_1.c" "${network_root}/patches/freertos-tcp-buffers-ledger.patch")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${SUNSTONE_TCP_DIR}/source/portable/BufferManagement/BufferAllocation_1.c" "${network_root}/patches/freertos-tcp-buffers-ledger.patch")
  add_executable(radio-network-model EXCLUDE_FROM_ALL ${network_sources} ${tcp_sources}
    "${FREERTOS_DIR}/event_groups.c" "${FREERTOS_DIR}/portable/MemMang/heap_4.c"
    "${CMAKE_CURRENT_BINARY_DIR}/BufferAllocation_1.c"
    "${network_root}/network/allocator.c" "${network_root}/runtime/memmove.c" "${network_root}/checks/radio-network.c"
    "${network_root}/drivers/net/aic8800_network.c" "${network_root}/drivers/net/sunstone_net.c"
    "${network_root}/drivers/net/sunstone_sntp.c" "${network_root}/drivers/net/aic8800_data.c" "${network_root}/drivers/net/aic8800_wifi.c"
    "${network_root}/drivers/net/aic8800_runtime.c" "${network_root}/drivers/net/aic8800_firmware.c"
    "${network_root}/drivers/net/aic8800_sdio_transport.c" "${network_root}/drivers/net/aic8800_sdio_codec.c"
    "${network_root}/drivers/storage/sdio_card.c" "${network_root}/drivers/storage/sunxi_sdio.c"
    "${network_root}/drivers/storage/storage_digest.c")
  foreach(property INCLUDE_DIRECTORIES COMPILE_OPTIONS LINK_OPTIONS LINK_DEPENDS COMPILE_DEFINITIONS)
    get_target_property(value kernel-check ${property})
    set_property(TARGET radio-network-model PROPERTY ${property} "${value}")
  endforeach()
  # The model has no unified ledger, so its heap also holds the stack's large storage (network/allocator.c): each of the
  # service's 4 sockets' streams (3,352,160 + 5,840 bytes), the segment table, the 1,160 frames (1,781,760 bytes) with
  # their descriptors and the IP task's queue, beside the kernel's 256 KiB: about 15.6 MB.
  target_compile_definitions(radio-network-model PRIVATE "SUNSTONE_NET_HEAP_BYTES=(16u*1024u*1024u)")
  target_include_directories(radio-network-model BEFORE PRIVATE "${network_root}/network/include" "${SUNSTONE_NETWORK_C_HEADERS}")
  target_include_directories(radio-network-model PRIVATE "${SUNSTONE_TCP_DIR}/source/include" "${SUNSTONE_TCP_DIR}/source/portable/Compiler/GCC")
  sunstone_enable_radio_security(radio-network-model "${SUNSTONE_RSN_DIR}")
  # Optionally run every RSN primitive through the pinned OpenSSL library and
  # add station SAE, as an SAE image would.
  option(SUNSTONE_RADIO_SAE "Use OpenSSL and station SAE in radio-network-model" OFF)
  if(SUNSTONE_RADIO_SAE)
    include("${network_root}/cmake/openssl.cmake")
    sunstone_enable_radio_sae(radio-network-model "${SUNSTONE_RSN_DIR}")
    target_sources(radio-network-model PRIVATE "${network_root}/checks/sae-openssl-native.c")
    set_source_files_properties("${network_root}/checks/sae-openssl-native.c" PROPERTIES COMPILE_OPTIONS "-Wno-unused-parameter")
  endif()
  set_source_files_properties(${tcp_sources} PROPERTIES COMPILE_OPTIONS "-Wno-unused-parameter")
  get_target_property(network_link_options radio-network-model LINK_OPTIONS)
  list(FILTER network_link_options EXCLUDE REGEX "Map,")
  set_property(TARGET radio-network-model PROPERTY LINK_OPTIONS "${network_link_options}")
  target_link_options(radio-network-model PRIVATE "-Wl,--wrap=FreeRTOS_sendto" "-Wl,--wrap=FreeRTOS_accept" "-Wl,--wrap=prvHandleListen_IPV4" "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/radio-network-model.map")
  set_target_properties(radio-network-model PROPERTIES SUFFIX ".elf")
endif()
