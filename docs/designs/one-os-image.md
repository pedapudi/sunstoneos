# Device selection in one OS image

## Decision

One default OS image supports all onboard devices. Fixed installations can [omit up to eight independent device groups at build time](../os-image.md#choosing-device-support) (`SUNSTONE_OMIT_RADIO`, `BLUETOOTH`, `GPU`, `NPU`, `DISPLAY`, `CAMERA`, `PCIE`, `DEINTERLACE`), and shared images can skip the four boot-selectable groups (`display`, `camera`, `pcie`, `deinterlace`) via `boot.txt`. Core services required by other drivers always stay linked.

- **Core vs optional startup.** Core services initialize at boot and fail the boot on error, whereas optional services register their providers at boot and touch hardware only on the application's first open or call (`OS_SERVICE_ROWS` in [`apps/os/os-services.h`](../../apps/os/os-services.h), [service lifecycle](app-abi.md#services-start-at-boot-or-at-first-use)). Missing hardware fails only that open.
- **Compile-time board constants.** Hardware routing and fabric parameters live as sourced constants in [`include/a733_board.h`](../../include/a733_board.h). CPU operating points derive from the chip's speed bin ([CPU clocks](../cpu-clock.md)).
- **Open-time sizing.** Applications pass workload sizes at open (`ss_npu_open` slots/graphs, `ss_capture_open` format/frames, `ss_input_open` queue depth) so memory allocates from the unified ledger on demand.

Removed legacy build options and their replacements are enforced by `checks/removed-options.py`.

## Other build options

| Option | Purpose |
| --- | --- |
| `SUNSTONE_A733_OS_VIDEO_DECODE`, `SUNSTONE_A733_OS_VIDEO_ENCODE`, `SUNSTONE_A733_OS_SSH` | Object libraries linked when an application lists them in `LIBRARIES` (`OS_WITH_*` in `apps/os/os-services.h`). |
| `SUNSTONE_MICROPYTHON` | Embeds MicroPython inside the SSH service. |
| `SUNSTONE_TLBI_ISSUER`, `SUNSTONE_BG_LOAD`, `SUNSTONE_LATENCY_PRECISE`, `SUNSTONE_A733_OS_STACK_WATERMARK`, `SUNSTONE_A733_OS_GPU_RECOVERY_TEST` | Measurement and fault-injection builds. |
| `SUNSTONE_A733_OS_SD_SDR104_200` | Selects 200 MHz SDR104 microSD mode. |

Stage-2 loaders and standalone probes built by `cmake/a733-*.cmake` are separate binaries with their own vector tables ([probe contract](../board-probe-contract.md)).

## Shared hardware

Two hardware owners serve two services each.

- **DMA0.** I2S capture and RAM-to-RAM copy share one DMA0 owner and GIC interrupt ID 143 (`apps/os/dma.c`), sharing a single pre-scheduler pool and handler.
- **AIC8800 radio module.** Wi-Fi and Bluetooth share the radio owner. Opening Bluetooth first starts the module without the Wi-Fi station, which then stays inactive for that boot.

All other service pairs run concurrently. Board composition measurements on port 3-3 ([`one-os-image.jsonl`](../evidence/one-os-image.jsonl)) ran 600-second ShuffleNet NPU workloads with Bluetooth Hands-Free Profile (HFP) and Wi-Fi station downloads (`tools/lan_peer.py`).

| Composition (600 s, port 3-3) | NPU latency p50 / p99 / max | HFP audio | Wi-Fi throughput |
| --- | --- | --- | --- |
| NPU alone | 3.780 / 3.788 / 4.806 ms | — | — |
| NPU + HFP (bench) | 3.780 / 3.788 / 4.794 ms (p99.9 3.844 ms) | 0 lost | — |
| NPU + HFP (card boot, `1797211082533112603-f95f6426`, after stage 2 closed UART0) | 3.780 / 3.788 / 4.793 ms | 0 lost, 0 dropped, 0 outages | — |
| Wi-Fi alone (`1797211829511875722-182cb26f`) | — | — | 35.3 Mbit/s (p50 35.2), 0 RX drops, 6.8% core 0 |
| NPU + HFP + Wi-Fi (bench, `1797212516071871775-50e7bea9`) | 3.788 / 3.796 / 4.805 ms | 0 lost (16 controller loss flags vs 6–12 alone) | 34.3 Mbit/s (p50 34.4), 0 RX drops, 10.3% core 0 |
| NPU + HFP + Wi-Fi (card boot, `1797224032850886102-260338cc`) | 3.788 / 3.796 / 4.798 ms | 0 lost, 0 dropped, 0 outages | 61.2 Mbit/s, peak 51.8 °C |

All runs stayed thermally `NORMAL` with zero missed supervision windows. The slight rise in controller eSCO loss indications under Wi-Fi reflects single-antenna arbitration inside AIC8800 firmware (`MM_SET_COEX_REQ` exposes no SCO priority field, [Bluetooth bring-up](bluetooth-bringup.md)). Concurrent NPU plus I2S capture remains unmeasured ([`apps/all-services`](../../apps/all-services/README.md)).

## Real-time cost

Unopened optional owners remain blocked without waking. Skipping a boot-selectable group saves its task stack and initialization work, while fixed service IDs and reserved scheduler/deadline slots let one binary boot any enabled subset.
