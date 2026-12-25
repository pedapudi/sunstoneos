# Eight inference workers in the OS image

**Status** — Implemented and board-measured through the [external Mimus application](../mimus.md). This design defines how eight Mimus CPU inference workers ([mimus-eight-workers.md](mimus-eight-workers.md)) share all eight A733 cores with OS device services without starving higher-priority kernel owners. Since the original software-only admission milestone (`mimus-os-eight-workers-software`), Mimus moved onto the unified [application kit](app-abi.md) using `mimus_main` and `/input/` files, calibrated heterogeneous worker weights, and passed board recognition runs across all eight cores ([CPU qualification](../status/mimus-cpu.md), [application acceptance](../status/mimus.md)).

## Supported composition and placement

Eight-worker OS placement runs recorded recognition on the Cortex-A76 cluster alongside the CPU clock, thermal, performance-mode, and optional neural processing unit (NPU) or [graphics processing unit (GPU)](gpu-eight-workers.md) services.

| Task group | Core assignment | Priority | Purpose |
| --- | --- | ---: | --- |
| Recognition owner and worker 1 | Cortex-A76 cores 6 and 7 | 3 | Own the recognition session and execute the heaviest row ranges |
| Workers 2 through 7 | Cortex-A55 cores 0 through 5 | 2 | Execute remaining row ranges without preempting OS services |
| Power management IC (PMIC) service | Core 0 | 3 | Manage board power rails |
| Optional NPU client | Core 1 | 3 | Serve NPU queue operations |
| USB and thermal services | Core 0 | 4 | Handle USB0 host channel and thermal polling |
| Type-C and power-domain services | Core 0 | 5 | Handle power transitions and Type-C state |

Placing the six Cortex-A55 inference workers at priority 2 keeps them strictly below every core OS owner on cores 0 and 1 while preserving every service affinity. In the original software baseline recorded in `mimus-os-eight-workers-software`, row partitioning used equal splits, whereas the current external Mimus runtime calibrates separate Cortex-A76 and Cortex-A55 weights for integer kernels and log-mel frames ([CPU qualification](../status/mimus-cpu.md)).

`mimus_parallel_init` validates the owner and first-worker core pair against `include/a733_smp_placement.h`. The build option `SUNSTONE_MIMUS_WORKERS` selects the worker count, and compile guards admit supported eight-worker compositions while rejecting unsupported profiles.

## Linked configuration and host admission

In the board-session admission architecture tested in `mimus-os-eight-workers-software`, the adapter embeds a constant metadata record of at most 32 bytes inside the Executable and Linkable Format (ELF) image containing the record version, worker count, owner core, complete core mask (`0xff`), and Cortex-A55 and Cortex-A76 priorities derived from the same compile-time constants that allocate slots and create tasks. The OS build identity hashes the selected worker count. Link checks read this ELF record, verify the count and profile, and publish the values into the image manifest so host preparation and frozen-bundle verification confirm exact agreement before launch. Legacy two-worker artifacts without the record remain valid, while stripping metadata from an eight-worker manifest fails verification against the ELF record.

## Bounded jobs and failure retention

Every parallel dispatch retains its callback context and input/output buffers until every submitted worker acknowledges the matching job generation. All eight tasks execute the OS recognition checkpoints. When thermally throttled, a checkpoint sleeps once, rechecks session liveness, and records progress only if the session remains open. A closed session suspends the caller through the terminal path. If a worker stops before acknowledging, the owner stays blocked with its context and buffers retained so neither a thermal fault nor a performance-mode fault can fabricate a join or start a later generation.

## Cost

Compared with a two-worker adapter, six additional workers add six 64 KiB stacks (384 KiB) and 5,760 bytes of private queue and task-slot state (458,752 bytes of stacks and 6,720 bytes of slots in total). Neither the inference arena nor producer scratch grows, and the optional NPU pool remains separate.

## Qualified figures

The table below records the original software admission milestone in [mimus-os-eight-workers.jsonl](../evidence/mimus-os-eight-workers.jsonl). Subsequent physical eight-worker board runs are indexed in [mimus-cpu.jsonl](../evidence/mimus-cpu.jsonl) and [mimus.jsonl](../evidence/mimus.jsonl).

| Figure | Value | Record |
| --- | --- | --- |
| Linked CPU/NPU performance composition | Version 1, eight workers, owner core 6, mask 255, priorities 3, 2, and 3, stacks 458,752 B, slots 6,720 B, heap ending at `0x41803640` | `mimus-os-eight-workers-software` |
| Host cases (linked metadata, profiles, fresh and frozen entry) | 31 pass | `mimus-os-eight-workers-software` |
| Excluded profiles rejected by compile and configuration guards | 6 | `mimus-os-eight-workers-software` |

The FreeRTOS adapter fixture (owner on core 6, workers on cores 7 and 0–5, and priority-3 services on cores 0 and 1) passes fixed placement, service preemption, and failure retention through the generated OS checkpoint.

## Open work

1. Measure OS service latency (USB, thermal, PMIC, and radio) and fault recovery under sustained eight-worker recognition on a board.
