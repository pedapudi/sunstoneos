# Reference sources

[sources.lock.json](../sources.lock.json) pins downloads by URL and SHA-256.
A lock entry can describe one source file, a manual or a complete library.
Use the component notices below for license terms and the
[firmware inventory](vendor-firmware/README.md) for binary dependencies.
The [hardware matrix](hardware.md) records what ran on the board.

## Pinned sources and manuals

| Source | Version or lock key and license | Purpose |
| --- | --- | --- |
| [Board kernel](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f) | `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` | Board wiring descriptions and Allwinner A733 driver references |
| [Board bootloader](https://github.com/orangepi-xunlong/u-boot-orangepi/tree/b791be842935b27268ae3d00e943a9075495f30a) | `board-uboot`, GPL-2.0 with per-file exceptions (`Licenses/README`) | Boot package and handoff reference. The separate `boot0` binary handles early board startup. |
| [FreeRTOS kernel](https://github.com/FreeRTOS/FreeRTOS-Kernel/tree/97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2) | `freertos`, MIT (`LICENSE.md`) | AArch64 interrupt port and [scheduler](designs/scheduler-partitioned.md) adapted from the Cortex-R82 port |
| [Newlib source release](https://sourceware.org/pub/newlib/newlib-4.5.0.20241231.tar.gz) | 4.5.0.20241231, mixed licenses (`COPYING.NEWLIB` and individual files) | C library built for [multicore use](smp-runtime.md) with per-task state and retargetable locks |
| [lwIP](https://codeload.github.com/lwip-tcpip/lwip/tar.gz/af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75) | `lwip`, 2.2.2 development, BSD-3-Clause | [IPv4 network stack](designs/network-stack.md) in the FreeRTOS network task |
| [MicroPython](https://codeload.github.com/micropython/micropython/tar.gz/refs/tags/v1.29.0) | v1.29.0, MIT | Interpreter, compiler, garbage collector and interactive shell on CPU0 |
| [FEL tools](https://github.com/linux-sunxi/sunxi-tools/tree/b92f4ed3115a520e3ec406697d268239e3f29488) | `sunxi-tools`, GPL-2.0-or-later (`README.md`, `LICENSE.md`) | Host USB recovery tool with [A733 patches](#local-compatibility-patches) |
| [TinyUSB](https://github.com/hathach/tinyusb/tree/d668b0abb7219b9ce324fa88d46604bb9e869973) | `tinyusb`, MIT (`LICENSE`) | USB device stack and sunxi MUSB controller driver adapted for the A733 |
| [ESP serial flasher](../apps/esp-flash/component.cmake) | `esp-serial-flasher` v2.1.0, Apache-2.0. The v1.3.0 stub is Apache-2.0 or MIT. | The board application sends the stub over USB serial. The attached ESP32-S3 runs it. |
| [TinyCrypt](../cmake/bluetooth.cmake) | `bluetooth-tinycrypt`, BSD-3-Clause | AES for Bluetooth pairing on the board |
| [Zephyr pairing](../drivers/bluetooth/security-source.json) | v4.2.1, Apache-2.0 | Adapted Bluetooth Classic pairing and RAM link-key policy in the FreeRTOS controller interface task |
| [BlueZ SBC](../drivers/bluetooth/msbc-source.json) | 2.0, LGPL-2.1-or-later | Bluetooth audio codec on the CPU. Preserve the source, notices and relinkable objects with the image. |
| [wpa_supplicant](radio-security.md#provenance-security-advisories-cmake-and-host-checks) | 2.12, BSD-3-Clause | Wi-Fi station authentication and key renewal in the native radio service |
| [A733 datasheet](https://dl.radxa.com/cubie/a7a/docs/hw/datasheet/A733_Datasheet_V0.93.pdf) | Version 0.93 | Hardware inventory and documented electrical and clock limits |
| [Board schematic and position drawing](https://drive.google.com/drive/folders/199S7SkbqVDjMpPT7tkcbBX6kmbfnz94r) | V1.2 | Physical recovery pads, connector routing, and component references |
| [Board user manual](https://drive.google.com/file/d/1R1MC9erKTztd87GvJ_UFE132x6KgPATe/view) | V1.0 | Recovery-pad photograph, power-on procedure, and advertised interfaces |
| [PowerVR](https://docs.mesa3d.org/drivers/powervr.html) | Documentation inspected 2026-10-16 | Open GPU driver architecture for PowerVR Rogue cores. Board software selects BVNC 36.56.104.183, which matches the board-read GPU identity ([GPU status](status/gpu.md)) |
| [Mesa](https://gitlab.freedesktop.org/mesa/mesa/-/tree/86c7176d2dd0065555521bf8c61f208bf53c75d6) | `gpu-compute-programs-mesa`, MIT (`docs/license.rst` and per-file SPDX tags) | Host [shader compiler](../tools/gpu-program-compile.py), [llvmpipe renderer](../tools/gpu-conformance.py) and [PowerVR driver on the DRM shim](../tools/gpu-vulkan.py). Optional [native Vulkan graphics](status/gpu.md) on the board. |
| [Etnaviv neural command sources](https://gitlab.freedesktop.org/mesa/mesa/-/tree/45b86c99242b3dbf8bdaec7d5f90084106338a63/src/gallium/drivers/etnaviv) | MIT. SHA-256 of `etnaviv_ml_nn.c` is `116d2d296a3d782e296d98e51e4b46fc9894a0040f94acadb83d228cab596f5c`, `etnaviv_ml_nn_v8.c` is `9b8410801ce8faef3d0a3bbd102f66e119be854af74f7c4d481b272ba9728471`. | Open source design reference for descriptors and coefficient coding. The toolkit uses its own A733 encoding. |
| [Etnaviv instruction fields](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/etnaviv/isa/etnaviv.xml) | MIT, public source. SHA-256 `b697fe0f60964ac7135502946fd458ce24953e88ec8ba8c0d1c2da9ef6e1bcd7`. Host reference for common ALU fields in the source-built shader encoder. The host and application use the C encoder without Mesa at runtime. |
| [Etnaviv tensor processor](https://gitlab.freedesktop.org/mesa/mesa/-/blob/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/gallium/drivers/etnaviv/etnaviv_ml_tp.c) | MIT. SHA-256 `632e456878ab0945592b1279182cebd3bad9e681e719627250620af70315c2c8` | FP21 layout reference for [activation tables](../tools/npu/npucc.c). |
| [Stream instruction header](https://github.com/VeriSilicon/TIM-VX/blob/702715d714277376d7ff466b7b72833ff57564c1/prebuilt-sdk/x86_64_linux/include/VX/vx_spinst.h) | MIT. SHA-256 `239aedee418bbb67507ae6df795821e1bfa1b60f21830311db8fa009a69a7c76` | Public operation definitions used to design [stream generation](../tools/npu/sp.c). None of these three references is linked on the host or board. |
| [TIM-VX matrix product](https://github.com/VeriSilicon/TIM-VX/blob/702715d714277376d7ff466b7b72833ff57564c1/src/tim/vx/internal/src/kernel/evis/matrixmul_evis.c#L555) | MIT. SHA-256 `c681750a183d05d707215943b4577ba5b6500d6b3fc1ed9870216400aa9cdab8` | Signed byte dot products in [integer shaders](../tools/npu/requantize.c). Also consulted the pinned VivanteIDE 5.11 `cmdtools/vsimulator/include/CL/cl_viv_vx_ext.h` (`d9223d3527347569162fabfefc08763c21a5941b5ebcd5f4d6b3f84f208967ed`). Neither dependency is linked. |
| [OpenSSL](https://github.com/openssl/openssl/releases/tag/openssl-3.5.9) | 3.5.9, Apache-2.0 | Minimal static `libcrypto` for [Wi-Fi security](radio-security.md#openssl-supplies-the-elliptic-curve-arithmetic) in images with WPA3 SAE |
| [Monocypher](https://monocypher.org/download/monocypher-4.0.2.tar.gz) | 4.0.2, BSD-2-Clause or CC0-1.0. SunstoneOS uses BSD-2-Clause. | X25519, Ed25519 with SHA-512, ChaCha20 and Poly1305 in the [SSH service](designs/ssh.md) |
| [libcrux ML-KEM-768](https://cdn.openbsd.org/pub/OpenBSD/OpenSSH/portable/openssh-10.2p1.tar.gz) | `libcrux_mlkem768_sha3.h` from OpenSSH 10.2p1 (archive SHA-256 `ccc42c0419937959263fa1dbd16dafc18c56b984c03562d2937ce56a60f798b2`), extracted by OpenSSH from libcrux revision `84c5d87b3092c59294345aa269ceefe0eb97cc35`, file SHA-256 `c567fa102ccf59ddda657b2bb328b73ff98d0071fcea382b3a997ae430ed7bf9`, MIT (parts MIT or Apache-2.0, SunstoneOS takes MIT) | Post-quantum ML-KEM-768 encapsulation for the SSH server's `mlkem768x25519-sha256` key exchange ([the SSH design](designs/ssh.md)), copied unchanged into `third_party/libcrux-mlkem768` with its license |
| [OV5640 driver](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/drivers/media/i2c/ov5640.c) | `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` | Camera sensor programming reference. Native control and complete register-image comparison are in [camera.md](camera.md) |
| [wireless-regdb](https://www.kernel.org/pub/software/network/wireless-regdb/wireless-regdb-2026.05.30.tar.xz) | 2026.05.30, ISC | Host tool `tools/regdomain_table.py` converts `regulatory.db` into the OS regulatory table |

## Source verification and cache layout

[`tools/fetch-sources.py`](../tools/fetch-sources.py) checks each archive
against the lock before extracting it. For example, run
`python3 tools/fetch-sources.py tinyusb` to fetch or reuse the pinned tree.
Keep the archive and active tree under `~/.cache/sunstoneos/sources/`.
The adjacent `.sha256` stamp identifies the archive. If it differs or is
missing, the tool moves the old tree to `<directory>.unverified-<pid>`.
Check that tree for local edits before discarding it.

Entries with a `files` map also pin individual inputs. To check one tree
without fetching or writing, run
`python3 tools/fetch-sources.py tinyusb --verify "$TINYUSB_DIR"`.
The [central build](../CMakeLists.txt) checks FreeRTOS and TinyUSB this way.
The [NPU compiler](npu-compiler.md#loading-and-running-the-compiler-container)
loads directly from its original ZIP.

The `board-dragonsecboot` entry pins the vendor boot-package packer as an
optional cross-check. `tools/prepare-microsd-boot.py` packs images with the
repository's own `tools/toc_package.py` by default and runs `dragonsecboot`
only when passed `--packer`. The script carries its own copy of the digest.
[The packaging guide](microsd-boot-package.md) describes the byte-level
comparison between the two packers.

## Image classifier references

The [optional translator](../tools/npu/import_tflite.py) reads public
FlatBuffers schema bindings on the host. These Apache-2.0 packages have
source available. The tested Python wheels were
[tflite 2.18.0](https://pypi.org/project/tflite/2.18.0/)
(`a49a4316530377c597bb272176c12d5d3c4453640118b068c93a8c3cc6c5c2c1`) and
[flatbuffers 26.12.11](https://pypi.org/project/flatbuffers/26.12.11/)
(`d66fbef33012bcb895eed8254f91ced8c3d5ef4ed6019ae3fe96195edd53e6b3`).

The [streaming and layout comparison](npu-conformance.md#streaming-and-layout)
used [TFLite Micro at 8d404de](https://github.com/zephyrproject-rtos/tflite-micro/tree/8d404de73acf7687831e16d88e86e4f73cfddf8e).
Under `tensorflow/lite/micro/`, use `models/{keyword_scrambled,person_detect}.tflite`,
`examples/micro_speech/models/micro_speech_quantized.tflite` and
`examples/mnist_lstm/trained_lstm.tflite`. MobileNet V2 is
`third_party/xtensa/examples/pytorch_to_tflite/mobilenet_v2_quantized_1x3x224x224.tflite`.

The local Mesa Teflon tests supplied the 224×224 UINT8 model files for
[MobileNet](npu-conformance.md#mobilenet) and [Inception](npu-conformance.md#inception).
SHA-256 covers the extracted
TFLite file. We used the distributed weights, with no claim that Mesa's
source license covers them. Keep the inputs and generated binaries local.
The host runs the conversions and simulators. Only the compiled graphs
and test vectors go to the board.

* [V1, 1.0](http://download.tensorflow.org/models/mobilenet_v1_2018_08_02/mobilenet_v1_1.0_224_quant.tgz)
  `1ef5ede54c9b41908ef433930133ef4261b0d87b2f8e07d6b3c98df978e7160b`.
* [V2, 1.0](https://storage.googleapis.com/mobilenet_v2/checkpoints/quantized_v2_224_100.tgz)
  `f08d447cde49b4e0446428aa921aff0a14ea589fa9c5817b31f83128e9a43c1d`.
* [Mesa Teflon test data](https://gitlab.freedesktop.org/mesa/mesa/-/tree/86c7176d2dd0065555521bf8c61f208bf53c75d6/src/gallium/targets/teflon/tests)
  `models/inception/inception_v1_224_quant.tflite`
  `ab998b9bdb1b28c3c69274c0d590b538f4c8aaf6814c5eb69da55d34f53e3415`.
* The same test tree supplied the [signed classifier](npu-conformance.md#signed-image-classifier)
  `models/vww4/vww4_128_128_INT8.tflite`
  `5e76364e80c45776b735563679d45f611cab7ce7fef2ec4e2db088afe009ccae`.
  The host comparison used [TFLite Runtime 2.14.0](https://pypi.org/project/tflite-runtime/2.14.0/).
  The [TensorFlow 2.14 kernels](https://github.com/tensorflow/tensorflow/tree/v2.14.0/tensorflow/lite/kernels)
  (Apache-2.0) define the rounding of byte activations, fused clamps and
  fixed-point scaling used by the [LiteRT importer](../tools/npu/import_tflite.py).
  The SHA-256 of `kernel_util.cc` is
  `11d5ecef1d403463f4fa3a456df02a01083bb25d298b4b104f6eb3656febcfd9`.
* The same tree supplied two [detectors](npu-conformance.md#object-detection),
  `models/ssdmobilenetv2/ssd_mobilenet_v2_coco_quant_postprocess.tflite`
  (`42fb3d70ffb7bb37dd518f730f7be784b831c2078f30c497d0019cc2e987fa26`)
  and `models/mobiledet/ssdlite_mobiledet_coco_qat_postprocess.tflite`
  (`90bb33a634e041914cc1819aa5df99818e6c396c4d2db952c0fd7a9cffc4724f`).
  The SDK environment supplied `skimage/data/chelsea.png`
  (`596aa1e7cb875eb79f437e310381d26b338a81c2da23439704a73c4651e8c4bb`).

Additional local Teflon inputs for [integer arithmetic](npu-conformance.md#integer-convolution),
detection and image layout checks follow. The digest covers each TFLite file.

| File | SHA-256 |
| --- | --- |
| `ds_cnn_l_quantized.tflite` | `fc40799238db5112dbf53c7fa23f5d7c197de83b0ff9de7f40ce0d8073306756` |
| `wav2letter_int8.tflite` | `81ed9280856ca6b2b3db3f822ec7375fd71f89b9c3c7903409d5e7857caf11a7` |
| `ad_large_int8.tflite` | `f1cd8dabc12adb91b89d936bdac3eb3ebff6770bf9b9c449cb800d08fcb160a8` |
| `yolox_nano_full_integer_quant.tflite` | `278e2e1840174c4d26ae102c2ffeeefa40182fcd32919618488cbe0c4457c8ce` |
| `efficientdet_tflite_lite0_int8_v1.tflite` | `33a3b622c7cac0762f96089353cd61495f3e993968d133af7871bfc2d5396704` |
| `ssd_mobilenet_v3_int8.tflite` | `673978b17406e6b204ea8a0f2dac814f8b31ec1e9ddf13caa17362359a616fd2` |
| `movenet_single_pose_lightning_ptq.tflite` | `cd7cc22fa946e5d146a7b98d496853e1923e22828d3972d579973f27f91bb105` |
| `movenet_single_pose_thunder_ptq.tflite` | `b72fed22707cd6fb94b5a248b9bddb9c062b9f445471b4fa263407cf6d222011` |

The [pose comparison](npu-conformance.md#pose-estimation) used the public-domain
[NASA portrait](https://flic.kr/p/r9qvLn) in scikit-image 0.26.0, `astronaut.png`
(`88431cd9653ccd539741b555fb0a46b61558b301d4110412b5bc28b5e3ea6cb5`).
The [detector comparison](npu-conformance.md#object-detection) used the eight
labeled training images in [COCO8](https://docs.ultralytics.com/datasets/detect/coco8/)
([archive](https://github.com/ultralytics/assets/releases/download/v0.0.0/coco8.zip)
`54c67fe9ef88313e021ec0e92b73c200167bb0a86633e8df8658d832cca828c9`).
The additional detector inputs came from the SDK's `skimage/data`.
Convert to RGB and resize to 320×320 with Pillow bilinear interpolation.
Alongside the same astronaut and Chelsea files, we used
`camera.png` (`b0793d2adda0fa6ae899c03989482bff9a42d3d5690fc7e3648f2795d730c23a`),
`coffee.png` (`cc02f8ca188b167c775a7101b5d767d1e71792cf762c33d6fa15a4599b5a8de7`)
and `rocket.jpg` (`c2dd0de7c538df8d111e479619b129464d0269d0ae5fd18ca91d33a7fdfea95c`).
The archive includes GPL-3.0 terms. Image licenses vary by photographer.
The images and annotations stay outside the repository.

The [document comparison](npu-conformance.md#document-layout) used the local
[PyMuPDF 2.3](https://pypi.org/project/PyMuPDF/2.3/) model
`layout/resources/onnx/table_grid_model_v4.onnx`
(`9c41b156c94cdba4a9b474b5d9aab74288f1460207645dac5a38368013d32fe4`).
The package offers AGPL-3.0 or a commercial license. No separate weight
license or training source was established. Keep the model local.

These host-only tools have public source. Digests identify the installed
package manifests (`RECORD`), including the per-file hashes.

| Package | Use | SHA-256 |
| --- | --- | --- |
| [ONNX 1.24.0](https://github.com/onnx/onnx), Apache-2.0 | Schemas, shape inference and reference cases | `eb334a37b69d1e34f15915009e31e82f1b727425a522ff512665b1466ed89c4d` |
| [ONNX Runtime 1.32.0](https://github.com/microsoft/onnxruntime), MIT | Independent CPU comparison | `d7ed1eb49d0c22e17dbdee99508736ed9fb7bef39b006acdf770de51cb0805d2` |
| [Pillow 12.1.1](https://github.com/python-pillow/Pillow), MIT-CMU | Resize the portrait and generate a table | `4fde1a995842626f1a6b70f741799a33cd4c30b2aa105079ae9566dfed2798a9` |

## Subsystem source provenance

- **Type-C Power Delivery (PD) and DisplayPort.** The
  [Type-C PD and DisplayPort adaptation](typec.md#bounded-pd-and-displayport-profile)
  uses source-available board Linux FUSB302/TCPM, PD definitions, and
  DisplayPort references at `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`. The
  combined native FreeRTOS adaptation is GPL-2.0-only, with pins and notices in
  [the source manifest](typec-pd-sources.json) and [license](typec-pd-GPL-2.0.txt).
- **Upstream Linux device tree.** The inspected upstream Linux Allwinner
  device-tree directory at `2f2f7eeef8b0a1a9b9ca998231419873ccae8d4e` contains
  no A733 entry. Upstream support is therefore tracked per component rather
  than assumed for the board.
- **Mimus speech recognizer.** The external mimus engine provides a portable
  C++ backend and deterministic host comparisons. Its board adapters handle
  thread identity, allocation, storage, scheduling, and hardware access. The
  local port revision is recorded in [apps/mimus/source.json](../apps/mimus/source.json),
  and `tools/prepare-mimus.py` records model provenance and body preservation
  in each input manifest.
- **Board wiring.** The [board wiring record](board-wiring.md) identifies the
  relevant schematic sheets and manual pages. Documented wiring is tracked
  separately from physical component population and board qualification.
- **DMA and memory coherence.** The [DMA reference record](dma.md) pins the
  inspected board-kernel driver hash and distinguishes data addressing from
  unresolved wider descriptor addressing. The [native DMA memory record](dma-memory.md)
  identifies the cache-maintenance and translation references used by the EL1
  adapter.
- **Security engines.** The [security-engine inventory](security-engines.md)
  identifies the pinned A733 Crypto Engine (CE) v5 kernel and U-Boot
  references. Native SHA-256 and AES execution runs from repository source. The
  CE owner loads no opaque CE firmware or Linux crypto library.
- **Video codecs.** The H.264 application adapts open-source Linux Cedrus
  control and uses pinned H6-CedarC source references, with licenses and hashes
  in its source manifest. A733 CedarC libraries provide instruction references
  on the host only and are never loaded into FreeRTOS. FFmpeg 8.0.1
  (`7:8.0.1-3ubuntu2`) supplies the open-source host pixel oracle for JPEG and
  video verification and is never linked into SunstoneOS.
- **CPU continuation and GIC-600.** The [CPU continuation driver](cpu-continue.md)
  follows the BSD-3-Clause Arm Trusted Firmware-A (TF-A) GIC-600 redistributor
  power protocol, pinned as `cpu-continue-gic600-power` in `sources.lock.json`.
  Repository source executes the bounded sequence without any runtime firmware
  blob. Eight-core startup, redistributor power-up, and coherent workloads are
  board-demonstrated in [CPU status](status/cpu.md).
- **Real-Time Clock (RTC).** The RTC driver (`drivers/rtc/a733_rtc.c`) adapts
  the pinned board kernel's GPL-2.0-or-later SoC RTC calendar and alarm
  operations and crystal-control sequences. Its [source manifest](../drivers/rtc/sources.json)
  records the exact inputs. Repository source runs under FreeRTOS with no RTC
  firmware blob or Linux runtime.
- **PCIe, SPI, PWM, and ADC.** The PCIe service (`apps/os/pcie.c`) uses the
  pinned board kernel and U-Boot as register and sequence references and runs
  repository controller and PHY source under FreeRTOS. The SPI driver
  (`drivers/spi/`) uses board-kernel and U-Boot references plus the AXP8191
  BLDO1 voltage table from pinned U-Boot. The [PWM driver](pwm.md) adapts
  pinned U-Boot PWM register semantics with GPL notices preserved. The
  [GPADC service](../apps/os/adc.c) uses the A733 manual and pinned U-Boot
  conversion flags, and [LRADC references](../drivers/adc/lradc-sources.json)
  record the retired low-resolution input references. None of these services
  loads a firmware blob.
- **NPU model format and runtime.** The [NPU reference record](npu.md) pins the
  VIPLite driver, AI SDK, and TIM-VX parser and records binary-analysis
  provenance. The [firmware manifest](vendor-firmware/sources.json) pins the
  LeNet binary and input for [host replay](npu-conformance.md#lenet).
  The SDK example includes no model source or identified redistribution license.
  Companion records cover [address relocation](nbg-relocation.md),
  [loader trace](nbg-loader-trace.md), [native container decoding](nbg-model.md),
  [native command assembly](nbg-assembly.md), [checksums](nbg-checksum.md),
  [descriptor compatibility](npu.md#descriptor-field-compatibility-is-a-research-result),
  [ring validation](nbg-rings.md), [host compiler provenance](npu-compiler.md),
  [directory layout](nbg-directory.md), [convolution loading](nbg-conv-loader.md),
  [NPU MMU tables](npu-mmu.md), [controller sequences](npu-controller.md),
  [generic-timer and cache helpers](npu-native.md), and the
  [NPU service](npu-service.md).
- **GPU firmware and host driver.** The [GPU firmware record](gpu.md) pins the
  board driver's BVNC (`36.56.104.183`), matching published MIPS firmware,
  source hashes, native staging, and runtime controls. The firmware and its
  license are pinned in `sources.lock.json` and `docs/vendor-firmware/sources.json`,
  and MIT notices on adapted driver source are preserved.
- **Boot ROM and boot0.** The board-specific `boot0` binary comes from
  `orangepi-xunlong/orangepi-build` at revision
  `a95129bf30ea11886cc35f08ebb3e69695a26656`. Its header specifies a
  245,760-byte image loaded at `0x47000`. Selected power, clock, interconnect,
  and DDR training routines execute through the [RAM wrapper](boot.md) on FEL
  boots, and autonomous microSD boots execute `boot0` behind the recovery gate
  ([card boot](designs/card-boot.md)). The forced-FEL ROM entry was first
  inspected in the [A733 ROM dump](https://github.com/smaeul/sunxi-blobs/blob/42aabf4f2c93158a0cd88a000f9af56ce024882a/sun60iw2p1/fixs-brom/blob.hex).
  The [physical ROM capture](watchdog.md) identifies a slightly different
  silicon revision on the attached board with matching forced-entry words and a
  relocated FEL dispatcher, so board recovery analysis uses the captured image.
  The [Cortex-A55 technical reference manual](https://documentation-service.arm.com/static/5e7e1405b471823cb9de57ae)
  documents the reset vector and execution-state controls.

## Binary dependencies and replacement order

The [firmware manifest](vendor-firmware/sources.json) records origin, hash,
acquisition method and consumers. The project tracks
[boot](https://github.com/pedapudi/sunstoneos/issues/1),
[platform](https://github.com/pedapudi/sunstoneos/issues/2),
[radio](https://github.com/pedapudi/sunstoneos/issues/5),
[GPU](https://github.com/pedapudi/sunstoneos/issues/8) and
[NPU](https://github.com/pedapudi/sunstoneos/issues/9) dependencies separately.
[Issue 11](https://github.com/pedapudi/sunstoneos/issues/11) tracks the
final-image dependency inventory and open documentation items.

| Dependency | Current use | Documentation and remaining gap |
| --- | --- | --- |
| CedarC runtime libraries | Host-only instruction references for JPEG register, table, and layout analysis. Never loaded by FreeRTOS | [Codec sources](video-codecs.md) pin the published package and library hashes. Source-availability and redistribution assessments remain open, and cached notices are preserved |
| Board boot0 | Selected power, clock, interconnect, and DDR-training routines execute during FEL RAM bring-up, and autonomous card boot runs boot0 behind the recovery gate | [Boot record](boot.md), [card boot](designs/card-boot.md), and `sources.lock.json` identify the exact binary, reviewed entry points, and board observations. A separate license assessment is not recorded |
| PowerVR firmware | Native GPU loader stages and runs the firmware on the GPU's internal MIPS processor for raw compute, recorded-frame replay, and offscreen Vulkan graphics | [GPU record](gpu.md) and [GPU status](status/gpu.md) pin hardware selection, firmware ABI, hash, license (`LICENSE.powervr`), and board results. Continuous display presentation and open-source firmware replacement remain open |
| AIC8800D80 firmware | Native SDIO loader uploads Wi-Fi code and Bluetooth data, patches, and configuration on the board. Wi-Fi association, IPv4/TCP/UDP traffic, and Bluetooth LE/Classic profiles run on the board | [Firmware record](radio-firmware.md) specifies revision selection, lengths, hashes, and protocol. [Radio provenance](radio.md) records unresolved redistribution terms, and [radio status](status/radio.md) tracks remaining WPA3 SAE and physical headset gaps |
| ACUITY/Vivante tools | Host x86-64 compiler and simulator container generates and inspects compiled NPU models. Never runs inside FreeRTOS | [Compiler record](npu-compiler.md) and `tools/npu-compiler.lock.json` retain package identities, versions, and license locations |
| NPU SDK binaries | Host-only analysis and isolated instruction comparisons establish model-loading behavior. Native C decoding and assembly run on the board | [NPU record](npu.md) and [NPU status](status/npu.md) identify the inspected libraries and board-verified profiles. General compatibility across untested operators and runtime transpose generation remain incomplete |

GPU and radio firmware images are embedded as immutable memory spans, so their
loaders require no runtime filesystem. Public availability of a binary artifact
establishes neither hardware compatibility nor redistribution rights.

SunstoneOS reuses open-source drivers and libraries by adapting their OS
interfaces to FreeRTOS. An open-source host driver and the firmware blob it
loads are evaluated independently for source availability and licensing.
Investigating open replacements for remaining opaque firmware waits until
complete hardware functionality and performance tuning are finished, retaining
working vendor binaries as comparison references. A source-available component
is replaced only for a demonstrated incompatibility or unmet requirement. The
native NPU compiler investigation is tracked in
[issue 12](https://github.com/pedapudi/sunstoneos/issues/12).

## Local compatibility patches

- **FreeRTOS patch.** Adds the missing `memset` declaration and uses 64-bit
  operands for AArch64 system-register reads. It applies only to the generated
  build copy of `port.c`, preserving the downloaded source and its MIT license
  notice.
- **FEL A733 SRAM patch.** Applies the `soc_info.c` change from
  [proposal 223](https://github.com/linux-sunxi/sunxi-tools/pull/223), head
  `5d996736a41f975245bd6a22d8d4c3cf044fb38a`.
- **FEL status-validation patch.** Applies [proposal 259](https://github.com/linux-sunxi/sunxi-tools/pull/259),
  head `a90b1b712800068c55e0519368b6a405e0073e9e`.
- **FEL execute-argument patch.** Fixes a command-line parser bug so `exe`
  consumes only its command and address, leaving following commands intact.
- **FEL bounded-receive patch.** Caps each USB receive at 512 KiB while
  preserving short-response boundaries, resolving full-speed timeout failures
  during large model readbacks ([application evidence](mimus.md)).

The four FEL patches retain `sunxi-tools`'s GPL licensing and touch separate
hunks. `tools/build-sunxi-fel.py` applies all four to produce the patched
`sunxi-fel` binary required by the `FEL_HASH` constants in
`tools/check-a733-smp.py` and related checks.

The EL3 monitor's interrupt grouping follows the
[Trusted Firmware-A interrupt controller API](https://trustedfirmware-a.readthedocs.io/en/latest/components/platform-interrupt-controller-API.html),
assigning Group 0 to EL3 and nonsecure Group 1 to EL1. The
[Arm GIC architecture specification](https://documentation-service.arm.com/static/67eaa4d098aa3c3b6eea7351)
defines the nonsecure priority view and system-register interface. The monitor
implementation is local repository code with board evidence in
[a733-kernel.md](a733-kernel.md).

The TinyUSB patches retain the downloaded source and MIT notices while adding
A733 register and clock definitions, AArch64 register widths, task polling,
control-transfer completion handling, and zero-length IN submission. Clock and
PHY setup follows the pinned board bootloader's `clock_sun60iw2.c`,
`board_sun60iw2.c`, and USB register definitions. [USB implementation and evidence](usb.md)
distinguishes tested modes from open controller modes.

The optional [C++ runtime](runtime.md) uses static libraries and headers from
the [AArch64 bare-metal distribution](https://developer.arm.com/-/media/Files/downloads/gnu/14.3.rel1/binrel/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf.tar.xz),
release `14.3.rel1`, whose SHA-256 matches the publisher's companion checksum
and is pinned in `sources.lock.json`. Project sources still compile with Clang
21. Downloaded toolchain files stay outside tracked source and retain their
library license notices and GCC runtime library exception.
