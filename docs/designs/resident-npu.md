# Resident OS NPU application and card assets

Status: **host-tested**; the NPU runs in the OS from FEL (resident soak, 1797184389530580263-b2e185c4); a card boot of an NPU application has no board run yet (open).

The OS can run an NPU application alongside CPU recognition. Every image links
the NPU service, which starts when the application calls `ss_npu_open`
([app-abi.md](app-abi.md)). The NPU application runs one selected graph for one
to eight jobs, publishes its result, completes local stop and suspends. Mimus recognition continues on the CPU. This application does not
accelerate Mimus operations.

The implementation uses the existing NPU startup, interrupt, service and runtime
providers in [npu.c](../../apps/os/npu.c). It adds no resident restart loop or
second asset loader. [The startup contract](../npu-startup.md) describes normal
local stop, retained power ownership and the separate restart consumer.

## Deadlines and thermal ownership

The NPU's work has no end of its own: the OS runs until it is stopped, and its
deadline is `OS_NO_DEADLINE_US` (UINT64_MAX/24 microseconds) until a stop sets
one (`apps/os/os.h`). The OS continues after the NPU application completes. The NPU service has a five-second
health window, which covers the existing request's two-second send and
two-second collection limits. The application reports health before requests
and during OPEN and local-stop waits. Each report checks the absolute work
deadline independently of bootstrap progress. Expiry calls `board_fail`,
retains resources and stops watchdog renewal.

The application publishes completion once. The supervisor exempts its suspended
client only when the published report has `finished=1`, `stopped=1` and
`retained=0`. A retained failure or an unpublished stopped flag cannot provide
that exemption. Existing atomic fault, pending-IRQ and IRQ-stop state must
also continue to prove the NPU stopped. A late IRQ revokes the exemption, and
the unchanged five-second health window then stops watchdog renewal. The
published result remains immutable. After normal CLOSE, the runtime worker can continue its
counter reads and CPU bookkeeping; those operations do not access NPU MMIO
through the closed startup window.

The existing OS thermal owner grants work only while all five channels have
fresh NORMAL readings. Hot or stale readings cause the existing terminal STOP
with at most five seconds to drain; CRITICAL fails the board lifetime. There is
no independent NPU thermal policy or voltage owner. Startup selects the vendor
852 MHz point at 800 mV for supported SID codes `0x12`, `0x04` and `0x05`.
Unsupported bins cannot use this fixed-voltage top-point policy.

Each request keeps its existing deadline sample and adds one resident heartbeat
counter read and atomic store. Each 25 ms OPEN or stopped wait adds one
deadline sample and one heartbeat, at most 40 reports per second while waiting.
The health table adds one eight-byte timestamp and one 16-byte service
descriptor; each supervisor pass checks the published result and existing
atomic stopped, fault and IRQ state, with up to six acquire loads in the
stopped predicate.
This integration adds
no per-inference model hashes, address translations or allocations.

## Card boot

A card boot runs the NPU application exactly as a FEL run does. The slot holds
only the image ([boot slots](../boot-slots.md)); the graph pack and its input
vectors are files under `/input/` on the card's FAT32 partition, as they are on
the bench volume. The application reads them into memory from the ledger, and
`ss_npu_open` takes the NPU's tables and buffers from the ledger at the open
(`apps/os/npu.c`). Nothing of the NPU is a slot extent.

The NPU's cold entry is its FEL entry. Nothing on the card path is specific to
the NPU:

- The OS's NPU startup refuses unless the SRAM route, the NPU resets and
  PLL_NPU are as a reset or a local stop left them
  ([a733_npu_startup.c](../../drivers/npu/a733_npu_startup.c)), at every
  entry.
- Stage 2 samples every DMA-capable master, the NPU among them, before it
  reads the card ([admission.c](../../boot/a733/stage2/admission.c)
  `a733_stage2_remote_writers_excluded`; [remote writers](../remote-writers.md)).
  This is the exclusion of remote writers at a cold entry.
- PLL_NPU next to the raised CPU and DRAM PLLs is the same OS code on both
  paths. FEL runs cover it: NPU 852 MHz at 800 mV with CPU-L 1794 MHz,
  CPU-B 2002 MHz and DRAM 2040 MHz (`docs/evidence/npu.jsonl`,
  1794505489803680032-17215a28), and the 150 s resident NPU soak
  (1797184389530580263-b2e185c4).
- A watchdog reset during a card boot returns to FEL through the gate's warm
  path, and the next cold entry is a power-up or a boot-once request, which
  both checks above re-examine. Whether a watchdog reset with NPU jobs in
  flight leaves the SRAM route or the NPU in a state those checks refuse is a
  FEL recovery question ([npu-sram-route.md](npu-sram-route.md)); it is not
  answered here.

## Evidence and limits

The 2026-10-26 build records in [resident-npu.jsonl](../evidence/resident-npu.jsonl)
describe an earlier design that linked the model into the image
(`.data.os_npu_assets`) with a fixed pool; the NPU applications now read the
graph pack from a file.

Open work: a card boot of an NPU application on the board, and the
watchdog-reset question above.
