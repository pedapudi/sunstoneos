# SunstoneOS

SunstoneOS is a FreeRTOS-based embedded operating system for the Orange Pi
Zero 3W, a single-board computer built around the Allwinner A733 system on a
chip (SoC). A build links the kernel, device drivers and at most one
trusted C or C++ application into a single Executable and Linkable Format
(ELF) image. The application and kernel share one virtual address space, so
no hardware memory protection isolates them. Tasks can run across all eight
64-bit Arm (AArch64) cores, six efficiency Cortex-A55 cores and two
performance Cortex-A76 cores.

Physical boards have run eight-worker speech recognition, graphics processing
unit (GPU) compute and offscreen graphics, neural processing unit (NPU)
inference, USB camera capture, and a Wi-Fi Secure Shell (SSH) server. One
board has also booted autonomously from a microSD card slot. Those
demonstrations come from separate images and test fixtures. The
[subsystem index](docs/handoff.md#subsystem-status) links each result to its current limits
and the remaining work toward [full hardware support](docs/hardware.md).

[v0.1.0 developer checkpoint](docs/v0.1.md)

## Get started

1. [Set up the build](docs/build.md) and [build an image](docs/os-image.md)
   on a Linux host with Clang, LLD, CMake, and Python. Start with
   `hello-compute` (which computes the Adler-32 checksum of an input file) or
   `ssh-shell` (an interactive SSH shell with optional MicroPython). Both
   build without Mimus, the separate external speech-recognition application.
2. [Write an application](docs/application-guide.md) using FreeRTOS tasks and
   the `ss_*` operating system calls. The guide covers task placement,
   memory allocation, device access, completion, and the
   [C and C++ runtime](docs/runtime.md).
3. Run development images in RAM over USB using the
   [board runner](docs/board-runner.md), or prepare a standalone system by
   reading the [card installation and rollback guide](docs/boot-slots.md#install-update-and-rollback)
   before writing a microSD card. [Board setup](docs/designs/board-setup.md)
   covers Wi-Fi credentials, SSH login keys, local network discovery, and the
   USB diagnostic console.

## Develop and verify

- [Project goal](docs/goal.md) · [Work sequencing](docs/bringup-sequence.md) · [Open issues](https://github.com/pedapudi/sunstoneos/issues)
- [Engineering review for robotics and multimodal inference](docs/reviews/robotics-and-inference.md)
- [Mimus transcription](docs/mimus.md) · [Measured results](docs/status/mimus.md)
- [Sources and dependencies](docs/sources.md) · [Board wiring](docs/board-wiring.md) · [Boot path](docs/boot.md)
- [Validation policy](docs/validation.md) · [Evidence](docs/evidence.md) · [Landing changes](docs/landing.md)
