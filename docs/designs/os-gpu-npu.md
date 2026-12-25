# Concurrent GPU and NPU services in the OS

**Status** — Shared-provider coordination and identity guards are active in
the integrated OS image (`apps/os/gpu.c`, `apps/os/os.h`,
`include/a733_board.h`). Physical boards have run concurrent graphics
processing unit (GPU) and neural processing unit (NPU) workloads through
the current OS queues ([concurrent accelerators](concurrent-accel.md)).
The earlier combined ShuffleNetV2 plus eight-worker Mimus profile recorded
in `os-gpu-npu-software` passed host verification and was not run as a
standalone board image. Cross-PLL disturbance and full combined fault
recovery remain open.

In both the integrated OS and the earlier combined profile, the GPU runs at
1,008 MHz and 960 mV and the NPU at 852 MHz and 800 mV on supported speed
bins. [Eight-worker GPU recognition](gpu-eight-workers.md) supplies worker
admission and joined CPU readout.

## Integration requirements

| Requirement | Implementation |
| --- | --- |
| Combined build and image admission | CMake and the link checker admit concurrent GPU and NPU services while keeping unrelated device exclusions intact |
| Distinct accelerator identities | Compile-time assertions in [apps/os/gpu.c](../../apps/os/gpu.c) verify that `A733_BOARD_NPU_OWNER` differs from the GPU firmware owner `0x4f53475055464d31` and GPU session owner `0x4f534731`, and that `A733_BOARD_NPU_PCK_CLIENT` (1) differs from GPU PCK client `OS_GPU_CLIENT` (7) |
| Model asset placement | Current OS images load NPU graphs dynamically via `ss_npu_open()` and `ss_npu_register_graph()`. In the archived `os-gpu-npu-software` profile, generated static NPU payloads lived in `.data.os_npu_assets` |

The identity guards are `_Static_assert` checks over `include/a733_board.h`
requiring no extra queue protocol or memory-manager abstraction.

## Providers and clock transitions

Both accelerators borrow the shared platform handles `providers.shared` and
`providers.domains`. [NPU startup](../../drivers/npu/a733_npu_startup.c)
acquires Power Control Kit 600 (PCK600) client 1 through
`a733_gpu_resources_acquire()`, and [the GPU](../../apps/os/gpu.c) uses
client 7 on the same manager, sharing stable oscillator and PCK leases. The
NPU also takes a stable `PLL_PERI0` lease for its bus fabric, while the
GPU's local lease owns `PLL_GPU0` and excludes `PLL_PERI0`, so both leases
coexist cleanly under distinct client IDs.

The NPU owns `PLL_NPU` and local NPU clocks, holds `DCDC2` at 800 mV, and
registers power-domain row 4. The GPU owns its local clock, reset, and
`CORE6`, programs `DCDC4` to 960 mV through the power management integrated
circuit (PMIC) owner, and registers power-domain row 5. The
[power-domain owner](../../drivers/power/a733_power_domains.c) manages both
rows while its rail and register locks serialize shared accesses. The CPU
clock owner keeps its own phase-locked loop (PLL) and rail owners, so no
driver writes another driver's supply or power domain.

Register locks do not serialize whole PLL lock ramps or prove analog
electrical independence. [The NPU PLL audit](../npu-pll.md#enabling-the-pll-while-dram-runs)
tracks the A733 manual's cross-PLL disturbance warning across two
unmeasured cases, enabling `PLL_NPU` while GPU, CPU, and DDR clocks run,
and starting or stopping `PLL_GPU0` while `PLL_NPU` stays active.

NPU availability does not wait for GPU open, and both queues start and run
independently. A short NPU job finishing before GPU work begins is valid
and makes no claim of simultaneous hardware overlap.

## Memory and scheduling

In the integrated OS image (`apps/os/image-tables.c`), GPU interrupt
INTID 95 routes to the service core (`A733_SMP_SERVICE_CORE`, core 0), NPU
interrupt INTID 97 routes to `OS_NPU_CORE` (normally core 1), thermal
INTID 71 routes to core 0, and both device interrupts use GIC priority
`0xd8`. Buffers come from the unified memory ledger (`ss_memory_acquire()`
and `ss_npu_open()`).

In the archived October 2026 `os-gpu-npu-software` profile recorded below,
executable code occupied `0x41000000..0x41200000`, ShuffleNetV2's
964,224-byte model, 150,528-byte input, and 2-byte reference sat in
execute-never (XN) initialized RAM from `0x41200000` (64-byte aligned,
writable at CPU level under trusted ownership), and `.bss`, heap, and the
2 MiB write-back pool ended before the non-cacheable pool at
`0x41c00000..0x41e00000`. That profile placed Mimus models at `0x44000000`
and `0x44800000`, recorded audio at `0x45000000`, GPU arena at
`0x46000000..0x46c00000`, CPU read-only GPU output at
`0x46c00000..0x47000000`, and the NPU DMA32 pool at
`0x47400000..0x47c00000`, with recognition owner and GPU service/IRQ95 on
core 6, a worker on core 7, six A55 workers at priority 2, and NPU
bootstrap, service, client, and IRQ97 on core 1.

## Thermal and failure

The thermal owner is the sole temperature sampler and CPU clock owner.
Fresh readings on all five channels admit NPU work at `NORMAL` and
`THROTTLE` (applications read the hint via `ss_throttled()`), while stale
readings request a terminal local NPU stop within 5 s. On `THROTTLE`, GPU
recognition closes a healthy session between completed calls and reopens
its retained backing once `NORMAL` returns. A `CRITICAL` reading or an
uncertain failure on either accepted accelerator ends the board run, while
an unaccepted GPU open refusal preserves CPU fallback. Local NPU completion
retains its stopped resources without being released by GPU close.

At OS shutdown, both accelerators retire before board reset whenever both
were started. [checks/accelerator-shared-owner.py](../../checks/accelerator-shared-owner.py)
races GPU retirement (power-off followed by lease release) against NPU
retirement (in-flight job followed by local stop) in both thread orders on
the host. Throughout the NPU job, the PCK clock gate, NPU AHB and MBUS
master gates, `PLL_NPU`, domain-4 row, and NPU PCK lease remain intact.
After both retire, shared gate words and PMIC selectors match expectations,
the NPU retains its tokens, and the GPU lease is released. Physical board
retirement of both devices under active DMA in one shutdown remains to be
qualified.

## Qualified figures

Figures from the host-checked combined profile record `os-gpu-npu-software`
in [os-gpu-npu.jsonl](../evidence/os-gpu-npu.jsonl). Nominal fixture
records assert physical fields only to exercise admission, are
nondeployable, and supply no physical board authority.

| Figure | Value | Record |
| --- | --- | --- |
| Combined native image sections | 1,138,848 B code, 194,057 B CODE read-only, write-back pool ending at `0x41b27000` with 888,832 B remaining | `os-gpu-npu-software` |
| Growth over the eight-worker GPU plus CPU image | executable +76,800 B, read-only +1,888 B, writable +1,254,144 B | `os-gpu-npu-software` |
| Host checks, CPU TOP grant checks, linked GPU startup guard checks | 14, 2, 4 | `os-gpu-npu-software` |
| Shared-provider check | 7 service steps, 145 Power Policy Unit (PPU) reads, 13 PPU writes, 180 PMIC bus writes | `os-gpu-npu-software` |

## Open work

1. Qualify combined shutdown retirement of both GPU and NPU under active
   DMA on a physical board.
2. Measure cross-PLL electrical and timing behavior alongside sustained
   thermal transitions, because the shared clock hazard currently rests on
   the datasheet warning rather than board measurements.
