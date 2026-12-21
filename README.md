# SunstoneOS

SunstoneOS is a FreeRTOS-based embedded operating system for the Orange Pi
Zero 3W (Allwinner A733). An image links one trusted C or C++ application
with the OS. The application and kernel share an address space. Tasks can
use six Cortex-A55 and two Cortex-A76 cores.

The boards have run eight-worker speech recognition, GPU compute and
offscreen graphics, NPU inference, USB camera capture and a Wi-Fi SSH shell.
A microSD slot has booted autonomously on one board. These results come from
different images and fixtures. The [subsystem index](docs/handoff.md)
links each result to its limits and the work still needed for
[full hardware support](docs/hardware.md).

## Get started

1. [Set up the build](docs/build.md) and [build an image](docs/os-image.md).
   Start with `hello-compute` or `ssh-shell`. Both build without Mimus.
2. [Write an application](docs/application-guide.md). The guide covers tasks,
   memory, devices, completion and the [C and C++ runtime](docs/runtime.md).
3. For development, follow the [board runner](docs/board-runner.md).
   For a standalone system, read the [card installation and rollback guide](docs/boot-slots.md#install-update-and-rollback)
   before writing the card. [Board setup](docs/designs/board-setup.md) covers
   Wi-Fi, login keys, discovery and the USB console.

## Develop and verify

- [Project goal](docs/goal.md) · [Work sequencing](docs/bringup-sequence.md) · [Open issues](https://github.com/pedapudi/sunstoneos/issues)
- [Engineering review for robotics and multimodal inference](docs/reviews/robotics-and-inference.md)
- [Mimus transcription](docs/mimus.md) · [Measured results](docs/status/mimus.md)
- [Sources and dependencies](docs/sources.md) · [Board wiring](docs/board-wiring.md) · [Boot path](docs/boot.md)
- [Validation policy](docs/validation.md) · [Evidence](docs/evidence.md) · [Landing changes](docs/landing.md)
