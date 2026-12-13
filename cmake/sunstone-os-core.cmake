# OS implementation and device owners, independent of application sources.
include("${CMAKE_CURRENT_LIST_DIR}/latency-instrumentation.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/codegen-align.cmake")
option(SUNSTONE_A733_OS "Build the integrated OS image" OFF)
option(SUNSTONE_A733_OS_SD_WRITE "OS image whose SD0 owner task writes the card under runner-admitted bounds (write-capable: the runner needs a coordinator approval record)" OFF)
option(SUNSTONE_A733_OS_SD_SDR104_200 "Use 200 MHz SDR104 at 1.8 V on SMHC0" ON)
option(SUNSTONE_A733_OS_USB_CLASSES "OS input, serial and camera host services" OFF)
option(SUNSTONE_A733_OS_USB_JPEG "OS camera MJPEG hardware decoder" OFF)
option(SUNSTONE_A733_OS_DMA "Adopted DMA0 RAM-copy service with normal retirement" OFF)
option(SUNSTONE_A733_OS_RADIO_SCAN "Radio station that scans and returns: board workload 3, no USB host, scan-only profile, normal return" OFF)
option(SUNSTONE_A733_OS_CLASSIC_PROFILES "Classic HID and serial profiles on the radio owner" OFF)
option(SUNSTONE_A733_OS_GPU "OS GPU compute queue" OFF)
option(SUNSTONE_SSH_PROFILE "The SSH service's time per stage and its stats command (apps/os/ssh.c struct conn_stats)" OFF)
option(SUNSTONE_MICROPYTHON "Embed MicroPython in the SSH service" ON)
option(SUNSTONE_SYSINFO_NO_RT_TASK_TIME "Omit per-task CPU time on cores 1-7 while retaining task inventory and IRQ accounting" ON)
option(SUNSTONE_CPU0_PERIODIC_TICK "Retain CPU0's periodic scheduler tick for comparison measurements" OFF)
option(SUNSTONE_G2D_CONVERT_VARIANTS "G2D convert variants for the g2d-convert board stage only (include/a733_g2d_convert.h)" OFF)
if(SUNSTONE_G2D_CONVERT_VARIANTS AND NOT SUNSTONE_APPLICATION STREQUAL "g2d-convert")
  message(FATAL_ERROR "SUNSTONE_G2D_CONVERT_VARIANTS is for the g2d-convert board stage only")
endif()
option(SUNSTONE_GPU_TIMING "Capture optional GPU job timing records" OFF)
option(SUNSTONE_GPU_NSI_PMU "Capture experimental GPU master NSI traffic counters" OFF)
if(SUNSTONE_GPU_NSI_PMU AND NOT SUNSTONE_GPU_TIMING)
  message(FATAL_ERROR "SUNSTONE_GPU_NSI_PMU requires SUNSTONE_GPU_TIMING")
endif()
if(SUNSTONE_GPU_TIMING AND NOT SUNSTONE_A733_OS_GPU)
  message(FATAL_ERROR "SUNSTONE_GPU_TIMING requires SUNSTONE_A733_OS_GPU")
endif()
option(SUNSTONE_A733_OS_GPU_RECOVERY_TEST
  "Withhold one completion until the ordinary job deadline in a qualification image" OFF)
set(SUNSTONE_A733_OS_GPU_BISECT "" CACHE STRING
  "GPU diagnostic limit: constructor, firmware, jobs:N or layer:K")
# The render path beside the compute queue (include/gpu_render.h).
option(SUNSTONE_GPU_RENDER "Link the GPU render path into the OS image" OFF)
if(SUNSTONE_GPU_RENDER AND NOT SUNSTONE_A733_OS_GPU)
  message(FATAL_ERROR "SUNSTONE_GPU_RENDER requires SUNSTONE_A733_OS_GPU")
endif()
option(SUNSTONE_GPU_FAST_TIMING "Capture optional GPU IRQ-entry counter timestamps" OFF)
set(SUNSTONE_GPU_FW_CONFIG_FLAGS "0" CACHE STRING "Optional PowerVR firmware sysdata.config_flags bitmask")
set(SUNSTONE_GPU_APM_LATENCY_MS "10" CACHE STRING "PowerVR active power management idle latency in milliseconds")
option(SUNSTONE_NPU_WAKE_TIMING "Capture the NPU interrupt entry and producer resume counters in the EL0 ring" OFF)
option(SUNSTONE_ACCEL_PLL_WATCH "Read PLL_NPU around every PLL_GPU0 write and at the next NPU completion" OFF)
# The NSI port 6 and 18 traffic counters (include/a733_nsi_counters.h), reached by the GPU owner task through the GPU call
# gateway. A diagnostic: off by default.
option(SUNSTONE_ACCEL_NSI_COUNTERS "Give the GPU owner task the NSI port 6 and 18 traffic counters" OFF)
if(SUNSTONE_ACCEL_NSI_COUNTERS AND NOT SUNSTONE_A733_OS_GPU)
  message(FATAL_ERROR "SUNSTONE_ACCEL_NSI_COUNTERS requires SUNSTONE_A733_OS_GPU")
endif()
if(SUNSTONE_ACCEL_NSI_COUNTERS AND SUNSTONE_GPU_NSI_PMU)
  message(FATAL_ERROR "SUNSTONE_ACCEL_NSI_COUNTERS and SUNSTONE_GPU_NSI_PMU would both own the port 6 counter bank")
endif()
if(SUNSTONE_ACCEL_PLL_WATCH AND NOT SUNSTONE_A733_OS_GPU)
  message(FATAL_ERROR "SUNSTONE_ACCEL_PLL_WATCH requires SUNSTONE_A733_OS_GPU")
endif()
option(SUNSTONE_A733_OS_CORE "Build the OS core without an application" OFF)
option(SUNSTONE_A733_CPU_TOPOLOGY "Expose read-only topology and per-core architectural observations" OFF)
option(SUNSTONE_A733_OS_HELLO "Build the hello-compute OS image" OFF)
option(SUNSTONE_A733_OS_STACK_WATERMARK "Measure native EL1 stack writes and verify task guard translations" OFF)
option(SUNSTONE_A733_OS_RESIDENT_STOP_ON_FINISH
  "Diagnostic resident image: stop watchdog renewal when the application finishes" OFF)
option(SUNSTONE_A733_HW_FACTS "Record the hardware facts table on every core before the scheduler (docs/hardware/a733-facts-probe.md)" OFF)
# SUNSTONE_A733_OS_CPU_RETURN is removed. A build directory configured before the removal keeps it in its cache,
# and CMake cannot tell a cached value from one on this configure's command line, so the entry is dropped with a
# warning instead of failing the configure. Nothing reads it.
if(DEFINED CACHE{SUNSTONE_A733_OS_CPU_RETURN})
  if(SUNSTONE_A733_OS_CPU_RETURN)
    message(WARNING "SUNSTONE_A733_OS_CPU_RETURN is removed and ignored: every OS image links the returning lifetime, "
      "and the runner's contract selects it (docs/designs/one-os-image.md)")
  endif()
  unset(SUNSTONE_A733_OS_CPU_RETURN CACHE)
endif()
if(NOT SUNSTONE_A733_OS AND NOT SUNSTONE_A733_OS_CORE AND NOT SUNSTONE_A733_OS_HELLO)
  return()
endif()
include_guard(GLOBAL)
# Every OS image links the returning lifetime and selects it at run time from the contract magic. A service whose
# retirement is qualified only for that lifetime (the RAM-copy DMA service) and the GPU qualification builds make an
# image that admits the returning lifetime alone (SUNSTONE_A733_OS_RETURN_ONLY). The scanning radio station retires
# only in the returning lifetime; a resident image never retires its services, so the station image admits the
# returning and resident lifetimes and refuses only the supervised one (SUNSTONE_A733_OS_NO_SUPERVISED).
set(os_return_only OFF)
set(os_no_supervised OFF)
set(os_usb_failure_test OFF)
set(os_usb_return OFF)
# The USB host diagnostics run in the returning lifetime with the registered host and Type-C retirement: the
# empty-port diagnostic, which fails after measuring its owners, and the webcam frame and the serial probe, which finish
# normally. The esp-flash application (apps/esp-flash), a USB serial client that finishes normally, runs in the same
# lifetime.
if(SUNSTONE_APPLICATION STREQUAL "usb-empty-fail" OR SUNSTONE_APPLICATION STREQUAL "usb-webcam" OR
   SUNSTONE_APPLICATION STREQUAL "usbserial-probe" OR SUNSTONE_APPLICATION STREQUAL "esp-flash")
  if(NOT SUNSTONE_A733_OS_USB_CLASSES OR SUNSTONE_A733_OS_USB_JPEG OR SUNSTONE_A733_OS_SD_WRITE OR
     SUNSTONE_A733_OS_RADIO_SCAN OR SUNSTONE_A733_OS_GPU OR SUNSTONE_A733_OS_DMA)
    message(FATAL_ERROR "${SUNSTONE_APPLICATION} requires USB classes without JPEG, SD writes, radio, GPU or DMA")
  endif()
  if(SUNSTONE_APPLICATION STREQUAL "usb-empty-fail")
    set(os_usb_failure_test ON)
  endif()
  set(os_usb_return ON)
  set(os_return_only ON)
endif()
if(SUNSTONE_A733_OS_DMA OR SUNSTONE_A733_OS_GPU_RECOVERY_TEST OR SUNSTONE_A733_OS_GPU_BISECT)
  set(os_return_only ON)
endif()
if(SUNSTONE_A733_OS_RADIO_SCAN)
  set(os_no_supervised ON)
endif()
if(SUNSTONE_A733_OS_GPU_RECOVERY_TEST AND
   (NOT SUNSTONE_A733_OS_GPU OR NOT SUNSTONE_APPLICATION STREQUAL "gpu-lifecycle"))
  message(FATAL_ERROR "GPU recovery qualification requires the returning GPU lifecycle image")
endif()
# Only the USB host diagnostics select returning USB class retirement.
if(SUNSTONE_A733_OS_USB_CLASSES AND os_return_only AND NOT os_usb_return)
  message(FATAL_ERROR "The USB class services exclude the returning lifetime, which this image's options require")
endif()
if(SUNSTONE_A733_OS_USB_CLASSES AND NOT SUNSTONE_BOARD_USB2_IRQ)
  message(FATAL_ERROR "USB class services require SUNSTONE_BOARD_USB2_IRQ=ON")
endif()
if(SUNSTONE_A733_OS_USB_JPEG AND SUNSTONE_A733_OS_GPU_LINEAR)
  message(FATAL_ERROR "USB JPEG owns runtime NC allocation; other device owners need allocator serialization")
endif()
if(SUNSTONE_A733_OS_USB_JPEG AND NOT SUNSTONE_A733_OS_USB_CLASSES)
  message(FATAL_ERROR "USB JPEG requires USB class services")
endif()
# The OS image programs the IOMMU through its one owner (drivers/iommu/a733_iommu_owner.c, docs/iommu.md). USB JPEG
# still programs it through drivers/iommu/a733_iommu.c, so the two would share the banks with no common state. The
# two files also define one symbol, a733_iommu_programmer, so a link of both fails even without this refusal.
if(SUNSTONE_A733_OS_USB_JPEG)
  message(FATAL_ERROR "USB JPEG programs the IOMMU through drivers/iommu/a733_iommu.c; the OS image's IOMMU owner "
    "must be its only programmer, so USB JPEG is refused until its decoder attaches through the owner")
