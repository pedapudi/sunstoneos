# Resident CPU and accelerator performance service

Status: **implemented**; **host-tested** in the recorded resident OS with eight recognition workers, admitted Cortex-A76 cores, GPU and ShuffleNet model 3. The performance service defaults to HIGH. Physical cold boot, live operating-point transitions and recovery are **open**. Host results are in [the records](../evidence/resident-performance.jsonl).

## Reuse of the resident owners and command path

The thermal task runs `os_cpu_clock_step` and `os_perf_step`; USB0 operation 8 publishes requests and copies the 192-byte report ([performance-modes.md](performance-modes.md)). `apps/os/cpu.c` selects the performance boot sequence instead of the startup-only CPU requests, and recognition waits for `os_cpu_clock_ready`. The service defaults to HIGH; an explicit LOW selects the vendor low points. No task or service queue is required.

The performance service runs on a chip whose speed bin has an entry in the mode table (`os_cpu_perf_modes`). The NPU application bounds its finite work at 60 seconds; its stopped provider accepts fresh command deadlines after that work ends and retains the ownership needed to serve those commands until the OS stops.

## Finite work and stopped provider operations

The application keeps its work deadline, startup and normal-restart deadline, thermal stop bound and immutable completion report. Local stop retains the NPU row, clock, rail, PCK and memory ownership until the OS stops; those tokens do not expire when the application's work ends.

The startup provider exposes the stopped-retune entry `a733_npu_startup_retune_until(startup, mhz, deadline_us)`. The older retune entry is a wrapper that uses the original startup deadline. The `_until` entry uses a command-local deadline throughout its time, lock and completion checks; it never changes the original configuration or extends an in-flight command. The register sequence is five PLL writes and a bounded lock observation.

The caller must be the bound bootstrap task in STOPPED with the register window closed. Before even a same-rate success, the provider verifies fresh monotonic time, retained clock, rail and PCK tokens, the registered domain-4 row and the stopped hardware state. It preserves `last_now` across operations. Expired or invalid commands refuse before writes. Lost ownership or uncertainty after a write retains the provider and fails the board. The entry permits no restart, new inference, resource release or fault recovery.

The thermal owner passes the engine's absolute RATE deadline through `os_npu_perf_retune`. The deadline is published before the request's release store and consumed after its acquire load. The request stays occupied until the matching answer is published, so the producer cannot overwrite the deadline during execution; there is one producer and at most one outstanding command. The bootstrap checks board liveness, live stopped proof and the fixed deadline before invoking the provider. An engine timeout fails the board and cannot authorize another command.

## Operating points and thermal precedence

The CPU clock owner admits operating points (both clusters up to the speed bin's top points, `a733_cpu_clock_top`), not a number of transitions: a change costs a PLL relock and a rail ramp, not an approval. The OS switches modes and restores thermal lowerings for as long as it runs. Thermal lowering of owned CPU points is always available, and a restore returns the point the cooling lowered once the readings are NORMAL again.

The thermal owner admits switches only with fresh NORMAL readings. THROTTLE cancels the remaining plan after the outstanding bounded owner action resolves; CRITICAL stops the OS. GPU thermal handling stays with the GPU owner. No automatic rollback writes follow an uncertain failure. An NPU retune keeps its module gated and resets asserted throughout.

USB switches require the current boot's epoch (`os_boot()`), so an old command cannot authorize writes after a reboot. The thermal service's heartbeat covers performance-owner progress; its fixed transition deadlines detect a stalled NPU bootstrap even after the finite client's normal completion exempts that client from heartbeat requirements. An uncertain transition publishes failure, calls `board_fail` through the thermal owner, stops watchdog renewal and retains resources for qualified cold recovery. Idle service operation needs no artificial NPU heartbeat.

## Qualified figures

All figures are host or modeled-native results (record `resident-performance-host-validation`).

| Figure | Value |
| --- | --- |
| Resident image growth over the fixed-point CPU/GPU/NPU image | 28,512 CODE bytes, 1,536 BSS bytes |
| CODE free within the 2 MiB mapping | 732,848 bytes |
| Device pool headroom before the uncached pool | 888,832 bytes |
| Reused monitor | 32,456 bytes of 32 KiB |
| Modeled 852-to-492 MHz retune after 70 s | 5 writes, 65 register reads, 11 clock reads, 236 µs |
| Same-rate success | 0 writes, 7 register reads, 5 clock reads |
| Cases | 13 provider, 21 producer authority/admission, 6 native |

No task, stack, heap allocation or model copy is added, and inference and idle ticks incur no new retune work. No host check covers the OS mailbox path.

## Open work

1. Physical runtime switching, thermal recovery and cold retirement.
