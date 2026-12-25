# DRAM controller and memory-bus priority

**Status** — The Double Data Rate (DDR) passive thermal trip is implemented and host-tested in `a733_thermal.c`. The priority hook, latency window and copy pass are implemented and host-tested in `drivers/dram/` ([docs/dram.md](../dram.md), [memory-bus priority](dram-bus-priority.md)). Framebuffer integration, the load application and board latency qualification remain open. Host records and the board plan live in [dram-controller.jsonl](../evidence/dram-controller.jsonl) and [dram-bus-priority.jsonl](../evidence/dram-bus-priority.jsonl).

This specification covers a fixed Network System Interconnect (NSI) priority table for display scan-out ports (written once per framebuffer power-on in `gpu-display` images), a 50 ms display-port latency measurement window in two comparison load images and an 85 °C passive thermal trip on the SoC DDR temperature channel. DRAM training, frequency scaling, voltage and the DRAM firewall remain in `boot0`.

## DE uses NSI port 2 and its IOMMU walkers use ports 14 and 15

Both vendor Linux routes (field writes and counter reads) and U-Boot agree on the port addresses and counter clock. `checks/dram-controller.py` verifies every fact below against the pinned sources.

- **Port enum and device tree.** Under `CONFIG_ARCH_SUN60IW2`, `enum nsi_pmu` in `sunxi-nsi.h` and the `nsi0` node of `sun60iw2p1.dtsi` assign Display Engine (DE) to port 2, input/output memory management unit 0 (IOMMU0) to port 14 and IOMMU1 to port 15.
- **Field writes (`sunxi-nsi.c`).** `sunxi_set_nsi_qos_params` matches each child name in `pmu_name[]` (`"de"` = 2, `"iommu0"` = 14, `"iommu1"` = 15) and performs read-modify-writes on `+0x10` bits 1:0 (mode 0), `+0x14` bits 3:0 (priority `(p << 2) | p`, where DE = 2 and IOMMU = 3) and `+0x18` bit 0 (select 1). The `NSI_HARDCODED_PORT_MAPPING` offset applies only to `sun55iw3`.
- **Counter reads (`sunxi-nsi-bw.c`).** Because `sub_node_id_mapping` is set, `ia_index` equals the child `id` (2, 14, 15). Counter registers occupy `+0xc0` (enable bit 0), `+0xc4` (clear bit 0), `+0xc8` (period), `+0xcc..+0xd8` (read requests, write requests, read data in 16-byte units, write data) and `+0xdc` (read latency sum).
- **U-Boot addresses.** `drivers/nsi/sunxi_nsi.c` addresses `0x02020000 + 0x200 * id`, placing ports 2, 14 and 15 at `0x02020400`, `0x02021C00` and `0x02021E00`.
- **Counter clock.** Under `topology_type = <2>`, ports absent from `master_clks` keep clock index 1 (`CLK_MBUS`), so window periods use memory-bus (MBUS) cycles.
- **CPU traffic visibility.** CPU clusters reach DRAM through direct channels that no NSI port counts (board record `1793601581524930927-ca5ca9c7` in [memory-dma.jsonl](../evidence/memory-dma.jsonl)).

Clock Control Unit (CCU) registers `+0x580` (`NSI_CLK_REG`, gate bit 31, reset bit 30), `+0x584` (`NSI_BGR_REG`, gate bit 0, reset bit 16) and `+0x588` (`MBUS_CLK_REG`, `MBUS_DFS_EN` bit 28) govern the NSI and MBUS clocks (manual section 4.1.6). `a733_media_clock` already checks `+0x580` and `+0x588` under mask `0x8700001f`, leaving reset bit 30, `+0x584` and `MBUS_DFS_EN` to the DRAM hook and window ([docs/dram.md](../dram.md)).

## DDR passive thermal trip

The DDR entry of `trips[]` in `a733_thermal.c` sets `{85000, 2000, 110000}` (85 °C passive, 2 °C hysteresis, 110 °C critical), whereas the vendor zone defines only the 110 °C critical trip. JEDEC specifies standard LPDDR5 refresh up to 85 °C die temperature, and `boot0`'s derated-refresh behavior is undecoded. Because the SoC thermal sensor (THS) DDR channel has an unknown offset from the DRAM die, the trip stays conservative. The policy raises the global `THROTTLE` state at code 1394 (85.02 °C), holds it at 1428 (83.01 °C), releases at 1429 (82.95 °C) and reaches `CRITICAL` at 970. Connecting `THROTTLE` to the CPU clock driver (capping clusters at 1,014 MHz) waits for the recognition and thermocouple measurements below.

## Measurement design and evidence block

Two load images compiled with `SUNSTONE_GPU_DISPLAY_DRAM_LOAD=ON` (through a future `apps/gpu-display/dram-controller-load.c`) run back to back without power removal. The no-table image (`SUNSTONE_DRAM_PRIORITY=1`) must run first because nothing in the OS resets NSI fields across images, and its recorded inherited fields must differ from the table for contention to be demonstrable.