endif()
if(NOT SUNSTONE_BOARD_SUPERVISED OR NOT TARGET sunstone-a733-board)
  message(FATAL_ERROR "The OS kit requires the supervised native board composition")
endif()
if(NOT NEWLIB_ROOT OR NOT NEWLIB_SMP_ROOT)
  message(FATAL_ERROR "The OS kit requires the pinned SMP C and C++ runtime")
endif()
set(os_gpu_bisect_definitions)
if(SUNSTONE_A733_OS_GPU_BISECT)
  if(NOT SUNSTONE_A733_OS_GPU)
    message(FATAL_ERROR "GPU diagnostics require the queue")
  endif()
  if(NOT SUNSTONE_A733_OS_GPU_BISECT MATCHES "^(constructor|firmware|jobs:([1-9][0-9]*)|layer:([0-9]|[1-9][0-9]|1[0-9][0-9]|2[0-4][0-9]|25[0-4]))$")
    message(FATAL_ERROR "GPU diagnostic limit must be constructor, firmware, jobs:N or layer:K (K < 255)")
  endif()
  set(os_bisect_limit 0)
  if(CMAKE_MATCH_1 STREQUAL "constructor")
    set(os_bisect_stage 1)
  elseif(CMAKE_MATCH_1 STREQUAL "firmware")
    set(os_bisect_stage 2)
  elseif(CMAKE_MATCH_2)
    set(os_bisect_stage 3)
    set(os_bisect_limit ${CMAKE_MATCH_2})
  else()
    set(os_bisect_stage 4)
    set(os_bisect_limit ${CMAKE_MATCH_3})
  endif()
  set(os_gpu_bisect_definitions SUNSTONE_A733_OS_GPU_BISECT=1
    OS_GPU_BISECT_STAGE=${os_bisect_stage} OS_GPU_BISECT_LIMIT=${os_bisect_limit}u)
endif()
if(SUNSTONE_A733_OS_GPU)
  set(SUNSTONE_GPU_FIRMWARE "" CACHE FILEPATH "Pinned A733 GPU firmware")
  if(NOT SUNSTONE_GPU_FIRMWARE)
    message(FATAL_ERROR "The GPU linear build requires SUNSTONE_GPU_FIRMWARE")
  endif()
  file(SHA256 "${SUNSTONE_GPU_FIRMWARE}" os_gpu_firmware_hash)
  if(NOT os_gpu_firmware_hash STREQUAL "1db1c399c17401d1f79d46c880db81c724d748c784d4639433b076aba2f9c0d2")
    message(FATAL_ERROR "GPU firmware identity refused")
  endif()
endif()
set(os_root "${SUNSTONE_SOURCE_ROOT}")
set(os_build "${CMAKE_CURRENT_BINARY_DIR}/os-image")
file(MAKE_DIRECTORY "${os_build}")
get_target_property(os_sources sunstone-a733-board SOURCES)
list(REMOVE_ITEM os_sources "$<TARGET_OBJECTS:a733-board-usb2-host>"
  "${os_root}/network/allocator.c" "${FREERTOS_DIR}/portable/MemMang/heap_5.c"
  "${os_root}/platform/a733/memory_reservations.c" "${os_root}/platform/a733/memory_uncached.c"
  "${board_build}/boot-host-irq.c" "${board_build}/boot-supervised.c" "${board_build}/boot.c" "${board_build}/build-id.c"
  "${os_root}/apps/board/admission.c" "${os_root}/apps/board/identity.c"
  "${os_root}/apps/board/client.c" "${os_root}/apps/board/usb0.c" "${os_root}/apps/board/session.c")
# One EL3 boot for both lifetimes: the patch branches on the lifetime that admission verified from the contract magic
# (a733_smp_lifetime in apps/os/admission.c) for the watchdog readback, the result magic and the cores' held startup.
apply_build_patch("${os_build}/boot.c" "${board_build}/boot-supervised.c" "${os_root}/apps/os/boot.patch")
# Every core flushes the sealed session's Nonsecure alias at EL1 entry (apps/os/sealed.c). The vectors then add the
# returning lifetime's success return, fault words, breadcrumb calls and EL0 fault admission, each taken only under that
# lifetime (apps/os/vectors.patch).
apply_build_patch("${os_build}/continue-sealed.S" "${storage_build}/continue.S" "${os_root}/apps/os/continue-sealed.patch")
apply_build_patch("${os_build}/continue.S" "${os_build}/continue-sealed.S" "${os_root}/apps/os/vectors.patch")
list(REMOVE_ITEM os_sources "${storage_build}/continue.S")
list(APPEND os_sources "${os_build}/continue.S")
# Retained per-core fault records and their previous-boot report
# (docs/fault-capture.md); SUNSTONE_A733_FAULT_PAGE enables them.
set(os_added apps/os/admission.c apps/os/lifetime.c apps/os/sealed.c apps/os/identity.c apps/os/irq.c apps/os/services.c apps/os/supervisor-wait.c apps/os/start.c apps/os/device-memory.c
  runtime/obs.c runtime/obs-account.c runtime/obs-log.c apps/os/obs-registry.c apps/os/obs-devices.c
  apps/os/obs-accel.c apps/os/obs-owner-stats.c apps/os/obs-log.c apps/os/net-observe.c
  kernel/umem/umem_policy.c arch/aarch64/umem_cpu.c
  runtime/cpu_topology_app.c
  apps/os/usb-service.c apps/os/large.c apps/os/large_load.c apps/os/memory.c apps/os/shared-heap.c drivers/storage/sunxi_mmc.c drivers/storage/a733_mmc_platform.c drivers/storage/a733_mmc_platform_native.c drivers/storage/fat32_ro.c drivers/storage/storage_digest.c drivers/storage/storage_digest_extensions.c drivers/storage/storage_digest_ce.S kernel/appmem/app_region.c kernel/appmem/large_admit.c kernel/umem/umem.c apps/os/application.c apps/os/session.c apps/os/grants.c apps/os/usb0.c apps/os/client.c apps/os/capture.c
  runtime/deadline.c runtime/deadline-a733.c
  runtime/newlib.c runtime/newlib_smp.c runtime/newlib_syscalls_smp.c runtime/new_delete.cc runtime/cxx_terminate.cc
  apps/os/thermal.c apps/os/i2c.c drivers/i2c/a733_i2c_bus.c apps/os/serial.c apps/os/hio.c drivers/uart/a733_uart.c drivers/uart/a733_uart_bus.c drivers/uart/a733_uart_stream.c apps/os/rtc.c drivers/rtc/a733_rtc.c apps/os/g2d.c drivers/g2d/a733_g2d.c drivers/g2d/a733_g2d_rotate.c drivers/g2d/a733_g2d_convert.c apps/os/iommu.c apps/os/iommu-space.c drivers/iommu/a733_iommu_owner.c apps/os/video_decode.c apps/os/video_encode.c apps/os/watchdog.c platform/a733-smp-cached/irq_table.c drivers/thermal/a733_thermal.c
  drivers/thermal/a733_thermal_native.c drivers/gpu/gicv3_spi.c platform/a733/fault.S platform/a733/fault.c
  # The shell (docs/designs/ssh.md 7, 8): its sessions, parser, built-ins and pipes, the OS's command table
  # (apps/os/ssh-info.c) and the USB0 console that runs it with no network (apps/os/console.c). The SSH service
  # (sunstone-a733-os-ssh) is its second transport.
  network/ssh/ssh_session.c network/ssh/ssh_shell.c network/ssh/ssh_token.c network/ssh/ssh_commands.c
  network/ssh/ssh_pipe.c
  apps/os/ssh-info.c apps/os/obs-view.c apps/os/console.c)
if(SUNSTONE_A733_OS_SD_WRITE)
  # One SD0 owner task serves the loader's reads and the FAT32 write service (apps/os/sd_owner.c); the SD core is built with its write path.
  list(APPEND os_added apps/os/sd_owner.c drivers/storage/a733_storage_bounds.c drivers/storage/a733_storage_update.c drivers/storage/storage_wait.c)
endif()
set(os_patches "${os_root}/apps/os/boot.patch" "${os_root}/apps/os/continue-sealed.patch" "${os_root}/apps/os/vectors.patch")
set(os_link_base "${storage_build}/link.ld")
if(SUNSTONE_A733_OS_USB_CLASSES)
  list(APPEND os_added apps/os/usb-memory.c)
endif()
# The sealed session's section, last in the read-only CODE block (apps/os/sealed.c).
apply_build_patch("${os_build}/link-os.ld" "${os_link_base}" "${os_root}/apps/os/sealed-link.patch")
list(APPEND os_patches "${os_root}/apps/os/sealed-link.patch")
set(os_generated "${os_build}/boot.c" "${os_build}/continue-sealed.S" "${os_build}/continue.S")
set(os_tinyusb_sources "${TINYUSB_DIR}/src/device/usbd.c"
    "${TINYUSB_DIR}/src/osal/osal.h" "${TINYUSB_DIR}/src/osal/osal_none.h")
set(os_tinyusb_units "${os_build}/usbd-stack.c"
    "${os_build}/sunstone_usbd_osal.h" "${os_build}/sunstone_usbd_osal_none.h")
set(os_tinyusb_patches "${os_root}/patches/tinyusb-stack-usbd.patch"
    "${os_root}/patches/tinyusb-stack-osal.patch" "${os_root}/patches/tinyusb-stack-osal-none.patch")
foreach(index RANGE 0 2)
  list(GET os_tinyusb_sources ${index} original)
  list(GET os_tinyusb_units ${index} generated)
  list(GET os_tinyusb_patches ${index} patch)
  apply_build_patch("${generated}" "${original}" "${patch}")
endforeach()
list(REMOVE_ITEM os_sources "${TINYUSB_DIR}/src/device/usbd.c")
list(APPEND os_sources "${os_build}/usbd-stack.c")
list(APPEND os_generated ${os_tinyusb_units})
list(APPEND os_external_inputs ${os_tinyusb_sources})
list(APPEND os_patches ${os_tinyusb_patches})
# The radio station is in every image: the board's own radio composition serves the radio workloads, and the session
# grants it with the radio device (apps/os/session.c). Its owner and client report resident progress through the
# patched main.c.
list(APPEND os_added apps/os/radio.c apps/os/wifi_credential.c drivers/net/a733_radio_events.c)
if(SUNSTONE_A733_BLUETOOTH_MEASURE)
  if(NOT SUNSTONE_A733_OS_RADIO_SCAN OR SUNSTONE_CONTROL_IRQ OR SUNSTONE_IRQ_COUNT OR SUNSTONE_LATENCY)
    message(FATAL_ERROR "Bluetooth measurements need the radio scan image without other IRQ measurement modes")
  endif()
  list(APPEND os_added apps/os/bluetooth-measure.c)
