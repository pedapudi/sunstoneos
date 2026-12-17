# sunstoneos

sunstoneos is a FreeRTOS-based embedded operating system under development for
the Orange Pi Zero 3W. Its scope includes all onboard hardware, independently
of application requirements.

On the board, a FreeRTOS kernel check passes with timer preemption, queues and
floating-point context preservation. An EL3 monitor recovers from a forced EL1
stall and returns results through FEL. A native USB device channel passes
status, echo, log and recovery checks. All eight CPU cores have reached their
first FreeRTOS task on the board; sustained eight-core scheduling has passed
only in emulators.

An [integrated OS image](docs/os-image.md) composes generic OS services and
an optional external application. Optional builds add I2S microphone capture, the Wi-Fi
station and Bluetooth headset recognition; Wi-Fi and the headset share one
owner of the radio module. Nine variants build, and the resident ones are
entered by a stage-2 microSD loader. Every variant passes host models; no
board has run any of them. A CPU clock and voltage driver coupled to the thermal policy
exists, but no image grants a clock or voltage change. Persistent boot,
application qualification and complete hardware qualification remain
outstanding. Application recognition results are recorded separately in the
application evidence linked below.

- [Accepted goal](docs/goal.md)
- [Hardware inventory and qualification](docs/hardware.md)
- [Validation policy](docs/validation.md)
- [Current work and next actions](docs/handoff.md)
- [Integrated OS image](docs/os-image.md)
- [Reference sources](docs/sources.md)
- [Build and kernel check](docs/build.md)
- [Boot investigation and physical evidence](docs/boot.md)
- [Physical FreeRTOS and recovery check](docs/a733-kernel.md)
- [Native USB diagnostics](docs/usb.md)
- [C and C++ runtime](docs/runtime.md)
- [Local mimus transcription](docs/mimus.md) <!-- External application example. -->
- [Project issues](https://github.com/pedapudi/sunstoneos/issues)

Performance optimization follows complete hardware functionality.
