# Returning probes acquire secondary CPU ownership

Status is **host-tested**. Secondary-core normalization in [`platform/a733/probe.c`](../../platform/a733/probe.c) passes linked instruction models (`probe-entry-normalization-host-models` in [`docs/evidence/probe-entry-normalization.jsonl`](../evidence/probe-entry-normalization.jsonl)). Physical transitions and latency remain unqualified (`probe-entry-normalization-physical-proof`, not run). This contract applies to returning single-core diagnostics.

After session, watchdog, and architectural checks (and before cache maintenance), common probe entry acquires all seven secondary CPUs (cores 1–7). It accepts acknowledged static OFF or dynamic OFF as inherited input, transitions every secondary core to static OFF with GIC wake disabled, and holds that state through the boot-ROM reset request. Any active secondary core causes immediate refusal before any write because entry cannot safely stop an unknown owner.

## Dynamic-disable handshake

Vendor BL31 (`0x4e88`) clears the low policy nibble of nine `CPUIDLE` words while preserving dynamic-enable bit 8, and its `CPU_OFF` path disables GIC wake. A733 BSP TF-A corroborates those addresses and operations ([`boot/a733/stage2/cpu-sources.json`](../../boot/a733/stage2/cpu-sources.json), [CPU reference comparison](../reference-backsolve-cpu.md), and [vendor monitor inventory](../vendor-firmware/tf-a-monitor.md)).

Per Arm DEN0051E §§3.4.3 and 4.1.1, disabling dynamic Power Policy Unit (PPU) transitions completes only after any in-flight transition finishes, acknowledged in `PWSR`. Entry therefore waits for `PWSR == 0` (dynamic disabled and OFF) before verifying `PWPR` readback, avoiding false failures from delayed acknowledgments. Rejection or timeout parks with WDT0 armed and retains the first raw fault.

## Register scope and diagnostic record

Preflight validates identity, architecture, capabilities, policy/status (`0/0` or `0x100/0x100`), operating mode 0, and clear software requests across all seven cores before any write (accepting either inherited GIC wake state).

Acquisition then writes only two per-core register ranges (each followed by `DSB SY`), never touching CPU0 (`0x07052000`), the cluster page (`0x07051000`), power domains, rails, clocks, or resets.

- Writes `0` to dynamic policy words at `0x07053000..0x07059000` (4 KiB stride), polls `PWSR == 0`, and verifies `PWPR`.
- Sets bit 1 of per-core hotplug control at `0x07050204..0x0705021c` (disabling GIC wake while preserving upper bits) and runs the short-circuit `secondaries_off()` predicates.

`PROBE_POLICY` RTC breadcrumbs record `(core << 12) | inherited_policy` before each transition. On fault-free completion, diagnostic registers carry marker `0x50505531` in `ELR`, the inherited dynamic-OFF core mask (bits 1–7) in `ESR`, and the normalized static-OFF mask in `FAR`. A real fault overwrites these with raw failure data before setting `FAULT`. Acquisition is bounded by one 100 ms monotonic deadline (capped by the session deadline) and a 65,536-poll stopped-counter limit (site `0x28`), running once at entry with zero runtime overhead.

## Ownership handoff and closure

The weak acquire hook runs before memory testing and outside memtest's 4-page protected recovery closure. The weak release hook returns `SUNSTONE_PROBE_READY` without writing registers, and all cache maintenance finishes before release so the ROM tail executes no cache instructions. Multicore resident startup overrides this handoff by publishing secondary entry points before releasing held policies. Nonresident launch images are not established compatible with retained static OFF. Peripheral reset normalization (such as camera `VIDEO_IN`/ISP) stays with each device owner rather than common probe entry.

## Validation and open work

Linked instruction models cover delayed `PWSR` acknowledgment, stale `PWPR`, in-flight wakes, changing requests, bad last-core identity, deadline/counter bounds, register write scope, hotplug bit preservation, and memtest closure placement/relocations. Open board work is running audio control, a scan-only memory probe, and audio control back to back on port 3-1 without replugging to measure physical normalization latency.