endif()
if(SUNSTONE_A733_OS_RADIO_SCAN)
  if(SUNSTONE_A733_OS_SD_WRITE)
    list(APPEND os_added apps/os/wifi_card.c apps/os/wifi-card-format.c)
  endif()
  list(APPEND os_added apps/os/radio_scan.c apps/os/ce_probe.c drivers/crypto/a733_ce_events.c)
  # The Bluetooth controller service runs on the radio owner (apps/os/bluetooth.c, docs/designs/bluetooth-bringup.md).
  # It is in every radio station image; a session that declares the bluetooth device starts it.
  list(APPEND os_added apps/os/bluetooth.c drivers/bluetooth/bt_h4.c drivers/bluetooth/bt_hci.c drivers/bluetooth/bt_le.c
    drivers/bluetooth/bt_unique.c drivers/bluetooth/bt_gatt.c drivers/bluetooth/bt_gatts.c
    drivers/bluetooth/bt_le_security.c drivers/bluetooth/bt_smp.c drivers/bluetooth/bt_smp_crypto.c
    drivers/bluetooth/sunstone_ble_bonds.c drivers/bluetooth/sunstone_hogp.c)
  # Bluetooth can pair before the Wi-Fi supplicant has an allocation context.
  file(READ "${os_root}/sources.lock.json" os_source_lock)
  string(JSON os_tinycrypt_dir GET "${os_source_lock}" bluetooth-tinycrypt directory)
  string(JSON os_tinycrypt_files GET "${os_source_lock}" bluetooth-tinycrypt files)
  string(JSON os_tinycrypt_count LENGTH "${os_tinycrypt_files}")
  math(EXPR os_tinycrypt_last "${os_tinycrypt_count}-1")
  set(os_tinycrypt "${SUNSTONE_SOURCE_CACHE}/${os_tinycrypt_dir}")
  if(NOT IS_DIRECTORY "${os_tinycrypt}")
    message(FATAL_ERROR "Fetch the Bluetooth AES backend with tools/fetch-sources.py bluetooth-tinycrypt")
  endif()
  foreach(index RANGE 0 ${os_tinycrypt_last})
    string(JSON name MEMBER "${os_tinycrypt_files}" ${index})
    string(JSON expected GET "${os_tinycrypt_files}" "${name}")
    set(input "${os_tinycrypt}/${name}")
    file(SHA256 "${input}" actual)
    if(NOT actual STREQUAL expected)
      message(FATAL_ERROR "Pinned Bluetooth AES backend differs: ${name}")
    endif()
    list(APPEND os_external_inputs "${input}")
    if(name MATCHES "\\.c$")
      list(APPEND os_sources "${input}")
    endif()
  endforeach()
  # The data stage's measurement peer (tools/lan_peer.py) is found by a UDP broadcast. Some access points drop
  # broadcasts between stations; a build for such a network names the peer's IPv4 address here, and each second ask
  # goes to it. Leave it empty in any build whose image is kept or shared: the address is the local network's.
  set(SUNSTONE_LAN_PEER "" CACHE STRING "IPv4 address of the data stage's measurement peer, or empty")
  option(SUNSTONE_RADIO_TEST_REASSOCIATE "Stage 7 self-caused disconnect and reassociation recovery test" OFF)
  if(SUNSTONE_LAN_PEER)
    if(NOT SUNSTONE_LAN_PEER MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
      message(FATAL_ERROR "SUNSTONE_LAN_PEER must be a dotted IPv4 address")
    endif()
    set(os_lan_peer "SUNSTONE_LAN_PEER=${CMAKE_MATCH_1},${CMAKE_MATCH_2},${CMAKE_MATCH_3},${CMAKE_MATCH_4}")
  endif()
endif()
# The network task (docs/network-task.md) on the radio's data path: the radio owner runs it on core 5 beside the radio's
# interrupt (drivers/net/aic8800_netdev.c), and the data stage's client uses its sockets. It serves the local and HTTP
# exchanges (apps/board/radio.c). The sources and lwIP files are those checks/net-task.py builds, from the pinned lwIP
# (sources.lock.json).
set(os_network_task)
set(os_lwip "${SUNSTONE_SOURCE_CACHE}/lwip-af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75/src")
if(NOT EXISTS "${os_lwip}/core/init.c")
  message(FATAL_ERROR "The network task needs lwIP: python3 tools/fetch-sources.py lwip")
endif()
list(APPEND os_added network/net.c network/net_lwip.c network/sntp.c runtime/wallclock.c network/sockring.c network/reorder.c network/tcp/tcp.c
  network/tcp/tcp_in.c network/tcp/tcp_out.c network/tcp/tcp_loss.c network/tcp/tcp_cc.c network/tcp/tcp_rate.c
  network/tcp/tcp_bbr.c drivers/net/aic8800_netdev.c
  drivers/net/aic8800_frame_trace.c)
set(lwip_patched_sources core/dns.c core/netif.c core/pbuf.c core/raw.c core/udp.c
  core/ipv4/dhcp.c core/ipv4/ip4.c core/ipv4/ip4_frag.c core/ipv4/igmp.c netif/ethernet.c
  apps/mdns/mdns.c apps/mdns/mdns_domain.c apps/mdns/mdns_out.c)
foreach(name core/init.c core/def.c core/dns.c core/inet_chksum.c core/ip.c core/mem.c core/memp.c core/netif.c
    core/pbuf.c core/raw.c core/udp.c core/ipv4/dhcp.c core/ipv4/etharp.c core/ipv4/icmp.c core/ipv4/ip4.c
    core/ipv4/ip4_addr.c core/ipv4/ip4_frag.c core/ipv4/igmp.c netif/ethernet.c
    apps/mdns/mdns.c apps/mdns/mdns_domain.c apps/mdns/mdns_out.c)
  get_filename_component(unit "${name}" NAME)
  if(name IN_LIST lwip_patched_sources)
    set(lwip_patch "${os_root}/patches/lwip-${unit}.patch")
    set(lwip_unit "${os_build}/lwip-${unit}")
    apply_build_patch("${lwip_unit}" "${os_lwip}/${name}" "${lwip_patch}")
    list(APPEND os_external_inputs "${os_lwip}/${name}")
    list(APPEND os_generated "${lwip_unit}")
    list(APPEND os_patches "${lwip_patch}")
  else()
    set(lwip_unit "${os_lwip}/${name}")
  endif()
  list(APPEND os_network_task "${lwip_unit}")
endforeach()
set(lwip_mdns_header "lwip/apps/mdns_priv.h")
set(lwip_port_headers "${os_build}/lwip-port")
file(MAKE_DIRECTORY "${lwip_port_headers}/lwip/apps")
set(lwip_mdns_patch "${os_root}/patches/lwip-mdns_priv.h.patch")
apply_build_patch("${lwip_port_headers}/${lwip_mdns_header}" "${os_lwip}/include/${lwip_mdns_header}" "${lwip_mdns_patch}")
list(APPEND os_external_inputs "${os_lwip}/include/${lwip_mdns_header}")
list(APPEND os_generated "${lwip_port_headers}/${lwip_mdns_header}")
list(APPEND os_patches "${lwip_mdns_patch}")
file(GLOB_RECURSE os_network_headers "${os_root}/network/*.h")
list(FILTER os_network_headers EXCLUDE REGEX "/network/include/")
list(APPEND os_external_inputs ${os_network_headers} "${os_root}/include/aic8800_netdev.h")
# The resident progress reports and the returning lifetime's hooks (failure return, PMIC stop, supervisor).
apply_build_patch("${os_build}/main.c" "${os_root}/apps/board/main.c" "${os_root}/apps/os/main.patch")
list(REMOVE_ITEM os_sources "${os_root}/apps/board/main.c")
list(APPEND os_sources "${os_build}/main.c")
list(APPEND os_patches "${os_root}/apps/os/main.patch")
list(APPEND os_generated "${os_build}/main.c")
# The radio profile bounds follow the admitted lifetime (apps/os/radio_profile.c); the returning lifetime takes the
# supervised ones.
list(REMOVE_ITEM os_sources "${os_root}/apps/board/radio_profile.c")
list(APPEND os_added apps/os/radio_profile.c apps/os/radio_profile_supervised.c)
if(SUNSTONE_A733_OS_DMA)
  list(APPEND os_added apps/os/dma.c platform/a733/dma_pool_session.c platform/a733/dma_startup.c
    platform/a733/dma_native.c drivers/dma/dma_memory.c drivers/dma/a733_dma.c drivers/dma/a733_dma_controller.c
    drivers/dma/a733_dma_platform.c drivers/dma/a733_dma_platform_native.c drivers/dma/dma_service.c
    drivers/dma/dma_service_i2s.c drivers/dma/dma_service_i2s_stream.c drivers/audio/a733_i2s.c
    drivers/audio/a733_i2s_stream.c drivers/audio/dma_service_i2s_irq.c)
endif()
# The I2S capture service is in every image, and a session grants it (docs/designs/one-os-image.md). Its sources are
# the I2S image's receive composition (cmake/a733-i2s-application.cmake).
list(APPEND os_added apps/os/audio.c platform/a733/dma_pool_session.c platform/a733/dma_startup.c
    platform/a733/dma_native.c drivers/dma/dma_memory.c drivers/dma/a733_dma.c drivers/dma/a733_dma_controller.c
    drivers/dma/a733_dma_platform.c drivers/dma/a733_dma_platform_native.c drivers/dma/dma_service.c
    drivers/dma/dma_service_i2s.c drivers/dma/dma_service_i2s_stream.c drivers/audio/a733_i2s.c
    drivers/audio/a733_i2s_stream.c drivers/audio/a733_i2s_platform.c drivers/audio/a733_i2s_platform_native.c
    drivers/audio/a733_audio_leases.c drivers/audio/dma_service_i2s_irq.c)
# The NPU service is in every image, and a session grants it (docs/designs/one-os-image.md).
list(APPEND os_added apps/os/npu.c apps/os/npu-declaration.c apps/os/npu-graph-index.c apps/os/npu-client.c apps/os/npu-irq.c
  platform/a733/npu_native.c runtime/counter_clock.c drivers/npu/a733_npu_runtime.c drivers/npu/a733_npu_runtime_interim.c drivers/npu/npu_pool.c drivers/npu/npu_declaration.c
  drivers/npu/npu_service.c drivers/npu/npu_queue.c drivers/npu/npu_runtime_queue.c drivers/npu/npu_idle.c drivers/npu/a733_npu_sequence.c drivers/npu/npu_runtime_sequence.c
  drivers/npu/a733_npu_controller.c drivers/npu/a733_npu_memory.c
  drivers/npu/a733_npu_mmu.c drivers/npu/nbg_model.c drivers/npu/nbg_assembly.c drivers/npu/nbg_checksum.c
  drivers/npu/nbg_relocation.c drivers/npu/a733_npu_startup.c drivers/npu/a733_npu_platform.c
  drivers/npu/a733_npu_platform_native.c apps/os/npu-observe.c)
file(GLOB os_npu_headers "${os_root}/include/*npu*.h" "${os_root}/include/nbg*.h")
list(APPEND os_external_inputs ${os_npu_headers}
  "${os_root}/platform/a733/npu_irq.c" "${os_root}/include/a733_npu_irq.h"
  "${os_root}/drivers/npu/nbg_command.h")
set(os_include_dirs)
set(os_headset_include_dirs)
# The headset service: the Bluetooth stack, its pinned Zephyr security sources and the mSBC codec with its pinned libsbc
# sources. They form the headset object library below, which an image links only when its application declares the
# audio-headset device (cmake/sunstone-image.cmake); without both source directories the library does not exist and
# such an image is refused at configure.
set(SUNSTONE_BT_SECURITY_DIR "" CACHE PATH "Pinned Zephyr BR/EDR security source directory")
set(SUNSTONE_BT_SBC_DIR "" CACHE PATH "Pinned BlueZ libsbc2.0 source directory")
if(SUNSTONE_A733_OS_CLASSIC_PROFILES)
  if(NOT (SUNSTONE_A733_OS_RADIO_SCAN AND SUNSTONE_BT_SECURITY_DIR AND SUNSTONE_BT_SBC_DIR))
    message(FATAL_ERROR "Classic profiles require the radio owner and the pinned Bluetooth security and SBC inputs")
  endif()
  list(APPEND os_added apps/os/bluetooth-classic.c apps/os/bluetooth-classic-audio.c
    apps/os/bluetooth-classic-hfp.c
    drivers/bluetooth/bt_hid_host.c drivers/bluetooth/bt_spp.c
    drivers/bluetooth/bt_classic_inquiry.c drivers/bluetooth/bt_avdtp.c drivers/bluetooth/bt_avrcp.c)
  list(APPEND os_external_inputs
    "${os_root}/apps/os/bluetooth-classic.h" "${os_root}/apps/os/bluetooth-classic-audio.h"
    "${os_root}/apps/os/bluetooth-classic-hfp.h"
    "${os_root}/include/sunstone_classic.h"
    "${os_root}/include/sunstone_bonds.h")
endif()
set(os_sbc_sources)
if(SUNSTONE_BT_SECURITY_DIR AND SUNSTONE_BT_SBC_DIR)
  set(os_bluetooth "${os_build}/bluetooth")
  execute_process(COMMAND "${Python3_EXECUTABLE}" "${os_root}/apps/bluetooth/security-source.py"
    --source "${SUNSTONE_BT_SECURITY_DIR}" --output "${os_bluetooth}" RESULT_VARIABLE os_security_status)
  if(NOT os_security_status EQUAL 0)
    message(FATAL_ERROR "Pinned Bluetooth security source verification failed")
  endif()
  file(READ "${os_root}/apps/bluetooth/security-source.json" os_security_record)
  string(JSON os_security_count LENGTH "${os_security_record}" sources)
  math(EXPR os_security_last "${os_security_count}-1")
  foreach(index RANGE 0 ${os_security_last})
    string(JSON name MEMBER "${os_security_record}" sources ${index})
    list(APPEND os_external_inputs "${SUNSTONE_BT_SECURITY_DIR}/${name}")
  endforeach()
  list(APPEND os_added apps/os/headset.c apps/bluetooth/bluetooth.c apps/bluetooth/headset.c apps/bluetooth/pcm.c
    drivers/uart/a733_uart.c drivers/uart/a733_uart_platform.c drivers/uart/a733_uart_platform_native.c
    drivers/bluetooth/bt_h4.c drivers/bluetooth/bt_hci.c drivers/bluetooth/bt_security.c drivers/bluetooth/bt_acl.c
    drivers/bluetooth/bt_l2cap.c drivers/bluetooth/bt_sdp.c drivers/bluetooth/bt_sdp_server.c
    drivers/bluetooth/bt_rfcomm.c drivers/bluetooth/bt_hfp_ag.c drivers/bluetooth/bt_sco.c)
  list(APPEND os_sources "${os_bluetooth}/zephyr-ssp.c" "${os_bluetooth}/zephyr-keys_br.c"
    "${os_bluetooth}/zephyr-security-level.c")
  list(APPEND os_external_inputs "${os_root}/apps/bluetooth/security-source.json"
    "${os_root}/apps/bluetooth/security-source.py"
    "${os_bluetooth}/zephyr-security-wire.h")
  file(GLOB os_bluetooth_headers "${os_root}/apps/bluetooth/*.h")
  list(APPEND os_external_inputs ${os_bluetooth_headers})
  list(APPEND os_headset_include_dirs "${os_bluetooth}")
  # The Bluetooth image's mSBC codec (cmake/a733-bluetooth.cmake) with its pinned libsbc sources, checked against
  # apps/bluetooth/msbc-source.json. The profile's mode chooses CVSD or mSBC at run time, so the codec is always linked
  # with the headset.
  file(READ "${os_root}/apps/bluetooth/msbc-source.json" os_sbc_manifest)
  string(JSON os_sbc_count LENGTH "${os_sbc_manifest}" sources)
  math(EXPR os_sbc_last "${os_sbc_count}-1")
  foreach(index RANGE 0 ${os_sbc_last})
    string(JSON name GET "${os_sbc_manifest}" sources ${index} path)
    string(JSON expected GET "${os_sbc_manifest}" sources ${index} sha256)
    file(SHA256 "${SUNSTONE_BT_SBC_DIR}/${name}" actual)
    if(NOT actual STREQUAL expected)
      message(FATAL_ERROR "Pinned libsbc input differs: ${name}")
    endif()
    list(APPEND os_external_inputs "${SUNSTONE_BT_SBC_DIR}/${name}")
  endforeach()
  list(APPEND os_external_inputs "${os_root}/apps/bluetooth/msbc-source.json")
  # The libsbc license (LGPL-2.1-or-later) and its pinned source record stay beside the build that links the codec.
  file(COPY "${SUNSTONE_BT_SBC_DIR}/COPYING.LIB" "${os_root}/apps/bluetooth/msbc-source.json"
    DESTINATION "${os_bluetooth}/msbc-license")
  list(APPEND os_added apps/bluetooth/msbc.c apps/bluetooth/playback.c)
  set(os_sbc_sources "${SUNSTONE_BT_SBC_DIR}/sbc/sbc.c" "${SUNSTONE_BT_SBC_DIR}/sbc/sbc_primitives.c")
  list(APPEND os_sources ${os_sbc_sources})
  list(APPEND os_headset_include_dirs "${SUNSTONE_BT_SBC_DIR}")
endif()
# A76 placement, CPU operating-point grants and the performance-mode service are in every image, and a session grants
# them (docs/designs/one-os-image-cpu.md). The admission record reads the CPU clock words once before the scheduler.
list(APPEND os_added apps/os/cpu.c drivers/clock/a733_cpu_clock.c apps/os/perf.c drivers/power/a733_perf_mode.c)
list(APPEND os_external_inputs "${os_root}/include/a733_cpu_clock.h" "${os_root}/include/a733_perf_mode.h"
  "${os_root}/include/a733_clock_reference.h")
if(SUNSTONE_A733_OS_GPU)
  set(os_recognition_core 6)
  if(SUNSTONE_GPU_TIMING)
    list(APPEND os_added apps/os/gpu-timing.c)
    if(SUNSTONE_GPU_NSI_PMU)
      list(APPEND os_added drivers/gpu/a733_gpu_nsi_pmu.c)
      list(APPEND os_external_inputs "${os_root}/include/a733_gpu_nsi_pmu.h")
    endif()
    list(APPEND os_external_inputs "${os_root}/include/gpu_queue_timing.h")
  endif()
  # The GPU runtime: the service, compute queue and the A733 platform,
  # backend and firmware memory, as the accelerator image composes them. The
  # service's compute, render and free-list objects come with it.
  list(APPEND os_added apps/os/gpu.c apps/os/gpu-share.c
    platform/a733/gpu_reserved.c platform/a733/gpu_queue.c platform/a733/gpu_compute_reserved.c
    drivers/gpu/pvr_fw_heap.c
    platform/a733/gpu_graphics_memory.c platform/a733/gpu_memory.c platform/a733/gpu_vm_memory.c
    platform/a733/gpu_backend.c drivers/gpu/a733_gpu_power.c drivers/gpu/a733_gpu_platform.c
    drivers/gpu/a733_gpu_platform_native.c drivers/gpu/pvr_compute_mode.c drivers/gpu/pvr_compute_service.c
    drivers/gpu/pvr_compute_package.c drivers/gpu/pvr_compute_job.c drivers/gpu/pvr_compute_programs.c
    drivers/gpu/pvr_compute_context.c drivers/gpu/gpu_queue.c
    drivers/gpu/pvr_compute_queue.c runtime/gpu_call.S drivers/gpu/pvr_cccb.c drivers/gpu/pvr_gpu_vm.c
    drivers/gpu/pvr_render_target.c drivers/gpu/pvr_render_programs.c drivers/gpu/pvr_render_draw.c
    drivers/gpu/pvr_render_texture.c drivers/gpu/pvr_render_context.c drivers/gpu/pvr_render_job.c
    drivers/gpu/pvr_render_service.c drivers/gpu/pvr_gpu_service.c drivers/gpu/pvr_gpu_flush.c drivers/gpu/pvr_firmware.c
    drivers/gpu/pvr_mips.c drivers/gpu/pvr_fw_state.c drivers/gpu/pvr_ccb.c drivers/gpu/pvr_gpu_start.c
    drivers/gpu/pvr_gpu_control.c drivers/gpu/pvr_gpu_stop.c drivers/gpu/pvr_free_list.c
    drivers/gpu/pvr_gpu_events.c)
  if(SUNSTONE_GPU_RENDER)
    list(APPEND os_added platform/a733/gpu_render.c drivers/gpu/pvr_replay.c
      drivers/gpu/pvr_job_stream.c drivers/gpu/pvr_job_submit.c drivers/gpu/pvr_job_sync.c)
  endif()
  if(SUNSTONE_GPU_VULKAN)
    list(APPEND os_added platform/a733/gpu_vulkan.c platform/a733/gpu_vulkan_space.c
      platform/a733/gpu_vulkan_target.c platform/a733/gpu_vulkan_engine.c platform/a733/gpu_space.c
      drivers/gpu/pvr_gpu_vm_space.c drivers/gpu/pvr_vk_sync.c)
  endif()
  # The GPU service's performance-mode hooks, which the OS performance service drives.
  list(APPEND os_added drivers/gpu/a733_gpu_performance.c drivers/gpu/pvr_gpu_clock.c)
  if(SUNSTONE_ACCEL_NSI_COUNTERS)
    list(APPEND os_added drivers/dram/a733_nsi_counters.c drivers/dram/a733_nsi_counters_guard.c
      platform/a733/nsi_counters_os.c)
    list(APPEND os_external_inputs "${os_root}/include/a733_nsi_counters.h")
  endif()
  file(WRITE "${os_build}/gpu-firmware.S"
    ".section .rodata.gpu_firmware,\"a\"\n.balign 16\n.global gpu_firmware\ngpu_firmware:\n.incbin \"${SUNSTONE_GPU_FIRMWARE}\"\n.global gpu_firmware_end\ngpu_firmware_end:\n")
  list(APPEND os_sources "${os_build}/gpu-firmware.S")
  file(GLOB os_gpu_headers "${os_root}/include/pvr_*.h" "${os_root}/include/a733_gpu_*.h")
  list(APPEND os_external_inputs "${SUNSTONE_GPU_FIRMWARE}" ${os_gpu_headers} "${os_root}/drivers/gpu/pvr_compute_probe.inc"
    "${os_root}/drivers/gpu/pvr_compute_usc.inc")
  list(APPEND os_include_dirs "${os_build}")
endif()
set(os_boot_final "${os_build}/boot.c")
# The returning lifetime (apps/os/cpu-return.c, docs/designs/failure-return.md) in every image: the qualification
# runtime and terminal of apps/cpu-runtime-qualification, adapted to the OS (apps/os/return-*.patch), the per-core
# interrupt save, and the panic and unexpected-interrupt hooks. Each hook runs only under that lifetime.
set(os_qualification "${os_root}/apps/cpu-runtime-qualification")
configure_file("${os_qualification}/runtime.h" "${os_build}/cpu-return-runtime.h" COPYONLY)
foreach(pair "return-runtime.c|return-runtime|${os_qualification}/runtime.c"
             "return-terminal.S|return-terminal|${os_qualification}/terminal.S"
             "continue.c|continue|${os_root}/platform/a733-smp-cached/continue.c"
             "platform.c|platform|${storage_build}/platform.c")
  string(REPLACE "|" ";" parts "${pair}")
  list(GET parts 0 unit)
  list(GET parts 1 patch_name)
  list(GET parts 2 original)
  set(patch_file "${os_root}/apps/os/${patch_name}.patch")
  set(patched "${os_build}/${unit}")
  apply_build_patch("${patched}" "${original}" "${patch_file}")
  list(REMOVE_ITEM os_sources "${original}")
  list(APPEND os_sources "${patched}")
  list(APPEND os_generated "${patched}")
  list(APPEND os_patches "${patch_file}")
  list(APPEND os_external_inputs "${original}")
endforeach()
if(NOT SUNSTONE_A733_OS_USB_JPEG)
  # The video unit core is shared by the decoder and encoder services: its own library, linked once whichever of them an
  # image carries (cmake/sunstone-image.cmake). The USB JPEG option links it into the core instead.
  list(APPEND os_added drivers/video/a733_video_unit.c)
endif()
list(APPEND os_added apps/os/quiesce.c apps/os/cpu-return.c apps/os/cpu-return-el0.S apps/os/cpu-return-spi.c apps/os/cpu-return-entry.c)
list(APPEND os_include_dirs "${os_build}")
list(APPEND os_external_inputs "${os_qualification}/runtime.h" "${os_build}/cpu-return-runtime.h")
# The video decoder service (apps/os/video_decode.c) runs the decoder platform binding. Both are an object library
# that an image links only when its application declares the video-decode device (cmake/sunstone-image.cmake); the
# USB JPEG option links the binding into the core instead.
if(SUNSTONE_A733_OS_USB_JPEG)
  list(APPEND os_added apps/os/usb-jpeg-native.c apps/jpeg/input.c
    drivers/video/a733_video_jpeg.c drivers/video/a733_video_jpeg_run.c
    drivers/video/a733_video_platform.c drivers/video/a733_video_unit.c drivers/iommu/a733_iommu.c)
endif()
if(SUNSTONE_A733_CPU_TOPOLOGY)
  list(APPEND os_added kernel/scheduler/topology.c platform/a733/cpu_topology.c
    platform/a733/cpu_observation.c drivers/board/orangepi_zero3w.c
    drivers/clock/a733_cpu_clock.c)
  # Topology references the clock owner's read-only OPP tables even when the
  # clock service is disabled. Section GC drops its unused transition code.
endif()
if(SUNSTONE_A733_HW_FACTS)
  if(NOT SUNSTONE_A733_CPU_TOPOLOGY)
    message(FATAL_ERROR "The hardware facts probe runs at the CPU observation point; it needs SUNSTONE_A733_CPU_TOPOLOGY=ON")
  endif()
  list(APPEND os_added platform/a733/hw_facts.c platform/a733/hw_facts_a733.c)
endif()
list(REMOVE_DUPLICATES os_added)
list(TRANSFORM os_added PREPEND "${os_root}/")
option(SUNSTONE_PMU_ACCOUNT "Enable per-core PMU counters with EL0 read access for region accounting (needs SUNSTONE_IRQ_COUNT)" OFF)
option(SUNSTONE_PMU_RESULT "Prefix returning application results with main-core PMU activity counts" OFF)
option(SUNSTONE_BG_LOAD "Add the unpinned background load of the scheduler comparison (measurement)" OFF)
if(SUNSTONE_BG_LOAD)
  list(APPEND os_sources "${os_root}/runtime/bg_load.c")
endif()
option(SUNSTONE_LOCK_PREWAIT "Wait for the kernel task lock with the interrupt mask open before masking and queueing" OFF)
set(SUNSTONE_PREWAIT_DEPTH 1 CACHE STRING "Cores allowed to hold or wait for the task lock before an unmasked waiter masks")
set(SUNSTONE_PREWAIT_US 100 CACHE STRING "Longest unmasked wait for the task lock, in microseconds")
if(SUNSTONE_LOCK_PREWAIT)
  list(APPEND os_sources "${os_root}/runtime/lock_prewait.c")
endif()
option(SUNSTONE_CONTROL_IRQ "Hard real-time control interrupts above the kernel API mask (measurement)" OFF)
if(SUNSTONE_CONTROL_IRQ)
  list(APPEND os_sources "${os_root}/runtime/control_irq.c")
endif()
option(SUNSTONE_CONTROL_TASK_EL1 "Run the woken task of the control-interrupt measurement at EL1 (measurement)" OFF)
set(SUNSTONE_TLBI_ISSUER "" CACHE STRING "A task that issues broadcast TLB invalidations from one core (measurement): 0 wake only, 1 TLBI VAE1IS, 2 TLBI ASIDE1IS, 3 TLBI VMALLE1IS")
set(SUNSTONE_TLBI_PERIOD_TICKS "1" CACHE STRING "Kernel ticks between the invalidations of SUNSTONE_TLBI_ISSUER")
set(SUNSTONE_TLBI_CORE "5" CACHE STRING "The core that issues them")
if(NOT SUNSTONE_TLBI_ISSUER STREQUAL "")
  if(NOT SUNSTONE_TLBI_ISSUER MATCHES "^[0-3]$")
    message(FATAL_ERROR "SUNSTONE_TLBI_ISSUER is 0 to 3")
  endif()
  list(APPEND os_sources "${os_root}/apps/os/tlbi-issuer.c")
endif()
set(SUNSTONE_PULL_MOVES_PER_PASS 0 CACHE STRING "Idle-pull transfers one service pass may start (0 unlimited)")
option(SUNSTONE_OWNER_COUNTERS "Count owner-work drains and time the phases of the wake path (measurement)" OFF)
option(SUNSTONE_IRQ_COUNT "Count interrupts per core and interrupt ID (measurement)" OFF)
if(SUNSTONE_PMU_RESULT AND (NOT SUNSTONE_IRQ_COUNT OR NOT SUNSTONE_PMU_ACCOUNT))
  message(FATAL_ERROR "SUNSTONE_PMU_RESULT requires SUNSTONE_IRQ_COUNT=ON and SUNSTONE_PMU_ACCOUNT=ON")
endif()
if(SUNSTONE_IRQ_COUNT)
  list(APPEND os_sources "${os_root}/runtime/irq_count.c")
endif()
if(SUNSTONE_LATENCY)
  list(APPEND os_sources "${os_root}/runtime/latency.c" "${os_root}/runtime/latency_irq.c")
  list(APPEND os_external_inputs "${os_root}/include/sunstone_latency.h"
    "${os_root}/cmake/latency-instrumentation.cmake")
  if(SUNSTONE_SCHED_PMU)
    list(APPEND os_external_inputs "${os_root}/kernel/scheduler/latency_pmu.h")
  endif()
  if(SUNSTONE_LATENCY_CAUSE)
    list(APPEND os_external_inputs "${os_root}/kernel/scheduler/latency_cause.h")
    if(SUNSTONE_LATENCY_SERVICE_CYCLES)
      list(APPEND os_external_inputs "${os_root}/kernel/scheduler/service_cycles.h")
    endif()
  endif()
endif()
list(APPEND os_sources "${os_boot_final}" ${os_added} ${os_network_task})
list(REMOVE_DUPLICATES os_sources)
# Device implementations are separate object libraries. Each selected owner
# receives the same OS configuration; the core itself holds shared services.
set(os_service_targets)
foreach(service audio headset gpu npu radio video-core video-decode video-encode)
  set(service_sources)
  foreach(source IN LISTS os_sources)
    set(selected FALSE)
    if(service STREQUAL "audio" AND source MATCHES "/(apps/os/audio\\.c|drivers/audio/|drivers/dma/|platform/a733/dma[^/]*)")
      set(selected TRUE)
    elseif(service STREQUAL "headset" AND source MATCHES "/(apps/os/headset\\.c|apps/bluetooth/|drivers/bluetooth/|drivers/uart/a733_uart_platform|bluetooth/|sbc/)")
      # The radio station's Bluetooth controller service keeps its transport and LE protocols in the core.
      # Classic radio profiles also use these workers directly. The headset links the shared core in that build.
      if(SUNSTONE_A733_OS_CLASSIC_PROFILES AND source MATCHES "/(drivers/bluetooth/bt_(acl|security|l2cap|sdp|rfcomm|hid_host|spp|classic_inquiry|sdp_server|avdtp|avrcp|hfp_ag|sco)|bluetooth/zephyr-(ssp|keys_br|security-level))\\.c$")
        continue()
      endif()
      if(NOT (SUNSTONE_A733_OS_RADIO_SCAN AND source MATCHES "/drivers/bluetooth/(bt_(h4|hci|le|le_security|unique|gatts?|smp|smp_crypto)|sunstone_(ble_bonds|hogp))\\.c$"))
        set(selected TRUE)
      endif()
    elseif(service STREQUAL "gpu" AND source MATCHES "/(apps/os/gpu\\.c|drivers/gpu/pvr_|drivers/gpu/a733_gpu_(power|platform|performance)|platform/a733/gpu_(reserved|mimus|compute_reserved|graphics_memory|memory|vm_memory|backend)|gpu-firmware\\.S)")
      set(selected TRUE)
    elseif(service STREQUAL "npu" AND source MATCHES "/(apps/os/npu[^/]*|drivers/npu/|platform/a733/npu_native\\.c|npu-models\\.c|npu_admitted_models\\.c)")
      set(selected TRUE)
    elseif(service STREQUAL "radio" AND source MATCHES "/apps/os/radio[^/]*\\.c$")
      set(selected TRUE)
    elseif(service STREQUAL "video-decode" AND source MATCHES "/apps/os/video_decode\\.c$")
      set(selected TRUE)
    elseif(service STREQUAL "video-encode" AND source MATCHES "/apps/os/video_encode\\.c$")
      set(selected TRUE)
    elseif(service STREQUAL "video-core" AND source MATCHES "/drivers/video/a733_video_unit\\.c$")
      set(selected TRUE)
    endif()
    if(selected)
      list(APPEND service_sources "${source}")
    endif()
  endforeach()
  if(service_sources)
    list(REMOVE_ITEM os_sources ${service_sources})
    add_library(sunstone-a733-os-${service} OBJECT EXCLUDE_FROM_ALL ${service_sources})
    target_link_libraries(sunstone-a733-os-${service} PRIVATE sunstone-os-settings)
    list(APPEND os_external_inputs ${service_sources})
    if(service STREQUAL "video-core")
      # Linked with the decoder or the encoder service, whichever the image has.
    elseif(service STREQUAL "video-decode")
      # Linked into an image whose application lists it in LIBRARIES, with the decoder binding unless the core already has
      # it. The image's tables take its start entry from the definition.
      if(NOT SUNSTONE_A733_OS_USB_JPEG)
        set(video_decode_binding drivers/video/a733_video_platform.c
          drivers/video/a733_video_jpeg.c drivers/video/a733_video_jpeg_run.c)
        list(TRANSFORM video_decode_binding PREPEND "${os_root}/")
        target_sources(sunstone-a733-os-video-decode PRIVATE ${video_decode_binding})
        list(APPEND os_external_inputs ${video_decode_binding})
      endif()
      target_compile_definitions(sunstone-a733-os-video-decode PRIVATE SUNSTONE_A733_OS_VIDEO_DECODE=1
        INTERFACE SUNSTONE_A733_OS_VIDEO_DECODE=1)
    elseif(service STREQUAL "video-encode")
      # Linked into an image whose application lists it in LIBRARIES, with the encoder binding and its JPEG executor.
      set(video_encode_binding drivers/video/a733_video_encode_platform.c drivers/video/a733_video_jpeg_encode.c
        drivers/video/a733_video_jpeg_encode_tables.c drivers/video/a733_video_h264_encode.c)
      list(TRANSFORM video_encode_binding PREPEND "${os_root}/")
      target_sources(sunstone-a733-os-video-encode PRIVATE ${video_encode_binding})
      list(APPEND os_external_inputs ${video_encode_binding})
      target_compile_definitions(sunstone-a733-os-video-encode PRIVATE SUNSTONE_A733_OS_VIDEO_ENCODE=1
        INTERFACE SUNSTONE_A733_OS_VIDEO_ENCODE=1)
    elseif(service STREQUAL "headset")
      # Linked into an image whose application lists it in LIBRARIES, not into every image. The image's tables take its
      # start entry from the definition.
      target_compile_definitions(sunstone-a733-os-headset INTERFACE SUNSTONE_A733_OS_HEADSET=1
        PRIVATE SUNSTONE_A733_OS_HEADSET=1
        SUNSTONE_BLUETOOTH_HEADSET=1 SUNSTONE_BLUETOOTH_CAPTURE_PROFILE=1 SUNSTONE_BLUETOOTH_MSBC=1)
      target_include_directories(sunstone-a733-os-headset BEFORE PRIVATE ${os_headset_include_dirs})
      set_source_files_properties(${os_sbc_sources} TARGET_DIRECTORY sunstone-a733-os-headset
        PROPERTIES COMPILE_DEFINITIONS SBC_HIGH_PRECISION=1)
    else()
      list(APPEND os_service_targets sunstone-a733-os-${service})
    endif()
  endif()
endforeach()
add_library(sunstone-a733-os-core OBJECT EXCLUDE_FROM_ALL ${os_sources})
if(SUNSTONE_ACCEL_NSI_COUNTERS)
  target_compile_definitions(sunstone-a733-os-gpu PRIVATE SUNSTONE_ACCEL_NSI_COUNTERS=1)
endif()
# The loader's SD0 binding (apps/os/large_sd.c) holds three 128 KiB transfer buffers, so an image links it only when
# it reads or writes the card in large pieces: SUNSTONE_A733_OS_SD_WRITE, or an application that lists sunstone-a733-os-sd in its
# LIBRARIES (add_sunstone_image decides). Without it the loader's weak stubs report no device and authorize no pins.
add_library(sunstone-a733-os-sd OBJECT EXCLUDE_FROM_ALL "${os_root}/apps/os/large_sd.c")
target_link_libraries(sunstone-a733-os-sd PRIVATE sunstone-os-settings)
list(APPEND os_external_inputs "${os_root}/apps/os/large_sd.c")
# The storage service (apps/os/storage.c, include/sunstone_storage.h): the card's FAT32 data partition, mounted when the OS
# starts under the session's write bounds, and the one FAT32 writer for SSH, the settings and the application. An image
# links it when its application lists sunstone-a733-os-storage in LIBRARIES, in a write-capable build; the definition
# puts its start entry in the image's tables (apps/os/os-services.h).
if(SUNSTONE_A733_OS_SD_WRITE)
  set(os_storage_sources apps/os/storage.c network/ssh/ssh_files.c drivers/storage/fat32_rw.c drivers/storage/sunstone_fs.c)
  list(TRANSFORM os_storage_sources PREPEND "${os_root}/")
  add_library(sunstone-a733-os-storage OBJECT EXCLUDE_FROM_ALL ${os_storage_sources})
  target_link_libraries(sunstone-a733-os-storage PRIVATE sunstone-os-settings)
  target_include_directories(sunstone-a733-os-storage PRIVATE "${os_root}/network" "${os_root}/network/ssh")
  target_compile_definitions(sunstone-a733-os-storage PRIVATE SUNSTONE_A733_OS_STORAGE=1 INTERFACE SUNSTONE_A733_OS_STORAGE=1)
  list(APPEND os_external_inputs ${os_storage_sources})
endif()
# The SSH service (apps/os/ssh.c): the SSH transport over the shell every image links (network/ssh), Monocypher's primitives, pinned in sources.lock.json
# (python3 tools/fetch-sources.py monocypher), and libcrux's ML-KEM-768 (third_party/libcrux-mlkem768). An image links it when its application lists sunstone-a733-os-ssh in
# LIBRARIES; the definition puts its start entry in the image's tables (apps/os/os-services.h).
set(os_monocypher "${SUNSTONE_SOURCE_CACHE}/monocypher-4.0.2/src")
if(EXISTS "${os_monocypher}/monocypher.c")
  set(os_ssh_sources apps/os/ssh.c apps/os/board-name.c network/ssh/ssh_transport.c network/ssh/ssh_auth.c network/ssh/ssh_channel.c
    network/ssh/ssh_crypto.c network/ssh/ssh_sftp.c network/ssh/ssh_drbg.c network/ssh/ssh_mlkem.c
    network/ssh/ssh_editor.c network/ssh/ssh_file_commands.c apps/os/ssh-control.c)
  if(SUNSTONE_A733_OS_SD_WRITE)
    # The card's files for SFTP and the file commands (struct ss_ssh files) come from the storage service, which the image
    # then links too; the host identity and login keys on the card are read on its worker.
    list(APPEND os_ssh_sources network/ssh/ssh_identity.c)
  endif()
  if(SUNSTONE_A733_OS_SD_WRITE AND SUNSTONE_APPLICATION STREQUAL "ssh-shell")
    list(APPEND os_ssh_sources apps/os/ssh-settings.c apps/os/ssh-wifi-settings.c apps/os/ssh-bluetooth-settings.c)
  endif()
  list(TRANSFORM os_ssh_sources PREPEND "${os_root}/")
  list(APPEND os_ssh_sources "${os_monocypher}/monocypher.c" "${os_monocypher}/optional/monocypher-ed25519.c")
  add_library(sunstone-a733-os-ssh OBJECT EXCLUDE_FROM_ALL ${os_ssh_sources})
  target_link_libraries(sunstone-a733-os-ssh PRIVATE sunstone-os-settings)
  target_include_directories(sunstone-a733-os-ssh PRIVATE "${os_root}/network" "${os_root}/network/ssh"
    "${os_root}/third_party/libcrux-mlkem768" "${os_monocypher}" "${os_monocypher}/optional")
  target_compile_definitions(sunstone-a733-os-ssh PRIVATE SUNSTONE_A733_OS_SSH=1 INTERFACE SUNSTONE_A733_OS_SSH=1)
  if(SUNSTONE_MICROPYTHON AND EXISTS "${SUNSTONE_SOURCE_CACHE}/micropython-1.29.0/py/mpconfig.h")
    include("${CMAKE_CURRENT_LIST_DIR}/micropython.cmake")
    sunstone_enable_micropython(sunstone-a733-os-ssh)
    target_sources(sunstone-a733-os-ssh PRIVATE "${os_root}/apps/os/python-service.c")
    target_compile_definitions(sunstone-a733-os-ssh PUBLIC SUNSTONE_MICROPYTHON=1)
  elseif(SUNSTONE_MICROPYTHON AND SUNSTONE_APPLICATION STREQUAL "ssh-shell")
    message(FATAL_ERROR "Fetch the SSH interpreter with tools/fetch-sources.py micropython")
  endif()
  if(SUNSTONE_A733_OS_SD_WRITE)
    target_compile_definitions(sunstone-a733-os-ssh PRIVATE SSH_FILES=1)
  else()
    target_compile_definitions(sunstone-a733-os-ssh PRIVATE SSH_NO_FILE_PROVIDER=1)
  endif()
  if(SUNSTONE_SSH_PROFILE)
    target_compile_definitions(sunstone-a733-os-ssh PRIVATE SUNSTONE_SSH_PROFILE=1)
  endif()
  list(APPEND os_external_inputs ${os_ssh_sources})
endif()
add_library(sunstone-os-settings INTERFACE)
foreach(property COMPILE_OPTIONS INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_FEATURES LINK_OPTIONS LINK_LIBRARIES)
  get_target_property(value sunstone-a733-board ${property})
  if(property STREQUAL "COMPILE_DEFINITIONS")
    list(REMOVE_ITEM value SUNSTONE_BOARD_RADIO_HEAP=1)
  endif()
  if(NOT value STREQUAL "value-NOTFOUND")
    set_property(TARGET sunstone-a733-os-core PROPERTY ${property} "${value}")
  endif()
endforeach()
get_target_property(os_links sunstone-a733-os-core LINK_OPTIONS)
list(FILTER os_links EXCLUDE REGEX "^-Wl,-T,|__uncached_pool_size|__device_pool_size")
list(APPEND os_links "-Wl,-T,${os_build}/link-os.ld" -Wl,--discard-locals)
set_property(TARGET sunstone-a733-os-core PROPERTY LINK_OPTIONS "${os_links}")
get_target_property(os_includes sunstone-a733-os-core INCLUDE_DIRECTORIES)
list(REMOVE_ITEM os_includes "${os_root}/runtime/include" "${SUNSTONE_NETWORK_C_HEADERS}")
set_property(TARGET sunstone-a733-os-core PROPERTY INCLUDE_DIRECTORIES "${os_includes}")
sunstone_smp_compile(sunstone-a733-os-core)
get_target_property(os_definitions sunstone-a733-os-core COMPILE_DEFINITIONS)
list(FILTER os_definitions EXCLUDE REGEX "^A733_SMP_(CONTRACT|RESULT)_MAGIC=")
set_property(TARGET sunstone-a733-os-core PROPERTY COMPILE_DEFINITIONS "${os_definitions}")
# Control images own PPI30 separately. Tick measurements, remote releases and
# the TLBI fixture still need a periodic interrupt on CPU0.
if(NOT (SUNSTONE_CPU0_PERIODIC_TICK OR SUNSTONE_CONTROL_IRQ OR SUNSTONE_LATENCY_CONTROL OR
        SUNSTONE_A733_PERF_SESSION OR SUNSTONE_LATENCY_CAUSE OR
        SUNSTONE_APPLICATION STREQUAL "latency-cost" OR
        (SUNSTONE_APPLICATION MATCHES "^latency(-dma)?$" AND
         (SUNSTONE_LATENCY_TLBI OR NOT SUNSTONE_LATENCY_RELEASE_MASK MATCHES "^0x0+$"))))
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_CPU0_ONESHOT=1)
endif()
if(SUNSTONE_A733_OS_USB_JPEG)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_OS_USB_JPEG=1)
endif()
if(SUNSTONE_G2D_CONVERT_VARIANTS)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_G2D_CONVERT_VARIANTS=1)
endif()
if(SUNSTONE_A733_OS_USB_CLASSES)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_OS_USB_CLASSES=1 SUNSTONE_USB_HOST_GENERIC=1 SUNSTONE_USB_APP_ALIAS=1 SUNSTONE_USB_LEDGER_MEMORY=1)
  target_compile_definitions(a733-board-usb2-host PRIVATE SUNSTONE_USB_LEDGER_MEMORY=1)
  if(NOT SUNSTONE_A733_OS_USB_JPEG)
    # The retained JPEG adapter still needs owner passes for setup and copied
    # readout. Enable its precise wait only after IRQ81 and readiness are wired.
    target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_BOARD_HOST_DEADLINE=1)
  endif()
