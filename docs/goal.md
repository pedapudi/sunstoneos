Build SunstoneOS into a complete, practical FreeRTOS-based OS for the Orange Pi Zero 3W/A733, support all usable onboard hardware, and run ~/git/mimus natively. Proceed autonomously through implementation, physical integration, qualification and subsequent performance optimization.

Work in ~/git/sunstoneos-worktrees/main. Read AGENTS.md, docs/goal.md, docs/handoff.md and docs/hardware.md before continuing. Preserve existing work and reuse valid evidence.

1. Prioritize working hardware

Complete native device paths before adding infrastructure or expanding software-only demonstrations. Each path must include initialization, resource ownership, application access, successful operations, interrupts where applicable, and appropriate failure handling.

Support all CPU cores, memory, interrupts, clocks, resets, power, DMA, storage, exposed buses, USB, Wi-Fi, Bluetooth, audio, camera and display interfaces, GPU, NPU, codecs, PCIe, timers, watchdogs, thermal management, security engines and other usable onboard functions. Application requirements do not narrow hardware coverage.

FreeRTOS must be the runtime OS. Linux may supply driver source and development references but must not be a runtime dependency.

2. Finish multicore bring-up

Multicore diagnosis, implementation and review may be delegated like any other work. The coordinator runs every board test.

Reuse the historical physical evidence for all eight cores reaching their first FreeRTOS task and shutting down with their state restored. Later startup failures remain unresolved; that earlier success does not establish current robustness. Qualify FreeRTOS scheduling under load on all eight cores, cache coherence between them, per-core interrupt delivery and admission of the two Cortex-A76 cores.

Prioritize CPU, GPU and NPU robustness, including their power and thermal management. Establish repeated startup and operation, bounded fault handling, safe quiescence and the supported power transitions. Qualify thermal throttling and critical-temperature protection, including representative concurrent workloads, before claiming these processors fully functional.

Do not repeat a failed launch without a concrete correction or a narrower diagnostic justified by new evidence.

3. Use both boards and parallel development efficiently

Keep independent identities, permissions, locks, queues and evidence for the boards on USB ports 3-1 and 3-3. Follow the card-specific preservation rules in section 4. Qualify the second board’s DDR, platform state and recovery independently.

Use the original board for direct multicore work and the second for eligible independent hardware integration. The primary agent coordinates physical access. Subagents develop without hardware access and submit frozen artifacts for queued testing.

Use implementation workers for device paths and a separate focused reviewer for substantive correctness risks. Run independent complete device workstreams concurrently when they can advance without conflicting edits or integration bottlenecks. Integrate completed work promptly and reassign useful work instead of leaving workers idle unnecessarily.

4. Preserve recovery and storage

Start with supervised RAM-only execution and reviewed return procedures. Stop device communication after the first transport failure; preserve evidence and require explicit recovery before reuse.

Watchdog-reset tests are allowed and in use through the host-armed watchdog and retained RTC breadcrumbs described in [the watchdog mechanism](watchdog.md). A watchdog return is a failed run; DRAM initialization through the documented restore or full training, and independent PMIC rail checks, are required before reuse. Do not make USB power automation a prerequisite for unrelated work. Keep the failed UFS probe disabled until its failure and recovery are resolved.

Write paths may be implemented and host-checked at any time. The OS image writes a card only inside the card's FAT32 partition and through the explicit boot-slot update (`include/a733_storage_fence.h`, `apps/os/sd_owner.c`). Physical writes depend on the target:

- Keep a verified host backup of a microSD card before writing unless the owner has explicitly released that card for erasure. The replacement on 3-1 is released for SunstoneOS. That decision follows the card identity, not the port.
- On released media, capture only the [sectors needed for boot recovery](boot-slots.md#owner-released-scratch-cards). Use the approved first-stage writer and keep FEL recovery and slot fallback. Confine ordinary data writes to the designated partition on every card.
- An NVMe device: permitted only on a device the user designates as scratch storage.

5. Run the existing mimus application

Preserve its model, weights, transcription, punctuation and formatting requirements. Establish reference parity before acceleration; do not substitute a smaller model to meet performance targets.

Use recorded 16 kHz mono audio and paced replay while no microphone is attached. Implement I2S microphone and Bluetooth headset input.

Support OV5640 first. Keep DSI panel configuration separate until a panel is selected. Record accessory-dependent qualification blockers and continue independent work.

6. Keep the system minimal

Prefer fixed configuration, existing services and suitable open-source implementations. Add abstractions only for concrete consumers or demonstrated correctness requirements.

Design for the hardware's performance from the start. Each change follows docs/performance-architecture.md: a short design with measurable budgets, review for over-engineering, hardware use and correctness before implementation, and before-and-after measurement that blocks unexplained regressions. Prefer interrupts and completion queues to tick polling, single-copy data paths, the weakest correct barrier and verification once at admission rather than on every operation. Benchmarking against the recognition target still follows section 8.

Document third-party source, firmware and tool dependencies, their licenses, provenance and execution locations. Opaque dependencies are temporarily acceptable. Defer their replacement and the native NPU development toolkit until hardware functionality and performance tuning are complete. Do not rewrite adequate open-source dependencies merely to make them repository-native.

7. Validate the engineering claim

Choose experiments that distinguish plausible explanations and test the intended behavior. Independent implementations, clean builds, repeated trials and system tests can all supply necessary evidence.

Preserve valid results and diagnose recurring fixture failures at their source. Let the [landing tool](landing.md#integration-evidence) determine which integration checks the combined change still needs.

8. Optimize after hardware functionality

After required hardware functions work, achieve complete warm mimus recognition within 0.05 times audio duration. Investigate 0.01 times as a bounded stretch target.

Measure PCM-to-formatted-transcription time, including preprocessing, inference, decoding, punctuation, transfers and synchronization. Report loading and live end-of-speech latency separately. Evaluate CPU, GPU and NPU execution while preserving model integrity and accuracy.

9. Track progress and continue autonomously

Keep GitHub issues, the hardware matrix and handoff current. Distinguish implemented, software-tested, physically working and qualified.

Use the writing skill. Never add vendor attribution tags, generated-by notices or assistant co-author tags; preserve required legal notices.

Local commits, issue updates and merges into `main` are authorized. The coordinator pushes `main` to `origin` under the push rule in AGENTS.md.

Continue across intermediate milestones while useful authorized work remains. Ask only for necessary physical actions, genuinely blocking information or actions outside scope. Report usage-limit interruptions explicitly, and resume when the limit resets.

Completion requires reproducible bootable images, recovery and update procedures, native mimus, physical qualification of every required hardware function, representative concurrent workloads and the 0.05-times recognition target. Missing accessories and documented limitations remain outstanding requirements.
