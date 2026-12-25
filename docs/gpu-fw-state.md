# GPU firmware initialization records and resource mappings

The firmware state preparation module (`drivers/gpu/pvr_fw_state.c`, `include/pvr_fw_state.h`) builds the 19 shared-memory structures that connect the PowerVR firmware processor to the host command queues, power and memory management unit (MMU) synchronization words, recovery records, trace buffers, runtime configuration, and timer correlation. It is **implemented and board-demonstrated** on every OS GPU boot ([GPU status](status/gpu.md)).

Readers should be familiar with page tables and shared-memory device interfaces. `pvr_fw_state_prepare()` targets the pinned A733 profile, namely Build, Version, Number of scalable units, Configuration (BVNC) `36.56.104.183`, one GPU cluster, `16 KiB` system-level cache (SLC), and firmware Application Binary Interface (ABI) major version 1. Callers supply the configured GPU core clock in hertz (alongside optional `active_pm_latency_ms`, defaulting to `10 ms` up to `1000 ms`, and `config_flags` such as `PVR_FW_CONFIG_DISABLE_CLKGATING` bit 8) and validate the firmware digest and physical hardware identity separately.

## Fixed initialization records point to backed resources

The firmware configuration region sits in the top 192 KiB of the 16 MiB MIPS virtual heap (`0xc0000000..0xc0ffffff`), reserving three fixed-address control records.

| Record | MIPS address | Record bytes | Allocated bytes |
| --- | --- | ---: | ---: |
| Connection control (`PVR_FW_CONNECTION`) | `0xc0fd0000` | 16 | 4,096 |
| OS initialization (`PVR_FW_OS_INIT`) | `0xc0fe0000` | 104 | 4,096 |
| System initialization (`PVR_FW_SYSTEM_INIT`) | `0xc0ff0000` | 544 | 4,096 |

The other 16 firmware resources occupy `0xc0100000..0xc0129fff`. `pvr_fw_state_layout()` returns each resource's MIPS virtual address, logical byte size, and page-rounded allocation size (`NULL` for invalid enum IDs). Any dynamic firmware heap allocator (`drivers/gpu/pvr_fw_heap.c`) must keep code, data, `0xc0100000..0xc0129fff`, and the top configuration area reserved.

All 19 resources (five queue regions matching `enum pvr_ccb_region`, power-sync and MMU-sync words, recovery/system/OS data records, a fault page, utilization and runtime configuration records, three trace buffers/control records, and the three fixed initialization records) occupy 45 pages (`184,320` bytes). Combined with the pinned firmware's `25` code pages (`102,400` bytes), `5` data pages (`20,480` bytes), and `4` MIPS page-table pages (`16,384` bytes), the fixed boot footprint totals `79` pages (`323,584` bytes, mapping `75` pages inside the MIPS page table). Workload page tables and dynamic firmware contexts allocate additional memory separately.

`pvr_fw_state_prepare()` validates exact buffer sizes, CPU-buffer disjointness, physical-page uniqueness, alignment, 36-bit address width, and exclusion of wrapper-intercepted physical addresses (`0x1fc00000..0x1fc03fff`) before writing any byte. It outputs 19 uncached `struct pvr_mips_object` descriptors for [MIPS preparation](gpu-mips.md), supporting discontiguous physical pages and addresses above 4 GiB. Proving RAM ownership, CPU-to-physical correspondence, and absence of aliases remains the platform's responsibility (`platform/a733/gpu_reserved.c`).

## Initialization preserves queue ownership and reference defaults

The five queue regions (`PVR_FW_HOST_CONTROL` through `PVR_FW_EVENTS`, indices 0..4) remain byte-for-byte untouched by `pvr_fw_state_prepare()` because `pvr_ccb_init()` ([command transport](gpu-queues.md)) owns formatting them. Resources 5..18 are completely zeroed, including page tail padding, before fields are populated.

- **OS initialization (`0xc0fe0000`).** Links queue controls, commands, return slots, recovery info, and OS data, and initializes the 64-byte compatibility record at offset `40` with layout version `3` and zero hardware/firmware identities for firmware to fill in at boot.
- **System initialization (`0xc0ff0000`).** Links runtime config, trace control, system data, and the utilization buffer, writes the fault page's physical address, sets the Programmable Data Sequencer (PDS) and Unified Shader Core (USC) execution-heap base GPU virtual addresses (which configure hardware bases without creating workload mappings by themselves), writes the GPU core clock and `config_flags`, sets the startup marker, and leaves `firmware_started` (`+352`) clear until firmware writes `1`.
- **Fault page, runtime config, and trace control.** Writes the diagnostic pattern `0xdeadbee0` to the fault page, writes the clock rate, cluster count, and `active_pm_latency_ms` to runtime config, and configures two 12,000-word trace buffers (whose host-only CPU pointers must be updated if buffers ever move). Logging, firmware performance counters, and the firmware watchdog start disabled, while board watchdog protection lives separately in the OS.

Preparation performs no allocation, cache maintenance, memory-mapped I/O (MMIO), or queue activation, and must run only while the GPU is stopped. Refusal leaves every buffer and output mapping untouched.

## Footprint and retained host evidence

The standalone host state-preparation test suite (verifying 75 mapped pages over discontiguous RAM above 4 GiB, byte-for-byte comparison of all 19 allocations against upstream Linux initializers, queue preservation, and 36 atomic refusal cases) was retired from the active suite, and its recorded outputs remain in [gpu-fw-state.jsonl](evidence/gpu-fw-state.jsonl). In the integrated OS, `pvr_fw_state_prepare()` runs on every GPU boot across host models (`gpu-service-model`, `gpu-memory-model`) and physical board runs ([GPU status](status/gpu.md)).

In the standalone Clang 21 AArch64 build (`-mstrict-align -ffreestanding`), `pvr_fw_state.c` compiled to `2,400` bytes of text and read-only data, zero writable static data, and a `96`-byte stack frame.