endif()
target_compile_options(sunstone-a733-os-core PRIVATE "$<$<COMPILE_LANGUAGE:C>:-fstack-size-section>")
target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_BOARD_APPLICATION=1 SUNSTONE_BOARD_USB2_DUAL=1 SUNSTONE_A733_OS=1 SUNSTONE_NATIVE_PASSIVE_IDLE_STACK=1 SUNSTONE_A733_RADIO_IRQ=1 SUNSTONE_TASK_DEADLINES=1 SUNSTONE_A733_IRQ_TABLE=1 SUNSTONE_A733_FAULT_PAGE=1
  SUNSTONE_STACK_CALLBACK_METADATA=1
  SUNSTONE_A733_OS_HEADSET_IRQ=1
  SUNSTONE_CRUMBS=1
  "$<$<BOOL:${SUNSTONE_A733_OS_STACK_WATERMARK}>:SUNSTONE_A733_OS_STACK_WATERMARK=1>"
  # The image's tables hold the deadline slots, sized by the services the image links (include/sunstone_deadline.h).
  SUNSTONE_DEADLINE_IMAGE_SLOTS=1
  SUNSTONE_IMAGE_TASK_COUNTS=1
  "$<$<BOOL:${os_usb_failure_test}>:SUNSTONE_A733_USB_FAILURE_TEST=1>"
  "$<$<BOOL:${os_usb_return}>:SUNSTONE_A733_USB_RETURN=1>"
  "$<$<BOOL:${os_return_only}>:SUNSTONE_A733_OS_RETURN_ONLY=1>"
  "$<$<BOOL:${os_no_supervised}>:SUNSTONE_A733_OS_NO_SUPERVISED=1>"
  "$<$<BOOL:${SUNSTONE_GPU_FAST_TIMING}>:SUNSTONE_GPU_FAST_TIMING=1>"
  "$<$<BOOL:${SUNSTONE_NPU_WAKE_TIMING}>:SUNSTONE_NPU_WAKE_TIMING=1>"
  "$<$<BOOL:${SUNSTONE_ACCEL_PLL_WATCH}>:SUNSTONE_ACCEL_PLL_WATCH=1>"
  "$<$<BOOL:${SUNSTONE_ACCEL_NSI_COUNTERS}>:SUNSTONE_ACCEL_NSI_COUNTERS=1>"
  "$<$<BOOL:${SUNSTONE_A733_OS_RADIO_SCAN}>:SUNSTONE_A733_OS_RADIO_SCAN=1>"
  "$<$<BOOL:${SUNSTONE_A733_OS_CLASSIC_PROFILES}>:SUNSTONE_A733_OS_CLASSIC_PROFILES=1>"
  "$<$<BOOL:${SUNSTONE_RADIO_TEST_REASSOCIATE}>:SUNSTONE_RADIO_TEST_REASSOCIATE=1>"
  ${os_lan_peer})