- **Workload.** After the third presentation (which must finish by 7 s of the 20 s session), slot 0 scans out 1280×720 RGB565 at 60 Hz (110.6 MB/s). Phase A measures 2 s (40 windows) of scan-out alone. Phase B runs until `stop_at` (18 s) minus 1 s (at least 8 s, 160 windows) while eight priority-1 EL1 tasks (one per core) copy 2 MiB buffers inside a 32 MiB write-back lease (`DEVICE_MEMORY_CPU`).
- **Window acceptance.** Collect refuses a window if closing time `t_end >= t0 + 2P` (twice the 50 ms period `P` from start `t0`), if the two read-data counts differ (triggering the disable-first fallback), if read requests equal zero or read data is below 1,024 units (16 KiB, against ~5.5 MB of scan-out per 50 ms), or if fixed-point Q8 latency `x = (latency_sum << 8) / read_requests` reaches `2^24` (keeping `sum(x^2)` below `2^57` over 360 windows).
- **Conclusiveness.** The no-table run must show phase B mean latency exceeding phase A by more than `2 * sqrt(SE_A^2 + SE_B^2)`, where `SE` is the standard error of the mean. If not, the next test raises CPU cluster clocks. A run with phase B abandoned is inconclusive.
- **Transport.** Bytes 888..1023 (`terminal.reserved[136]`) of the version-2 `gpu-display` observation reply carry `struct a733_dram_block`.

| Offset | Fields |
| --- | --- |
| 0 | `u16` ×8 — windows started, accepted A, accepted B, refused late, refused idle, refused free-running, out of range, abandoned |
| 16 | `u16` result bits (hook built, table image, hook passed, collect disables first, phases ended early, `MBUS_DFS_EN` set) and `u16` stopping field |
| 20 | `u16` ×6 — inherited and final fields of ports 2, 14 and 15 (mode bits 1:0, priority bits 5:2, select bit 6) |
| 32 | `u16` ×4 — configured CPU-L, CPU-B and DSU MHz (0 if undecoded), and `phase_ticks_max` (saturating at 65,535) |
| 40 | `u32` ×2 — CCU `+0x580` and `+0x584` |
| 48 | `u32` ×2 — `fabric_hz[2]` and phase B length in ms |
| 56 | `u64` ×6 — per phase `sum(x)`, `sum(x^2)` and port-2 read data |
| 104 | `u32` ×8 — copy passes per core in phase B |

## Board qualification targets

Host access, instruction and code-size budgets and results are recorded in [docs/dram.md](../dram.md#host-checks-and-budgets). The remaining board targets are listed below.

| Metric | Target |
| --- | --- |
| Window phase CPU time | <= 20 µs (480 ticks of 24 MHz) per start or collect |
| Counter headroom | No 32-bit wrap in 50 ms (read data <= 2.4 × 10^8 units at 76.8 GB/s, period <= 3 × 10^7 cycles at 600 MHz, latency sum < 2^32 while DE averages under 143 outstanding reads) |
| Scan-out latency | HDMI stays `ACTIVE` with no `A733_HDMI_UNDERFLOW`, and `mean(no table) - mean(table) > 2 * sqrt(SE_1^2 + SE_2^2)` in phase B. If a conclusive run fails this target, remove the hook and table |
| DDR trip cost | Recognition real-time factor (RTF, wall time divided by audio duration) <= 1.05× without the trip, and DDR >= 85 °C while CPU-B < 90 °C for <= 60 s of a 600 s run at 25 °C ambient with fan off |

## Left out and open work

Left out until a concrete board consumer or hardware trace exists are `boot0` DRAMC/firewall register decoding, `0x47008000` parameter reads, other NSI masters (GPU 6, NPU 18, VE, ISP, CSI, DI, G2D, USB_PCIE), bandwidth limiters and hooking HDMI or DisplayPort images before the scan-out target passes.

1. **Merge framebuffer and `gpu-display` integration edits.** Call `a733_dram_priority()` in stage 4 of `a733_display_framebuffer_prepare` (under `SUNSTONE_DRAM_PRIORITY`), add the `SUNSTONE_GPU_DISPLAY_DRAM_LOAD` accessor, reply version 2, window loop and copy tasks in `apps/gpu-display/` and `cmake/a733-gpu-display.cmake`, replay the 32 MiB lease in `checks/device-memory-capacity.c` and add integration host cases covering single invocation, mismatch retention, reads-only builds, stage/state refusals, `MBUS_DFS_EN`, abandon and copy stop.
2. **Run the two load images on hardware.** Execute the no-table image followed by the table image without power removal (`dram-controller-scan-out-board`). Enable `SUNSTONE_DRAM_PRIORITY=2` in normal `gpu-display` images only after both runs pass.
3. **Measure DDR thermal trip cost and die offset.** Record recognition RTF and compare a thermocouple on the LPDDR5 package against the THS DDR channel before wiring `THROTTLE` into the CPU clock driver.
