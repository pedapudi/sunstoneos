# Select one application of the native OS core. An empty selection builds the
# same OS services with no application task.
set(SUNSTONE_APPLICATION "" CACHE STRING "Registered OS application name; empty builds only OS services")
if(SUNSTONE_APPLICATION MATCHES "^vulkan-(cube|compute-transfer)$")
  set(SUNSTONE_GPU_VULKAN ON)
endif()
include("${CMAKE_CURRENT_LIST_DIR}/sunstone-os-core.cmake")
if(NOT TARGET sunstone-a733-os-core)
  return()
endif()
include("${CMAKE_CURRENT_LIST_DIR}/sunstone-image.cmake")
# The contract magic selects the lifetime. USB classes retain their supervised
# image profile except for the empty-port failure diagnostic.
set(os_lifetime return)
if(SUNSTONE_A733_OS_USB_CLASSES AND NOT os_usb_failure_test)
  set(os_lifetime supervised)
endif()
if(SUNSTONE_APPLICATION STREQUAL "")
  add_sunstone_image(sunstone-a733-os LIFETIME ${os_lifetime})
elseif(SUNSTONE_APPLICATION STREQUAL "hello-compute")
  set(SUNSTONE_HELLO_CLUSTER "a55" CACHE STRING "CPU-return control placement: a55 or a76")
  if(NOT SUNSTONE_HELLO_CLUSTER MATCHES "^(a55|a76)$")
    message(FATAL_ERROR "SUNSTONE_HELLO_CLUSTER must be a55 or a76")
  endif()
  set(hello_pmu_inputs)
  if(SUNSTONE_PMU_RESULT)
    list(APPEND hello_pmu_inputs "${SUNSTONE_SOURCE_ROOT}/apps/hello-compute/pmu.c")
  endif()
  add_sunstone_application(hello-compute
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/hello-compute/main.c"
    INPUTS ${hello_pmu_inputs})
  if(SUNSTONE_HELLO_CLUSTER STREQUAL "a76")
    target_compile_definitions(hello-compute PRIVATE HELLO_COMPUTE_A76=1)
  endif()
  add_sunstone_image(sunstone-a733-os-hello LIFETIME ${os_lifetime} APPLICATION hello-compute)
  if(SUNSTONE_PMU_RESULT)
    target_sources(sunstone-a733-os-hello PRIVATE ${hello_pmu_inputs})
    target_link_options(sunstone-a733-os-hello PRIVATE -Wl,--wrap=hello_compute_main)
  endif()
elseif(SUNSTONE_APPLICATION STREQUAL "vdec-check")
  # Links the video decoder service, so the image routes INTID 81 and a session may grant the device (docs/video-decode-os.md).
  # Stage 1 measures PCK600 transitions back to back (docs/power-domains.md).
  add_sunstone_application(vdec-check
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/vdec-check/main.c"
    LIBRARIES sunstone-a733-os-video-decode)
  target_compile_definitions(sunstone-a733-os-video-decode PRIVATE SUNSTONE_VIDEO_DECODE_MEASURE=1)
  add_sunstone_image(sunstone-a733-os-vdec-check LIFETIME ${os_lifetime} APPLICATION vdec-check)
elseif(SUNSTONE_APPLICATION STREQUAL "h264-decode" OR SUNSTONE_APPLICATION STREQUAL "hevc-decode")
  set(decoder_target sunstone-a733-os-video-decode)
  if(SUNSTONE_APPLICATION STREQUAL "h264-decode")
    set(codec 264)
    target_sources(${decoder_target} PRIVATE "${SUNSTONE_SOURCE_ROOT}/drivers/video/a733_video_h264.c")
  else()
    set(codec 265)
    set(SUNSTONE_HEVC_SOURCE "" CACHE PATH "Pinned GStreamer HEVC parser and Cedrus source")
    set(SUNSTONE_HEVC_READER_SOURCE "" CACHE PATH "Pinned GStreamer NAL reader")
    set(hevc_gst "${CMAKE_CURRENT_BINARY_DIR}/os-hevc-parser")
    execute_process(COMMAND "${Python3_EXECUTABLE}" "${SUNSTONE_SOURCE_ROOT}/apps/hevc/gst-source.py"
      --source "${SUNSTONE_HEVC_SOURCE}" --reader "${SUNSTONE_HEVC_READER_SOURCE}" --output "${hevc_gst}"
      COMMAND_ERROR_IS_FATAL ANY)
    target_sources(${decoder_target} PRIVATE
      "${SUNSTONE_SOURCE_ROOT}/apps/hevc/parse.c"
      "${SUNSTONE_SOURCE_ROOT}/drivers/video/a733_video_hevc.c"
      "${hevc_gst}/gst-hevc-parser.c" "${hevc_gst}/gst-nal.c")
    target_include_directories(${decoder_target} PRIVATE "${hevc_gst}" "${SUNSTONE_SOURCE_ROOT}/apps/hevc")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${SUNSTONE_SOURCE_ROOT}/apps/hevc/gst-source.py" "${SUNSTONE_SOURCE_ROOT}/apps/hevc/sources.json"
      "${SUNSTONE_HEVC_READER_SOURCE}/pins.json")
  endif()
  target_compile_definitions(${decoder_target} PRIVATE SUNSTONE_VDEC_CODEC=${codec})
  add_sunstone_application(${SUNSTONE_APPLICATION}
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/h264/return-check.c"
    LIBRARIES ${decoder_target})
  target_compile_definitions(${SUNSTONE_APPLICATION} PRIVATE SUNSTONE_VDEC_CODEC=${codec})
  add_sunstone_image(sunstone-a733-os-${SUNSTONE_APPLICATION} LIFETIME ${os_lifetime} APPLICATION ${SUNSTONE_APPLICATION})
elseif(SUNSTONE_APPLICATION STREQUAL "venc-check")
  # Links the video encoder service, so the image routes INTID 80 and a session may grant the device (docs/designs/video-encode.md).
  add_sunstone_application(venc-check
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/venc-check/main.c"
    LIBRARIES sunstone-a733-os-video-encode)
  target_compile_definitions(sunstone-a733-os-video-encode PRIVATE SUNSTONE_VIDEO_ENCODE_MEASURE=1)
  add_sunstone_image(sunstone-a733-os-venc-check LIFETIME ${os_lifetime} APPLICATION venc-check)