# The EL0 ring is linked too; the application's declaration selects it (apps/os/npu-session.h, os_npu_session_queued).
target_sources(sunstone-a733-os-core PRIVATE "${os_root}/runtime/npu_app_queue.c" "${os_root}/apps/os/npu-queue.c")
# The memory routines of the relaxed units (cmake/codegen-align.cmake); runtime/memory.c and memmove.c stay for the rest.
target_sources(sunstone-a733-os-core PRIVATE "${os_root}/runtime/memory_unaligned.c")
if(SUNSTONE_A733_OS_GPU)
  target_compile_definitions(sunstone-a733-os-gpu PRIVATE
    SUNSTONE_GPU_FW_CONFIG_FLAGS=${SUNSTONE_GPU_FW_CONFIG_FLAGS}
    SUNSTONE_GPU_APM_LATENCY_MS=${SUNSTONE_GPU_APM_LATENCY_MS})
  target_compile_definitions(sunstone-a733-os-core PRIVATE INCLUDE_eTaskGetState=1)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_OS_GPU_LINEAR=1)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_OS_GPU=1 ${os_gpu_bisect_definitions}
    SUNSTONE_GPU_FW_CONFIG_FLAGS=${SUNSTONE_GPU_FW_CONFIG_FLAGS}
    SUNSTONE_GPU_APM_LATENCY_MS=${SUNSTONE_GPU_APM_LATENCY_MS})
  if(SUNSTONE_A733_OS_GPU_RECOVERY_TEST)
    target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_OS_GPU_RECOVERY_TEST=1)
  endif()
  if(SUNSTONE_GPU_RENDER)
    target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_GPU_RENDER=1)
  endif()
  if(SUNSTONE_GPU_VULKAN)
    target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_GPU_VULKAN=1)
  endif()
  set_source_files_properties("${os_root}/drivers/gpu/a733_gpu_platform_native.c" TARGET_DIRECTORY sunstone-a733-os-core
    PROPERTIES COMPILE_OPTIONS "-iquote${os_root}/platform/a733")
endif()
target_include_directories(sunstone-a733-os-core BEFORE PRIVATE "${os_root}/apps/os" "${os_build}")
target_include_directories(sunstone-a733-os-core PRIVATE "${os_root}/network")
target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_SYSINFO=1 SUNSTONE_SYSINFO_LOG=1
  SUNSTONE_SYSINFO_ACCOUNT=1 SUNSTONE_SYSINFO_NET=1
  "$<$<BOOL:${SUNSTONE_SYSINFO_NO_RT_TASK_TIME}>:SUNSTONE_SYSINFO_NO_RT_TASK_TIME=1>")
target_compile_definitions(a733-board-usb2-host PRIVATE SUNSTONE_SYSINFO=1 SUNSTONE_STACK_CALLBACK_METADATA=1)
target_compile_options(a733-board-usb2-host PRIVATE -fstack-size-section)
if(SUNSTONE_A733_OS_RADIO_SCAN)
  target_include_directories(sunstone-a733-os-core PRIVATE "${os_tinycrypt}/lib/include")
endif()
if(SUNSTONE_A733_BLUETOOTH_MEASURE)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_BLUETOOTH_MEASURE=1)
endif()
set(SUNSTONE_A733_BLUETOOTH_UART_BAUD "3125000" CACHE STRING "OS Bluetooth UART baud rate (default 3125000; empty also selects 3125000)")
set(bt_uart_baud "${SUNSTONE_A733_BLUETOOTH_UART_BAUD}")
if(bt_uart_baud STREQUAL "")
  set(bt_uart_baud "3125000")