elseif(SUNSTONE_APPLICATION STREQUAL "venc-h264")
  # The encoder's H.264 board check: one stream of one picture size per open (docs/designs/video-encode.md, "The H.264 service").
  # Configure -DSUNSTONE_VENC_H264_WIDTH and -DSUNSTONE_VENC_H264_HEIGHT for a size other than 640 by 480.
  if(NOT SUNSTONE_VENC_H264_WIDTH)
    set(SUNSTONE_VENC_H264_WIDTH 640)
  endif()
  if(NOT SUNSTONE_VENC_H264_HEIGHT)
    set(SUNSTONE_VENC_H264_HEIGHT 480)
  endif()
  add_sunstone_application(venc-h264
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/venc-check/h264.c"
    LIBRARIES sunstone-a733-os-video-encode)
  target_compile_definitions(venc-h264 PRIVATE VENC_H264_WIDTH=${SUNSTONE_VENC_H264_WIDTH}u VENC_H264_HEIGHT=${SUNSTONE_VENC_H264_HEIGHT}u)
  target_compile_definitions(sunstone-a733-os-video-encode PRIVATE SUNSTONE_VIDEO_ENCODE_MEASURE=1)
  add_sunstone_image(sunstone-a733-os-venc-h264 LIFETIME ${os_lifetime} APPLICATION venc-h264)