endif()
if(NOT bt_uart_baud MATCHES "^[1-9][0-9]+$"
   OR bt_uart_baud LESS 1500000 OR bt_uart_baud GREATER 3250000)
  message(FATAL_ERROR "Bluetooth UART rate selection needs a rate from 1500000 to 3250000 baud")
endif()
# A733 APB_UART can divide either nominal PLL_PERI0 leaf by an integer from one through 32.
math(EXPR bt_uart_clock "16 * ${bt_uart_baud}")
math(EXPR bt_uart_480_rem "480000000 % ${bt_uart_clock}")
math(EXPR bt_uart_600_rem "600000000 % ${bt_uart_clock}")
if(NOT bt_uart_480_rem EQUAL 0 AND NOT bt_uart_600_rem EQUAL 0)
  message(FATAL_ERROR "The Bluetooth baud rate needs an exact divisor of a nominal APB_UART parent")
endif()
target_compile_definitions(sunstone-a733-os-core PRIVATE
  SUNSTONE_A733_BLUETOOTH_UART_BAUD=${bt_uart_baud})
if(SUNSTONE_A733_OS_CLASSIC_PROFILES)
  target_include_directories(sunstone-a733-os-core PRIVATE "${os_bluetooth}")
endif()
if(SUNSTONE_A733_CPU_TOPOLOGY)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_CPU_TOPOLOGY=1)
endif()
if(SUNSTONE_A733_HW_FACTS)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_HW_FACTS=1)
endif()
if(os_include_dirs)
  target_include_directories(sunstone-a733-os-core PRIVATE ${os_include_dirs})
endif()
target_include_directories(sunstone-a733-os-core PRIVATE "${os_root}/network/lwip" "${lwip_port_headers}" "${os_lwip}/include"
  "${os_root}/network/ssh")
# lwIP's own warnings are not this repository's (checks/net-task.py builds it the same way).
set_source_files_properties(${os_network_task} TARGET_DIRECTORY sunstone-a733-os-core
  PROPERTIES COMPILE_OPTIONS "-Wno-error")
target_compile_definitions(sunstone-a733-os-core PRIVATE PVR_GPU_PERFORMANCE=1)
if(SUNSTONE_A733_OS_SD_SDR104_200)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_OS_SD_SDR104_200=1)
endif()
if(SUNSTONE_A733_OS_RESIDENT_STOP_ON_FINISH)
  if(NOT SUNSTONE_APPLICATION)
    message(FATAL_ERROR "Resident completion diagnostic requires an application")
  endif()
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_OS_RESIDENT_STOP_ON_FINISH=1)
endif()
get_target_property(os_link sunstone-a733-os-core LINK_OPTIONS)
list(FILTER os_link EXCLUDE REGEX "Map,")
set_property(TARGET sunstone-a733-os-core PROPERTY LINK_OPTIONS "${os_link}")
target_link_options(sunstone-a733-os-core PRIVATE "-Wl,-Map,${os_build}/image.map")
# The loader's SD0 binding is read-only: the core has no write path (checks/sd-read-only.py scans the image).
if(SUNSTONE_A733_OS_SD_WRITE)
  # The write-capable build: the SD core keeps its write path, and the loader's binding and the owner task know it.
  set_source_files_properties("${os_root}/apps/os/large_sd.c" "${os_root}/apps/os/sd_owner.c" PROPERTIES COMPILE_DEFINITIONS OS_SD_WRITE=1)
  # The bounded writer's rule in the native register filter exists only where the bounds object is linked.
  set_source_files_properties("${os_root}/drivers/storage/a733_mmc_platform_native.c" PROPERTIES COMPILE_DEFINITIONS A733_MMC_BOUNDED_WRITER=1)
else()
  set_source_files_properties("${os_root}/drivers/storage/sunxi_mmc.c" "${os_root}/drivers/storage/a733_mmc_platform.c"
    "${os_root}/drivers/storage/a733_mmc_platform_native.c" PROPERTIES COMPILE_DEFINITIONS SUNXI_MMC_READ_ONLY=1)
endif()
if(SUNSTONE_CONTROL_IRQ)
  if(SUNSTONE_LATENCY OR SUNSTONE_IRQ_COUNT)
    message(FATAL_ERROR "The control interrupts, the latency recorder and the interrupt counter each wrap vApplicationIRQHandler")
  endif()
  target_link_options(sunstone-a733-os-core PRIVATE -Wl,--wrap=vApplicationIRQHandler)
  set_source_files_properties("${os_root}/runtime/control_irq.c" PROPERTIES COMPILE_OPTIONS -mgeneral-regs-only)
endif()
if(SUNSTONE_LOCK_PREWAIT)
  target_link_options(sunstone-a733-os-core PRIVATE -Wl,--wrap=uxPortSetInterruptMask -Wl,--wrap=vTaskEnterCritical -Wl,--wrap=vTaskSuspendAll)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_PREWAIT_DEPTH=${SUNSTONE_PREWAIT_DEPTH}u SUNSTONE_PREWAIT_US=${SUNSTONE_PREWAIT_US}u)
  set_source_files_properties("${os_root}/runtime/lock_prewait.c" PROPERTIES COMPILE_OPTIONS -mgeneral-regs-only)
endif()
# NPU memory measurements. SUNSTONE_NPU_TENSOR_PAGE_SHIFTS lists the NPU MMU page of each slot's read and write buffers, slot
# 0 first, as 12, 16 or 20 separated by commas (drivers/npu/a733_npu_runtime.c); SUNSTONE_NPU_TRAFFIC_COUNTERS reads the NPU's
# traffic and cycle counters around every job (drivers/npu/npu_runtime_queue.c).
set(SUNSTONE_NPU_TENSOR_PAGE_SHIFTS "" CACHE STRING "NPU MMU page shift of each slot's tensors, such as 12,20")
option(SUNSTONE_NPU_TRAFFIC_COUNTERS "Read the NPU traffic and cycle counters around every job" OFF)
if(SUNSTONE_NPU_TENSOR_PAGE_SHIFTS)
  if(NOT SUNSTONE_NPU_TENSOR_PAGE_SHIFTS MATCHES "^(12|16|20)(,(12|16|20))*$")
    message(FATAL_ERROR "SUNSTONE_NPU_TENSOR_PAGE_SHIFTS takes 12, 16 or 20 for each slot, separated by commas")
  endif()
  target_compile_definitions(sunstone-a733-os-core PRIVATE "SUNSTONE_NPU_TENSOR_PAGE_SHIFTS={${SUNSTONE_NPU_TENSOR_PAGE_SHIFTS}}")
endif()
if(SUNSTONE_NPU_TRAFFIC_COUNTERS)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_NPU_TRAFFIC_COUNTERS=1)
endif()
# SUNSTONE_NPU_OP_TIMING, the most operations of any graph of the image, lets a job run a graph's first operations only
# (drivers/npu/npu_runtime_queue.c, struct ss_npu_queue_cut).
set(SUNSTONE_NPU_OP_TIMING "" CACHE STRING "Most operations of a graph whose jobs may be cut at an operation end")
if(SUNSTONE_NPU_OP_TIMING)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_NPU_OP_TIMING=${SUNSTONE_NPU_OP_TIMING}u)
endif()
target_compile_definitions(sunstone-a733-os-core PRIVATE SS_PULL_MOVES_PER_PASS=${SUNSTONE_PULL_MOVES_PER_PASS}u)
if(SUNSTONE_OWNER_COUNTERS)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_OWNER_COUNTERS=1)
endif()
if(SUNSTONE_CONTROL_TASK_EL1)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_CONTROL_TASK_EL1=1)
  set_source_files_properties("${os_root}/runtime/control_irq.c" PROPERTIES COMPILE_DEFINITIONS SUNSTONE_CONTROL_TASK_EL1=1)
endif()
if(SUNSTONE_IRQ_COUNT)
  if(SUNSTONE_LATENCY)
    message(FATAL_ERROR "The interrupt counter and the latency recorder both wrap vApplicationIRQHandler")
  endif()
  target_link_options(sunstone-a733-os-core PRIVATE -Wl,--wrap=vApplicationIRQHandler)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_IRQ_COUNT=1)
  if(SUNSTONE_PMU_ACCOUNT)
    target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_PMU_ACCOUNT=1)
  endif()
  if(SUNSTONE_PMU_RESULT)
    target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_PMU_RESULT=1)
  endif()
endif()
if(SUNSTONE_LATENCY_SWEEP AND NOT SUNSTONE_LATENCY)
  message(FATAL_ERROR "The span sweep needs the latency recorder")
endif()
if(SUNSTONE_LATENCY)
  if(SUNSTONE_LATENCY_SWEEP)
    target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_LATENCY_SWEEP=1)
  endif()
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_LATENCY=1)
  sunstone_enable_scheduler_latency_trace(sunstone-a733-os-core)
  if(SUNSTONE_LATENCY_PMU)
    target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_LATENCY_PMU=1)
  endif()
  target_link_options(sunstone-a733-os-core PRIVATE -Wl,--wrap=vApplicationIRQHandler)
  sunstone_enable_latency_port(sunstone-a733-os-core)
  get_target_property(os_sources sunstone-a733-os-core SOURCES)
  get_target_property(latency_port_inputs sunstone-a733-os-core SUNSTONE_LATENCY_PORT_INPUTS)
  list(APPEND os_external_inputs ${latency_port_inputs})
endif()
if(SUNSTONE_BG_LOAD)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_BG_LOAD=1)
endif()
if(NOT SUNSTONE_TLBI_ISSUER STREQUAL "")
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_TLBI_ISSUER=${SUNSTONE_TLBI_ISSUER}
    SUNSTONE_TLBI_PERIOD_TICKS=${SUNSTONE_TLBI_PERIOD_TICKS} SUNSTONE_TLBI_CORE=${SUNSTONE_TLBI_CORE})
endif()
if(SUNSTONE_A733_OS_SD_WRITE)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_OS_SD_WRITE=1)
endif()
if(SUNSTONE_A733_OS_DMA)
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_OS_DMA=1)
endif()
# Every function of the OS, its device objects and the application starts on a 16-byte boundary. Otherwise a function's
# address modulo 8 depends on the size of all code linked before it, so an unrelated OS change can move an application's
# hot loops to the other alignment and change their speed on the Cortex-A55. The NPU encoder's scalar conversion loops
# ran 25% slower with its conversion function at 4 modulo 8 than at 0.
target_compile_options(sunstone-a733-os-core PRIVATE -falign-functions=16)
# The relaxed units and the applications are scheduled for the in-order Cortex-A55 that six of the eight cores are (the
# Cortex-A76 cores run the same code, out of order); see cmake/codegen-align.cmake. The strict units, which are boot and device
# code, are not: the tuning unrolls their loops, which adds 9 percent to their instructions and gains nothing measurable.
set(SUNSTONE_A733_TABLE_WALKS "default" CACHE STRING "OS EL1 walk profile: default, cached or uncached")
set_property(CACHE SUNSTONE_A733_TABLE_WALKS PROPERTY STRINGS default cached uncached)
if(SUNSTONE_A733_TABLE_WALKS STREQUAL "cached")
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_CACHEABLE_TABLE_WALKS=1)
elseif(SUNSTONE_A733_TABLE_WALKS STREQUAL "uncached")
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_A733_CACHEABLE_TABLE_WALKS=0)
elseif(NOT SUNSTONE_A733_TABLE_WALKS STREQUAL "default")
  message(FATAL_ERROR "SUNSTONE_A733_TABLE_WALKS must be default, cached or uncached")
endif()
# Publish the exact OS compile configuration to application and device objects, except one flag. Application sources
# (add_sunstone_application, which sets SUNSTONE_APPLICATION_NAME) are built without -mgeneral-regs-only, so that an
# application task can use NEON: every task has an FP context (configUSE_TASK_FPU_SUPPORT 2). OS units, services and
# images keep the flag. An application that wants it adds it to its own target. In an image linked with
# configSS_IRQ_SAVES_FP 0, checks/irq-general-regs.py refuses any unit without the flag that exception code reaches
# (its rule 2), and any FP instruction there (rule 1).
foreach(property COMPILE_OPTIONS INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_FEATURES)
  get_target_property(value sunstone-a733-os-core ${property})
  if(property STREQUAL "COMPILE_OPTIONS" AND NOT value STREQUAL "value-NOTFOUND")
    list(FIND value "$<$<COMPILE_LANGUAGE:C>:-mgeneral-regs-only>" general)
    if(general EQUAL -1)
      message(FATAL_ERROR "the OS core's compile options lack the C-only -mgeneral-regs-only this file publishes per target")
    endif()
    list(REMOVE_ITEM value "$<$<COMPILE_LANGUAGE:C>:-mgeneral-regs-only>")
    if(value MATCHES "general-regs-only")
      message(FATAL_ERROR "the OS core's compile options name -mgeneral-regs-only in a form this file does not publish per target")
    endif()
    list(INSERT value ${general}
      "$<$<AND:$<COMPILE_LANGUAGE:C>,$<NOT:$<BOOL:$<TARGET_PROPERTY:SUNSTONE_APPLICATION_NAME>>>>:-mgeneral-regs-only>")
  endif()
  if(NOT value STREQUAL "value-NOTFOUND")
    set_property(TARGET sunstone-os-settings PROPERTY INTERFACE_${property} "${value}")
  endif()
endforeach()
if(SUNSTONE_A733_OS_USB_CLASSES)
  target_compile_definitions(sunstone-os-settings INTERFACE SUNSTONE_USB_LEDGER_MEMORY=1)
  include("${CMAKE_CURRENT_LIST_DIR}/usb-host-devices.cmake")
  sunstone_usb_host_devices(sunstone-a733-os-core a733-board-usb2-host sunstone-os-settings)
endif()
# Keep libraries with their existing device owner. The main core is built even
# when no application is selected; descriptors and result storage belong to images.
file(GLOB os_headers "${os_root}/apps/os/*.h")
if(SUNSTONE_A733_OS_USB_CLASSES)
  list(APPEND os_headers "${os_root}/include/a733_usb_memory.h" "${os_root}/include/sunstone_usb_service.h"
    "${os_root}/include/sunstone_usb_hid.h" "${os_root}/include/sunstone_usb_serial.h"
    "${os_root}/include/sunstone_usb_uvc.h" "${os_root}/include/sunstone_usb_transport.h")
endif()
if(SUNSTONE_A733_OS_USB_JPEG)
  list(APPEND os_headers "${os_root}/apps/jpeg/native-shared.h" "${os_root}/include/sunstone_usb_jpeg.h")
endif()
set(os_inputs ${board_inputs} ${os_sources} ${os_headers} ${os_generated} ${os_patches} ${os_external_inputs}
  "${os_root}/include/os_memory_tables.h" "${os_root}/include/umem.h"
  "${os_root}/include/umem_policy.h" "${os_root}/include/umem_cpu.h"
  "${os_root}/platform/a733-smp-cached/irq_table.h" "${os_root}/include/a733_fault.h"
  "${os_root}/include/a733_thermal.h" "${os_root}/include/a733_thermal_native.h"
  "${os_root}/include/gicv3_spi.h" "${os_root}/include/sunstone_deadline.h" "${CMAKE_CURRENT_LIST_FILE}")
list(REMOVE_ITEM os_inputs "${board_build}/build-id.c")
list(REMOVE_DUPLICATES os_inputs)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${os_inputs})
set_property(TARGET sunstone-a733-os-core PROPERTY SUNSTONE_INPUTS "${os_inputs}")
set_property(TARGET sunstone-a733-os-core PROPERTY SUNSTONE_LINK_SCRIPT "${os_build}/link-os.ld")
set_property(TARGET sunstone-a733-os-core PROPERTY SUNSTONE_DEVICE_OBJECTS "${os_service_targets}")

if(SUNSTONE_GPU_TIMING)
  target_compile_definitions(sunstone-a733-os-core PUBLIC SUNSTONE_GPU_TIMING=1)
  target_compile_definitions(sunstone-a733-os-gpu PRIVATE SUNSTONE_GPU_TIMING=1)
  if(SUNSTONE_GPU_NSI_PMU)
    target_compile_definitions(sunstone-a733-os-core PUBLIC SUNSTONE_GPU_NSI_PMU=1)
    target_compile_definitions(sunstone-a733-os-gpu PRIVATE SUNSTONE_GPU_NSI_PMU=1)
  endif()
  foreach(symbol gpu_queue_submit gpu_queue_wait pvr_cccb_begin pvr_cccb_poll pvr_ccb_submit aarch64_device_cache xQueueReceive)
    target_link_options(sunstone-a733-os-core INTERFACE "-Wl,--wrap=${symbol}")
  endforeach()
endif()

# Strict alignment only where the unit needs it (cmake/codegen-align.cmake), decided once every source is added.
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL sunstone_apply_alignment)