elseif(SUNSTONE_APPLICATION STREQUAL "g2d-check")
  # Declares the G2D device: the session grants it and the image routes INTID 83 (docs/g2d-os.md).
  option(SUNSTONE_G2D_CHECK_IOVA "Exercise IOMMU reuse across distinct G2D surfaces" OFF)
  if(SUNSTONE_G2D_CHECK_IOVA)
    set(g2d_check_source iova.c)
  else()
    set(g2d_check_source main.c)
  endif()
  add_sunstone_application(g2d-check
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/g2d-check/${g2d_check_source}")
  add_sunstone_image(sunstone-a733-os-g2d-check LIFETIME ${os_lifetime} APPLICATION g2d-check)
elseif(SUNSTONE_APPLICATION STREQUAL "g2d-rotate")
  # The first rotate-module stage: four degrees into disjoint rectangles (docs/g2d-os.md#rotate-module).
  add_sunstone_application(g2d-rotate
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/g2d-rotate/main.c")
  add_sunstone_image(sunstone-a733-os-g2d-rotate LIFETIME ${os_lifetime} APPLICATION g2d-rotate)
elseif(SUNSTONE_APPLICATION STREQUAL "g2d-convert")
  # The camera-frame conversion stage: packed YUYV to RGB and scaling for model input, with the Lanczos vertical variant
  # (docs/g2d-os.md#packed-conversion-stage).
  if(NOT SUNSTONE_G2D_CONVERT_VARIANTS)
    message(FATAL_ERROR "g2d-convert programs the Lanczos vertical variant: configure with -DSUNSTONE_G2D_CONVERT_VARIANTS=ON")
  endif()
  add_sunstone_application(g2d-convert
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/g2d-convert/main.c")
  add_sunstone_image(sunstone-a733-os-g2d-convert LIFETIME ${os_lifetime} APPLICATION g2d-convert)
elseif(SUNSTONE_APPLICATION STREQUAL "i2c-scan")
  add_sunstone_application(i2c-scan
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/i2c-scan/main.c")
  add_sunstone_image(sunstone-a733-os-i2c-scan LIFETIME ${os_lifetime} APPLICATION i2c-scan)
elseif(SUNSTONE_APPLICATION STREQUAL "serial-loopback")
  add_sunstone_application(serial-loopback
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/serial-loopback/main.c")
  add_sunstone_image(sunstone-a733-os-serial-loopback LIFETIME ${os_lifetime} APPLICATION serial-loopback)
elseif(SUNSTONE_APPLICATION STREQUAL "serial-rt")
  add_sunstone_application(serial-rt
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/serial-rt/main.c")
  add_sunstone_image(sunstone-a733-os-serial-rt LIFETIME ${os_lifetime} APPLICATION serial-rt)
elseif(SUNSTONE_APPLICATION STREQUAL "pin-rt")
  add_sunstone_application(pin-rt SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/pin-rt/main.c")
  add_sunstone_image(sunstone-a733-os-pin-rt LIFETIME ${os_lifetime} APPLICATION pin-rt)
elseif(SUNSTONE_APPLICATION STREQUAL "rtc-alarm")
  add_sunstone_application(rtc-alarm
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/rtc-alarm/main.c")
  add_sunstone_image(sunstone-a733-os-rtc-alarm LIFETIME ${os_lifetime} APPLICATION rtc-alarm)
elseif(SUNSTONE_APPLICATION STREQUAL "rtc-crystal")
  add_sunstone_application(rtc-crystal
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/rtc-crystal/main.c")
  add_sunstone_image(sunstone-a733-os-rtc-crystal LIFETIME ${os_lifetime} APPLICATION rtc-crystal)
elseif(SUNSTONE_APPLICATION STREQUAL "counter-skew")
  add_sunstone_application(counter-skew
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/counter-skew/main.c")
  add_sunstone_image(sunstone-a733-os-counter-skew LIFETIME ${os_lifetime} APPLICATION counter-skew)
elseif(SUNSTONE_APPLICATION STREQUAL "memcpy-bench")
  add_sunstone_application(memcpy-bench
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/memcpy-bench/main.c")
  add_sunstone_image(sunstone-a733-os-memcpy-bench LIFETIME ${os_lifetime} APPLICATION memcpy-bench)
elseif(SUNSTONE_APPLICATION STREQUAL "dma-events")
  include("${SUNSTONE_SOURCE_ROOT}/apps/dma-events/cmake/application.cmake")
elseif(SUNSTONE_APPLICATION STREQUAL "usb0-hold")
  # Holds a bounded session while the host runs OS commands over USB0 (apps/usb0-hold/main.c).
  include("${SUNSTONE_SOURCE_ROOT}/apps/usb0-hold/cmake/application.cmake")
elseif(SUNSTONE_APPLICATION STREQUAL "thermal-perf")
  # Real heat against the session's trips (the vendor's 90 C passive and 110 C critical). The 2026-12-11 step
  # qualification lowered the CPU passive trip to 44 C, because the heat could not reach 90 C in its 8 s window; give
  # -DSUNSTONE_THERMAL_PERF_PASSIVE_MC=44000 to repeat it.
  set(SUNSTONE_THERMAL_PERF_PASSIVE_MC "" CACHE STRING "thermal-perf only: a lowered CPU passive trip in millicelsius")
  if(SUNSTONE_THERMAL_PERF_PASSIVE_MC)
    target_compile_definitions(sunstone-a733-os-core PRIVATE
      SUNSTONE_THERMAL_PERF_PASSIVE_MC=${SUNSTONE_THERMAL_PERF_PASSIVE_MC})
  endif()
  include("${SUNSTONE_SOURCE_ROOT}/apps/thermal-perf/cmake/application.cmake")
elseif(SUNSTONE_APPLICATION STREQUAL "esp-flash")
  if(NOT SUNSTONE_A733_OS_USB_CLASSES)
    message(FATAL_ERROR "esp-flash needs SUNSTONE_A733_OS_USB_CLASSES=ON")
  endif()
  include("${SUNSTONE_SOURCE_ROOT}/apps/esp-flash/cmake/application.cmake")
  add_sunstone_image(sunstone-a733-os-esp-flash LIFETIME return APPLICATION esp-flash)
elseif(SUNSTONE_APPLICATION STREQUAL "usb-empty-fail")
  add_sunstone_application(usb-empty-fail
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/usb-empty-fail/main.c")
  add_sunstone_image(sunstone-a733-os-usb-empty-fail LIFETIME return APPLICATION usb-empty-fail)
elseif(SUNSTONE_APPLICATION STREQUAL "usbserial-probe")
  add_sunstone_application(usbserial-probe
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/usbserial-probe/main.c")
  add_sunstone_image(sunstone-a733-os-usbserial-probe LIFETIME return APPLICATION usbserial-probe)
elseif(SUNSTONE_APPLICATION STREQUAL "usb-webcam")
  add_sunstone_application(usb-webcam
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/usb-webcam/main.c")
  add_sunstone_image(sunstone-a733-os-usb-webcam LIFETIME return APPLICATION usb-webcam)
elseif(SUNSTONE_APPLICATION STREQUAL "radio-scan")
  if(NOT SUNSTONE_A733_OS_RADIO_SCAN)
    message(FATAL_ERROR "radio-scan needs SUNSTONE_A733_OS_RADIO_SCAN=ON")
  endif()
  add_sunstone_application(radio-scan
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/radio-scan/main.c")
  option(SUNSTONE_RADIO_SCAN_FAILURE_TEST "Inject application failure after a successful radio scan" OFF)
  target_compile_definitions(radio-scan PRIVATE
    "$<$<BOOL:${SUNSTONE_RADIO_SCAN_FAILURE_TEST}>:SUNSTONE_RADIO_SCAN_FAILURE_TEST=1>")
  add_sunstone_image(sunstone-a733-os-radio-scan LIFETIME ${os_lifetime} APPLICATION radio-scan)
  # Core 0's load per task and per interrupt for the radio's record (include/core_load.h): core 0 carries the radio
  # owner with its network task and every housekeeping service, and the record says what each takes.
  target_sources(sunstone-a733-os-radio-scan PRIVATE "${SUNSTONE_SOURCE_ROOT}/apps/os/core_load.c")
elseif(SUNSTONE_APPLICATION STREQUAL "wifi-udp-check")
  if(NOT SUNSTONE_A733_OS_RADIO_SCAN)
    message(FATAL_ERROR "wifi-udp-check needs SUNSTONE_A733_OS_RADIO_SCAN=ON")
  endif()
  add_library(sunstone-a733-os-wifi-udp-fixture OBJECT EXCLUDE_FROM_ALL
    "${SUNSTONE_SOURCE_ROOT}/apps/wifi-udp-check/client.c"
    "${SUNSTONE_SOURCE_ROOT}/apps/wifi-udp-check/check.h")
  target_link_libraries(sunstone-a733-os-wifi-udp-fixture PRIVATE sunstone-os-settings)
  add_sunstone_application(wifi-udp-check
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/wifi-udp-check/main.c"
    LIBRARIES sunstone-a733-os-wifi-udp-fixture)
  add_sunstone_image(sunstone-a733-os-wifi-udp-check LIFETIME return APPLICATION wifi-udp-check)
  target_link_options(sunstone-a733-os-wifi-udp-check PRIVATE -Wl,--wrap=board_radio_client_poll)
elseif(SUNSTONE_APPLICATION STREQUAL "time-check")
  # The wall clock's board run (docs/designs/wall-clock.md): the radio station's serve stage keeps the network up while the
  # network task's time client follows the session's declared server.
  if(NOT SUNSTONE_A733_OS_RADIO_SCAN)
    message(FATAL_ERROR "time-check needs SUNSTONE_A733_OS_RADIO_SCAN=ON")
  endif()
  add_sunstone_application(time-check
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/time-check/main.c")
  add_sunstone_image(sunstone-a733-os-time-check LIFETIME ${os_lifetime} APPLICATION time-check)
elseif(SUNSTONE_APPLICATION STREQUAL "bluetooth-check")
  if(NOT (SUNSTONE_A733_OS_RADIO_SCAN AND SUNSTONE_A733_OS_CLASSIC_PROFILES AND SUNSTONE_A733_BLUETOOTH_MEASURE))
    message(FATAL_ERROR "bluetooth-check needs the radio, Classic profiles and Bluetooth measurement")
  endif()
  set(bluetooth_check_dir "${SUNSTONE_SOURCE_ROOT}/apps/bluetooth-check")
  set(ble_hid_bond_disk "${bluetooth_check_dir}/bond_disk.c")
  if(SUNSTONE_A733_OS_SD_WRITE)
    set(ble_hid_bond_disk "${bluetooth_check_dir}/bond_card.c")
  endif()
  add_sunstone_application(bluetooth-check
    SOURCES "${bluetooth_check_dir}/main.c" "${bluetooth_check_dir}/le.c" "${bluetooth_check_dir}/peripheral.c"
            "${bluetooth_check_dir}/hid.c" "${bluetooth_check_dir}/le_links.c"
            "${bluetooth_check_dir}/classic.c" "${bluetooth_check_dir}/classic_audio.c"
            "${bluetooth_check_dir}/classic_hfp.c" "${ble_hid_bond_disk}"
            "${SUNSTONE_SOURCE_ROOT}/drivers/storage/fat32_rw.c"
            "${SUNSTONE_SOURCE_ROOT}/drivers/storage/sunstone_fs.c")
  target_compile_definitions(bluetooth-check PRIVATE SUNSTONE_A733_BLUETOOTH_MEASURE=1
    "$<$<BOOL:${SUNSTONE_A733_OS_SD_WRITE}>:BLUETOOTH_HID_CARD_BONDS=1>")
  add_sunstone_image(sunstone-a733-os-bluetooth-check LIFETIME ${os_lifetime} APPLICATION bluetooth-check)
elseif(SUNSTONE_APPLICATION STREQUAL "ssh-shell")
  # The SSH server's board stages (docs/designs/ssh.md 11): the radio station's serve stage keeps the Wi-Fi network up
  # while the SSH service serves; built like radio-scan, with the SSH service linked. Built with SUNSTONE_A733_OS_SD_WRITE,
  # it links the storage service and serves the card's files too (stage 5): the session's first input is then the card's
  # write bounds, which the runner admits with the coordinator's approval record (tools/storage_bounds.py).
  if(NOT SUNSTONE_A733_OS_RADIO_SCAN OR NOT TARGET sunstone-a733-os-ssh)
    message(FATAL_ERROR "ssh-shell needs SUNSTONE_A733_OS_RADIO_SCAN=ON and Monocypher (tools/fetch-sources.py monocypher)")
  endif()
  set(ssh_shell_libraries sunstone-a733-os-ssh sunstone-a733-os-sd)
  if(SUNSTONE_A733_OS_SD_WRITE)
    set_source_files_properties("${SUNSTONE_SOURCE_ROOT}/apps/ssh-shell/main.c" PROPERTIES COMPILE_DEFINITIONS SSH_SHELL_FILES=1)
    list(APPEND ssh_shell_libraries sunstone-a733-os-storage)
  endif()
  add_sunstone_application(ssh-shell
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/ssh-shell/main.c"
    LIBRARIES ${ssh_shell_libraries})
  add_sunstone_image(sunstone-a733-os-ssh-shell LIFETIME ${os_lifetime} APPLICATION ssh-shell)
  target_sources(sunstone-a733-os-ssh-shell PRIVATE "${SUNSTONE_SOURCE_ROOT}/apps/os/core_load.c")
elseif(SUNSTONE_APPLICATION STREQUAL "large-region-test")
  # The 1 GiB region needs the upper memory mapped, which the table builder does only after the address-test
  # decode check (cmake/a733-smp-cached.cmake).
  if(NOT SUNSTONE_A733_DRAM_DECODE_PROBE)
    message(FATAL_ERROR "large-region-test needs -DSUNSTONE_A733_DRAM_DECODE_PROBE=ON")
  endif()
  # The test runs on the A76 cluster with CPU clock grants. Its session lists the card file as large region 0
  # (tools/session.py --large) and grants a 120 s run deadline (--run-us), 40 s for the short read and the failure
  # variant; the lifetime follows the run deadline (tools/session_lifetime.py). The image links the card loader.
  set(large_region_source "${SUNSTONE_SOURCE_ROOT}/apps/large-region-test/main.c")
  option(SUNSTONE_LARGE_REGION_FAIL_AFTER_READ "Fail the application after the card file listed in the session passes its digest check" OFF)
  option(SUNSTONE_LARGE_REGION_SHORT_READ "Read the card file listed in the session and report SD waits" OFF)
  if(SUNSTONE_LARGE_REGION_SHORT_READ AND (SUNSTONE_LARGE_REGION_FAIL_AFTER_READ OR SUNSTONE_A733_OS_SD_WRITE))
    message(FATAL_ERROR "The short read requires read-only storage and the normal application result")
  endif()
  if(SUNSTONE_LARGE_REGION_FAIL_AFTER_READ)
    set(large_region_source "${SUNSTONE_SOURCE_ROOT}/apps/large-region-test/failure.c")
  endif()
  add_sunstone_application(large-region
    SOURCES "${large_region_source}"
    LIBRARIES sunstone-a733-os-sd)
  if(SUNSTONE_LARGE_REGION_SHORT_READ)
    target_compile_definitions(large-region PRIVATE SUNSTONE_LARGE_REGION_SD_COUNTERS=1)
  endif()
  add_sunstone_image(sunstone-a733-os-large-region-test LIFETIME ${os_lifetime} APPLICATION large-region)
elseif(SUNSTONE_APPLICATION STREQUAL "heap-test")
  # The heap beyond the linked 1 MiB grows from the memory ledger in upper memory (step 1 of
  # docs/designs/application-memory-layout.md); the table builder maps upper memory only after the address-test decode
  # check (cmake/a733-smp-cached.cmake).
  if(NOT SUNSTONE_A733_DRAM_DECODE_PROBE)
    message(FATAL_ERROR "heap-test needs -DSUNSTONE_A733_DRAM_DECODE_PROBE=ON")
  endif()
  set(SUNSTONE_HEAP_TEST_MODE "0" CACHE STRING "0: use the heap; 1: read it from a task in no space; 2: read the byte after it; 3: share it with a worker")
  add_sunstone_application(heap-test
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/heap-test/main.c")
  set(SUNSTONE_HEAP_TEST_NOTIFY_WAIT "0" CACHE STRING "1: mode 3 waits for the worker's task notification, not its flag")
  target_compile_definitions(heap-test PRIVATE HEAP_TEST_MODE=${SUNSTONE_HEAP_TEST_MODE}
    HEAP_TEST_NOTIFY_WAIT=${SUNSTONE_HEAP_TEST_NOTIFY_WAIT})
  add_sunstone_image(sunstone-a733-os-heap-test LIFETIME ${os_lifetime} APPLICATION heap-test)
elseif(SUNSTONE_APPLICATION STREQUAL "memory-acquire")
  # Memory while the application runs (docs/designs/application-memory-layout.md, open item 2): the ledger hands out
  # upper memory only after the address-test decode check (cmake/a733-smp-cached.cmake).
  if(NOT SUNSTONE_A733_DRAM_DECODE_PROBE)
    message(FATAL_ERROR "memory-acquire needs -DSUNSTONE_A733_DRAM_DECODE_PROBE=ON")
  endif()
  add_sunstone_application(memory-acquire
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/memory-acquire/main.c")
  add_sunstone_image(sunstone-a733-os-memory-acquire LIFETIME ${os_lifetime} APPLICATION memory-acquire)
elseif(SUNSTONE_APPLICATION STREQUAL "nc-qualify")
  # The board qualification of the ledger's non-cacheable conversion (docs/designs/ledger-nc.md).
  if(NOT SUNSTONE_A733_DRAM_DECODE_PROBE)
    message(FATAL_ERROR "nc-qualify needs -DSUNSTONE_A733_DRAM_DECODE_PROBE=ON")
  endif()
  add_sunstone_application(nc-qualify
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/nc-qualify/main.c")
  add_sunstone_image(sunstone-a733-os-nc-qualify LIFETIME ${os_lifetime} APPLICATION nc-qualify)
elseif(SUNSTONE_APPLICATION STREQUAL "npu-soak")
  include("${SUNSTONE_SOURCE_ROOT}/apps/npu-soak/cmake/application.cmake")
  add_sunstone_image(sunstone-a733-os-npu-soak LIFETIME ${os_lifetime} APPLICATION npu-soak)
elseif(SUNSTONE_APPLICATION STREQUAL "compose-measure")
  include("${SUNSTONE_SOURCE_ROOT}/apps/compose-measure/cmake/application.cmake")
  add_sunstone_image(sunstone-a733-os-compose-measure LIFETIME ${os_lifetime} APPLICATION compose-measure)
elseif(SUNSTONE_APPLICATION STREQUAL "slot1-test")
  if(NOT SUNSTONE_A733_DRAM_DECODE_PROBE)
    message(FATAL_ERROR "slot1-test needs -DSUNSTONE_A733_DRAM_DECODE_PROBE=ON")
  endif()
  set(SUNSTONE_SLOT1_TEST_MODE "0" CACHE STRING "0: use the region; 1: use it, then read the byte after it; 2: overflow the main stack")
  add_sunstone_application(slot1-test
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/slot1-test/main.c")
  target_compile_definitions(slot1-test PRIVATE SLOT1_TEST_MODE=${SUNSTONE_SLOT1_TEST_MODE})
  add_sunstone_image(sunstone-a733-os-slot1-test LIFETIME ${os_lifetime} APPLICATION slot1-test)
elseif(SUNSTONE_APPLICATION STREQUAL "large-6g")
  # A 6 GiB region with no source: bandwidth and integrity (probe 0), or one isolation fault (probes 1 to 3).
  if(NOT SUNSTONE_A733_DRAM_DECODE_PROBE)
    message(FATAL_ERROR "large-6g needs -DSUNSTONE_A733_DRAM_DECODE_PROBE=ON")
  endif()
  set(SUNSTONE_LARGE_6G_PROBE 0 CACHE STRING "large-6g: 0 bandwidth and integrity, 1 below, 2 above, 3 other space")
  set_source_files_properties("${SUNSTONE_SOURCE_ROOT}/apps/large-6g/main.c" PROPERTIES COMPILE_DEFINITIONS LARGE_6G_PROBE=${SUNSTONE_LARGE_6G_PROBE})
  add_sunstone_application(large-6g
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/large-6g/main.c")
  add_sunstone_image(sunstone-a733-os-large-6g LIFETIME ${os_lifetime} APPLICATION large-6g)
elseif(SUNSTONE_APPLICATION STREQUAL "storage-write-test")
  # Creates the region test file through the FAT32 write service; the image is write-capable, so the runner needs the
  # coordinator's approval record for its bounds (tools/storage_bounds.py).
  if(NOT SUNSTONE_A733_OS_SD_WRITE)
    message(FATAL_ERROR "storage-write-test needs -DSUNSTONE_A733_OS_SD_WRITE=ON")
  endif()
  add_sunstone_application(storage-write
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/storage-write-test/main.c"
            "${SUNSTONE_SOURCE_ROOT}/apps/storage-write-test/sha256_ce.S"
            "${SUNSTONE_SOURCE_ROOT}/drivers/storage/fat32_rw.c")
  add_sunstone_image(sunstone-a733-os-storage-write-test LIFETIME ${os_lifetime} APPLICATION storage-write)
elseif(SUNSTONE_APPLICATION STREQUAL "storage-check")
  # The storage service as an application without a network sees it (apps/storage-check/main.c): a boot count on the
  # card, read and rewritten each session. Write-capable, so the runner needs the coordinator's approval record.
  if(NOT SUNSTONE_A733_OS_SD_WRITE)
    message(FATAL_ERROR "storage-check needs -DSUNSTONE_A733_OS_SD_WRITE=ON")
  endif()
  add_sunstone_application(storage-check
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/storage-check/main.c"
    LIBRARIES sunstone-a733-os-storage)
  add_sunstone_image(sunstone-a733-os-storage-check LIFETIME ${os_lifetime} APPLICATION storage-check)
elseif(SUNSTONE_APPLICATION STREQUAL "storage-fs-test")
  # Qualifies the SDK file API (include/sunstone_fs.h) on the card; write-capable like storage-write-test, so the runner needs
  # the coordinator's approval record for its bounds.
  if(NOT SUNSTONE_A733_OS_SD_WRITE)
    message(FATAL_ERROR "storage-fs-test needs -DSUNSTONE_A733_OS_SD_WRITE=ON")
  endif()
  add_sunstone_application(storage-fs
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/storage-fs-test/main.c"
            "${SUNSTONE_SOURCE_ROOT}/apps/storage-fs-test/qualify.c"
            "${SUNSTONE_SOURCE_ROOT}/drivers/storage/fat32_rw.c"
            "${SUNSTONE_SOURCE_ROOT}/drivers/storage/sunstone_fs.c"
    INCLUDE_DIRECTORIES "${SUNSTONE_SOURCE_ROOT}/apps/storage-fs-test")
  add_sunstone_image(sunstone-a733-os-storage-fs-test LIFETIME ${os_lifetime} APPLICATION storage-fs)
elseif(SUNSTONE_APPLICATION STREQUAL "latency-cost")
  include("${SUNSTONE_SOURCE_ROOT}/apps/latency-cost/cmake/application.cmake")
  add_sunstone_image(sunstone-a733-os-latency-cost LIFETIME ${os_lifetime} APPLICATION latency-cost)
  target_sources(sunstone-a733-os-latency-cost PRIVATE
    "${SUNSTONE_SOURCE_ROOT}/apps/latency-cost/switch.c" "${SUNSTONE_SOURCE_ROOT}/apps/latency-cost/irq.c")
  target_link_options(sunstone-a733-os-latency-cost PRIVATE
    -Wl,--wrap=vTaskSwitchContext -Wl,--wrap=vApplicationIRQHandler)
  if(SUNSTONE_LATENCY)
    set_property(SOURCE "${SUNSTONE_SOURCE_ROOT}/runtime/latency_irq.c"
      TARGET_DIRECTORY sunstone-a733-os-core APPEND PROPERTY COMPILE_DEFINITIONS
      __wrap_vApplicationIRQHandler=latency_cost_inner_irq)
    target_compile_definitions(sunstone-a733-os-latency-cost PRIVATE SUNSTONE_LATENCY=1)
  endif()
  set_source_files_properties("${SUNSTONE_SOURCE_ROOT}/apps/latency-cost/switch.c"
    "${SUNSTONE_SOURCE_ROOT}/apps/latency-cost/irq.c" PROPERTIES COMPILE_OPTIONS -mgeneral-regs-only)
elseif(SUNSTONE_APPLICATION MATCHES "^latency(-dma)?$")
  if(NOT SUNSTONE_LATENCY)
    message(FATAL_ERROR "The latency diagnostic requires SUNSTONE_LATENCY=ON")
  endif()
  if(SUNSTONE_APPLICATION STREQUAL "latency-dma" AND NOT SUNSTONE_A733_OS_DMA)
    message(FATAL_ERROR "The combined latency diagnostic requires SUNSTONE_A733_OS_DMA=ON")
  endif()
  include("${SUNSTONE_SOURCE_ROOT}/apps/latency/cmake/application.cmake")
  add_sunstone_image(sunstone-a733-os-${SUNSTONE_APPLICATION} LIFETIME ${os_lifetime} APPLICATION ${SUNSTONE_APPLICATION})
  if(SUNSTONE_LATENCY_NPU)
    # The NPU's interrupt (the route table in the image's manifest source), its owner tasks and the EL0 ring's producer
    # on CPU0, the service core, so that cores 1-7 keep only their wake tasks and streams (apps/os/npu.h).
    target_compile_definitions(sunstone-a733-os-core PRIVATE OS_NPU_CORE=0u)
    target_compile_definitions(sunstone-a733-os-${SUNSTONE_APPLICATION} PRIVATE OS_NPU_CORE=0u)
    if(TARGET sunstone-a733-os-npu)
      target_compile_definitions(sunstone-a733-os-npu PRIVATE OS_NPU_CORE=0u)
    endif()
  endif()
elseif(SUNSTONE_APPLICATION MATCHES "^(cpu-capacity|cpu-split)$")
  if(NOT SUNSTONE_A733_CPU_TOPOLOGY)
    message(FATAL_ERROR "CPU capacity observations require SUNSTONE_A733_CPU_TOPOLOGY=ON")
  endif()
  include("${SUNSTONE_SOURCE_ROOT}/apps/scheduler-capacity/cmake/application.cmake")
  add_sunstone_image(sunstone-a733-os-${SUNSTONE_APPLICATION} LIFETIME ${os_lifetime} APPLICATION ${SUNSTONE_APPLICATION})
elseif(SUNSTONE_APPLICATION STREQUAL "table-walks")
  add_sunstone_application(table-walks
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/table-walks/main.c"
      "${SUNSTONE_SOURCE_ROOT}/apps/table-walks/walk.S"
      "${SUNSTONE_SOURCE_ROOT}/platform/a733/cpu_pmu.c"
    INPUTS "${SUNSTONE_SOURCE_ROOT}/apps/table-walks/privilege.c"
    INCLUDE_DIRECTORIES "${SUNSTONE_SOURCE_ROOT}/apps/table-walks")
  # The exception-code walk (checks/irq-general-regs.py) counts the walk worker, a task entry whose address the
  # application takes, among the targets of indirect calls, so these sources keep the OS's general-register flag.
  target_compile_options(table-walks PRIVATE "$<$<COMPILE_LANGUAGE:C>:-mgeneral-regs-only>")
  add_sunstone_image(sunstone-a733-os-table-walks LIFETIME ${os_lifetime} APPLICATION table-walks)
  target_sources(sunstone-a733-os-table-walks PRIVATE "${SUNSTONE_SOURCE_ROOT}/apps/table-walks/privilege.c")
  target_link_options(sunstone-a733-os-table-walks PRIVATE -Wl,--wrap=os_application_task_privileged)
elseif(SUNSTONE_APPLICATION STREQUAL "dram-bandwidth")
  include("${SUNSTONE_SOURCE_ROOT}/apps/dram-bandwidth/cmake/application.cmake")
  add_sunstone_image(sunstone-a733-os-dram-bandwidth LIFETIME ${os_lifetime} APPLICATION dram-bandwidth)
elseif(SUNSTONE_APPLICATION STREQUAL "dram-scaling")
  include("${SUNSTONE_SOURCE_ROOT}/apps/dram-scaling/cmake/application.cmake")
  add_sunstone_image(sunstone-a733-os-dram-scaling LIFETIME ${os_lifetime} APPLICATION dram-scaling)
elseif(SUNSTONE_APPLICATION STREQUAL "dram-nsi")
  set(SUNSTONE_DRAM_NSI_MODE "read" CACHE STRING "read: only read the NSI words; write: also write boot0's values and repeat the study; study: no NSI write, one phase")
  include("${SUNSTONE_SOURCE_ROOT}/apps/dram-nsi/cmake/application.cmake")
  if(SUNSTONE_DRAM_NSI_MODE STREQUAL "write")
    target_compile_definitions(dram-nsi PRIVATE DN_WRITE=1)
  elseif(SUNSTONE_DRAM_NSI_MODE STREQUAL "read")
    target_compile_definitions(dram-nsi PRIVATE DN_PROBE_ONLY=1)
  elseif(NOT SUNSTONE_DRAM_NSI_MODE STREQUAL "study")
    message(FATAL_ERROR "SUNSTONE_DRAM_NSI_MODE is read, write or study")
  endif()
  add_sunstone_image(sunstone-a733-os-dram-nsi LIFETIME ${os_lifetime} APPLICATION dram-nsi)
elseif(SUNSTONE_APPLICATION STREQUAL "no-manifest")
  # No init hook: the application tests the default placement (apps/no-manifest/main.c).
  add_sunstone_application(no-manifest SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/no-manifest/main.c")
  add_sunstone_image(sunstone-a733-os-no-manifest LIFETIME ${os_lifetime} APPLICATION no-manifest)
elseif(SUNSTONE_APPLICATION STREQUAL "hw-facts")
  if(NOT SUNSTONE_A733_HW_FACTS OR NOT SUNSTONE_A733_CPU_TOPOLOGY)
    message(FATAL_ERROR "The hardware facts image requires SUNSTONE_A733_HW_FACTS=ON and SUNSTONE_A733_CPU_TOPOLOGY=ON")
  endif()
  add_sunstone_application(hw-facts
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/hw-facts/main.c")
  add_sunstone_image(sunstone-a733-os-hw-facts LIFETIME ${os_lifetime} APPLICATION hw-facts)
elseif(SUNSTONE_APPLICATION MATCHES "^queue-(add|gemm)$")
  add_sunstone_application(${SUNSTONE_APPLICATION}
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/${SUNSTONE_APPLICATION}/main.c"
    INCLUDE_DIRECTORIES "${SUNSTONE_SOURCE_ROOT}/apps/${SUNSTONE_APPLICATION}")
  if(SUNSTONE_APPLICATION STREQUAL "queue-gemm")
    option(SUNSTONE_GPU_GEMM_CONTROL "Use direct global loads for the GEMM control" OFF)
    if(SUNSTONE_GPU_GEMM_CONTROL)
      target_compile_definitions(queue-gemm PRIVATE SUNSTONE_GPU_GEMM_CONTROL=1)
    endif()
  endif()
  add_sunstone_image(sunstone-a733-os-${SUNSTONE_APPLICATION} LIFETIME ${os_lifetime} APPLICATION ${SUNSTONE_APPLICATION})
elseif(SUNSTONE_APPLICATION STREQUAL "gpu-fast")
  if(NOT SUNSTONE_A733_OS_GPU OR NOT SUNSTONE_GPU_FAST_TIMING)
    message(FATAL_ERROR "GPU benchmark requires the GPU and optional GPU timing")
  endif()
  add_sunstone_application(gpu-fast
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/gpu-fast/main.c")
  add_sunstone_image(sunstone-a733-os-gpu-fast LIFETIME ${os_lifetime} APPLICATION gpu-fast)
elseif(SUNSTONE_APPLICATION STREQUAL "gpu-throughput")
  if(NOT SUNSTONE_A733_OS_GPU)
    message(FATAL_ERROR "GPU compiler timing requires SUNSTONE_A733_OS_GPU=ON")
  endif()
  set(SUNSTONE_GPU_THROUGHPUT_PROGRAMS "" CACHE PATH "Directory with four compiled throughput programs")
  set(throughput_program_sources)
  foreach(variant fp32-baseline fp32-grouped integer-baseline integer-grouped)
    if(NOT EXISTS "${SUNSTONE_GPU_THROUGHPUT_PROGRAMS}/${variant}/program.h")
      message(FATAL_ERROR "Compile ${variant}/program.h for the GPU compiler timing application")
    endif()
    string(REPLACE "-" "_" symbol "${variant}")
    set(program_source "${CMAKE_CURRENT_BINARY_DIR}/gpu-throughput/${variant}.c")
    configure_file("${SUNSTONE_SOURCE_ROOT}/apps/gpu-throughput/program.c.in" "${program_source}" @ONLY)
    list(APPEND throughput_program_sources "${program_source}")
  endforeach()
  add_sunstone_application(gpu-throughput
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/gpu-throughput/main.c"
            ${throughput_program_sources}
    INCLUDE_DIRECTORIES "${SUNSTONE_GPU_THROUGHPUT_PROGRAMS}")
  add_sunstone_image(sunstone-a733-os-gpu-throughput LIFETIME ${os_lifetime} APPLICATION gpu-throughput)
elseif(SUNSTONE_APPLICATION STREQUAL "gpu-linear-replay")
  if(NOT SUNSTONE_A733_OS_GPU)
    message(FATAL_ERROR "GPU linear replay requires SUNSTONE_A733_OS_GPU=ON")
  endif()
  set(SUNSTONE_GPU_LINEAR_REPLAY_PROGRAMS "" CACHE PATH "Directory of compiled linear replay programs")
  option(SUNSTONE_GPU_LINEAR_REPLAY_LAYOUT "Compare exact packed, expanded, and forwarded operands" OFF)
  if(SUNSTONE_GPU_LINEAR_REPLAY_LAYOUT)
    set(linear_replay_variants tiled-indexed unpacked-moves unpacked-forwarded)
  else()
    set(linear_replay_variants control tiled-pristine tiled-overlay tiled-predicated tiled-indexed)
  endif()
  set(linear_replay_sources)
  foreach(variant IN LISTS linear_replay_variants)
    if(NOT EXISTS "${SUNSTONE_GPU_LINEAR_REPLAY_PROGRAMS}/${variant}/program.h")
      message(FATAL_ERROR "Compile ${variant}/program.h for the linear replay application")
    endif()
    string(REPLACE "-" "_" symbol "${variant}")
    set(program_source "${CMAKE_CURRENT_BINARY_DIR}/gpu-linear-replay/${variant}.c")
    configure_file("${SUNSTONE_SOURCE_ROOT}/apps/gpu-throughput/program.c.in" "${program_source}" @ONLY)
    list(APPEND linear_replay_sources "${program_source}")
  endforeach()
  add_sunstone_application(gpu-linear-replay
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/gpu-linear-replay/main.c" ${linear_replay_sources}
    INCLUDE_DIRECTORIES "${SUNSTONE_GPU_LINEAR_REPLAY_PROGRAMS}")
  if(SUNSTONE_GPU_LINEAR_REPLAY_LAYOUT)
    target_compile_definitions(gpu-linear-replay PRIVATE SUNSTONE_GPU_LINEAR_REPLAY_LAYOUT=1)
  endif()
  add_sunstone_image(sunstone-a733-os-gpu-linear-replay LIFETIME ${os_lifetime} APPLICATION gpu-linear-replay)
elseif(SUNSTONE_APPLICATION STREQUAL "gpu-layout-bench")
  if(NOT SUNSTONE_A733_OS_GPU)
    message(FATAL_ERROR "GPU layout benchmark requires SUNSTONE_A733_OS_GPU=ON")
  endif()
  set(SUNSTONE_GPU_LAYOUT_BENCH_PROGRAMS "" CACHE PATH "Directory of ten compiled GPU layout benchmark and probe programs")
  set(layout_bench_variants
    gemm-f32 gemm-i32-exact gemm-i8-f32-exact gemm-f16 gemm-f32-local
    conv2d-f32 conv2d-i32-exact conv2d-f16 bw-probe bw-probe-ld16)
  set(layout_bench_sources)
  foreach(variant IN LISTS layout_bench_variants)
    if(NOT EXISTS "${SUNSTONE_GPU_LAYOUT_BENCH_PROGRAMS}/${variant}/program.h")
      message(FATAL_ERROR "Compile ${variant}/program.h for the GPU layout benchmark application")
    endif()
    string(REPLACE "-" "_" symbol "${variant}")
    set(program_source "${CMAKE_CURRENT_BINARY_DIR}/gpu-layout-bench/${variant}.c")
    configure_file("${SUNSTONE_SOURCE_ROOT}/apps/gpu-throughput/program.c.in" "${program_source}" @ONLY)
    list(APPEND layout_bench_sources "${program_source}")
  endforeach()
  add_sunstone_application(gpu-layout-bench
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/gpu-layout-bench/main.c"
            "${SUNSTONE_SOURCE_ROOT}/sdk/gpu-layout/sunstone_gpu_layout.c"
            ${layout_bench_sources}
    INCLUDE_DIRECTORIES "${SUNSTONE_GPU_LAYOUT_BENCH_PROGRAMS}")
  add_sunstone_image(sunstone-a733-os-gpu-layout-bench LIFETIME ${os_lifetime} APPLICATION gpu-layout-bench)
elseif(SUNSTONE_APPLICATION STREQUAL "vulkan-replay")
  if(NOT SUNSTONE_GPU_RENDER)
    message(FATAL_ERROR "The Vulkan replay requires SUNSTONE_GPU_RENDER=ON")
  endif()
  add_sunstone_application(vulkan-replay
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/vulkan-replay/main.c")
  add_sunstone_image(sunstone-a733-os-vulkan-replay LIFETIME ${os_lifetime} APPLICATION vulkan-replay)
elseif(SUNSTONE_APPLICATION MATCHES "^vulkan-(cube|compute-transfer)$")
  if(NOT SUNSTONE_GPU_RENDER)
    message(FATAL_ERROR "${SUNSTONE_APPLICATION} requires SUNSTONE_GPU_RENDER=ON")
  endif()
  add_subdirectory("${SUNSTONE_SOURCE_ROOT}/sdk/mesa" "${CMAKE_BINARY_DIR}/mesa-sdk")
  add_subdirectory("${SUNSTONE_SOURCE_ROOT}/apps/${SUNSTONE_APPLICATION}" "${CMAKE_BINARY_DIR}/${SUNSTONE_APPLICATION}")
  add_sunstone_image(sunstone-a733-os-${SUNSTONE_APPLICATION} LIFETIME ${os_lifetime} APPLICATION ${SUNSTONE_APPLICATION})
elseif(SUNSTONE_APPLICATION STREQUAL "gpu-slc-coherence")
  if(NOT SUNSTONE_A733_OS_GPU)
    message(FATAL_ERROR "The SLC coherence probe requires SUNSTONE_A733_OS_GPU=ON")
  endif()
  target_compile_definitions(sunstone-a733-os-core PRIVATE SUNSTONE_GPU_SLC_COHERENCE=1)
  add_sunstone_application(gpu-slc-coherence
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/gpu-slc-coherence/main.c")
  add_sunstone_image(sunstone-a733-os-gpu-slc-coherence LIFETIME ${os_lifetime} APPLICATION gpu-slc-coherence)
elseif(SUNSTONE_APPLICATION STREQUAL "gpu-contexts")
  if(NOT SUNSTONE_A733_OS_GPU)
    message(FATAL_ERROR "The raw GPU context check requires SUNSTONE_A733_OS_GPU=ON")
  endif()
  add_sunstone_application(gpu-contexts SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/gpu-contexts/main.c")
  set(SUNSTONE_GPU_CONTEXTS_WRITEBACK_PROGRAM "" CACHE PATH "Directory of the raw cache publication program")
  if(SUNSTONE_GPU_CONTEXTS_WRITEBACK_PROGRAM)
    target_compile_definitions(gpu-contexts PRIVATE GPU_CONTEXTS_WRITEBACK=1)
    target_include_directories(gpu-contexts PRIVATE "${SUNSTONE_GPU_CONTEXTS_WRITEBACK_PROGRAM}")
    set_property(TARGET gpu-contexts APPEND PROPERTY SUNSTONE_APPLICATION_INPUTS
      "${SUNSTONE_GPU_CONTEXTS_WRITEBACK_PROGRAM}/program.h")
  endif()
  add_sunstone_image(sunstone-a733-os-gpu-contexts LIFETIME ${os_lifetime} APPLICATION gpu-contexts)
elseif(SUNSTONE_APPLICATION STREQUAL "gpu-lifecycle")
  if(NOT SUNSTONE_A733_OS_GPU)
    message(FATAL_ERROR "GPU lifecycle requires SUNSTONE_A733_OS_GPU=ON")
  endif()
  option(SUNSTONE_GPU_LIFECYCLE_PEER "Link the fixed sharing peer into the lifecycle image" ON)
  option(SUNSTONE_GPU_LIFECYCLE_FAIL_AFTER_SUBMIT "Fail the application after both GPU clients accept a job" OFF)
  if(SUNSTONE_GPU_LIFECYCLE_FAIL_AFTER_SUBMIT AND SUNSTONE_A733_OS_GPU_RECOVERY_TEST)
    message(FATAL_ERROR "GPU application failure injection requires normal compute completion")
  endif()
  if(NOT SUNSTONE_GPU_LIFECYCLE_PEER)
    message(FATAL_ERROR "GPU lifecycle qualification requires the fixed sharing peer")
  endif()
  set(os_lifecycle_sources "${SUNSTONE_SOURCE_ROOT}/apps/gpu-lifecycle/main.c")
  if(SUNSTONE_GPU_LIFECYCLE_PEER)
    list(APPEND os_lifecycle_sources
      "${SUNSTONE_SOURCE_ROOT}/apps/gpu-queue-peer/main.c")
  endif()
  add_sunstone_application(gpu-lifecycle
    SOURCES ${os_lifecycle_sources}
    INCLUDE_DIRECTORIES "${SUNSTONE_SOURCE_ROOT}/apps/gpu-lifecycle"
      "${SUNSTONE_SOURCE_ROOT}/apps/gpu-queue-peer")
  # The exception-code walk (checks/irq-general-regs.py) counts the peer's entry, which the owner table holds, among
  # the targets of indirect calls, so the peer keeps the OS's general-register flag.
  set_source_files_properties("${SUNSTONE_SOURCE_ROOT}/apps/gpu-queue-peer/main.c" PROPERTIES
    COMPILE_OPTIONS -mgeneral-regs-only)
  target_compile_definitions(gpu-lifecycle PRIVATE
    GPU_LIFECYCLE_PEER=$<BOOL:${SUNSTONE_GPU_LIFECYCLE_PEER}>
    GPU_LIFECYCLE_FAIL_AFTER_SUBMIT=$<BOOL:${SUNSTONE_GPU_LIFECYCLE_FAIL_AFTER_SUBMIT}>
    GPU_LIFECYCLE_RECOVERY=$<BOOL:${SUNSTONE_A733_OS_GPU_RECOVERY_TEST}>)
  add_sunstone_image(sunstone-a733-os-gpu-lifecycle LIFETIME ${os_lifetime} APPLICATION gpu-lifecycle)
elseif(SUNSTONE_APPLICATION MATCHES "^usb-(input|serial|camera)$")
  if(NOT SUNSTONE_A733_OS_USB_CLASSES)
    message(FATAL_ERROR "USB demos require SUNSTONE_A733_OS_USB_CLASSES=ON")
  endif()
  add_sunstone_application(${SUNSTONE_APPLICATION}
    SOURCES "${SUNSTONE_SOURCE_ROOT}/apps/${SUNSTONE_APPLICATION}/main.c")
  if(SUNSTONE_A733_OS_USB_JPEG)
    target_compile_definitions(${SUNSTONE_APPLICATION} PRIVATE SUNSTONE_A733_OS_USB_JPEG=1)
  endif()
  add_sunstone_image(sunstone-a733-os-${SUNSTONE_APPLICATION} LIFETIME ${os_lifetime} APPLICATION ${SUNSTONE_APPLICATION})
else()
  if(NOT DEFINED SUNSTONE_APPLICATION_${SUNSTONE_APPLICATION}_ROOT)
    message(FATAL_ERROR "Unknown SUNSTONE_APPLICATION: ${SUNSTONE_APPLICATION}")
  endif()
  include("${SUNSTONE_APPLICATION_${SUNSTONE_APPLICATION}_ROOT}/cmake/application.cmake")
  add_sunstone_image(sunstone-a733-os LIFETIME ${os_lifetime} APPLICATION ${SUNSTONE_APPLICATION})
endif()

target_sources(sunstone-a733-os-core PRIVATE "${SUNSTONE_SOURCE_ROOT}/runtime/npu_app.c")
