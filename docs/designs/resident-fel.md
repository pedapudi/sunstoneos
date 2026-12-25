# Resident OS entry from the USB boot ROM

Status is **board-qualified on port 3-3 for the marked resident completion diagnostic without USB0** (`1794474070488494360-23d98e20` in [`docs/evidence/application.jsonl`](../evidence/application.jsonl)). Indefinite resident supervision and USB0 takeover after FEL remain open. For microSD cold-boot status, see [card boot](card-boot.md) and [storage status](../status/storage.md).

<a id="reference-sequence-and-implementation-boundary"></a>

FEL is the A733 boot ROM's USB loader. Resident OS startup inspects each secondary core's observed power policy in `platform/a733/cpu_start.c` and picks its startup branch accordingly without assuming which loader ran.

| Observed secondary state | Policy / status | Additional prerequisite | Startup sequence |
| --- | --- | --- | --- |
| FEL entry | `0x100 / 0x100` (dynamic OFF) | Clear hotplug requests | Returning hotplug sequence with no policy write |
| Cold card (stage 2) | `0 / 0` (static OFF) | Clear hotplug requests and GIC wake-disable | Publish entry, release static OFF, then hotplug |

Any ON core, unexpected policy, or acknowledgment mismatch refuses startup before any write. Stage 2 establishes static OFF before loading from microSD ([cold CPU contract](cold-cpu-static-off.md)), whereas FEL uploads inherit `0x100` directly. [`checks/a733-cpu-start.py`](../../checks/a733-cpu-start.py) verifies both branches, ON refusal, retained faults, and register sequences against pinned vendor BL31 helpers ([CPU startup reference](../cpu-start.md), [`boot/a733/stage2/cpu-sources.json`](../../boot/a733/stage2/cpu-sources.json)).

## Completion diagnostic and watchdog contract

The launcher arms WDT0 (mode `0x41`, config 1, output 2, zero FEL/redirect fields), timestamps one `CTRL` restart, checks readbacks within 1 ms, and sets a 1 s native startup deadline and 4 s initial expiry with no diagnostic deadline. The marked diagnostic (`os_resident_test_profile`) runs `hello-compute` and intentionally stops WDT0 renewal after clean application completion (suppressing the synthetic maintenance fault while preserving real faults in RTC breadcrumbs). Ordinary images continue supervision indefinitely.

Board 3-3 passed this diagnostic without USB0 (`1794474070488494360-23d98e20`, core-0 EL3 stop `0x0111/0x5000`, zero retained fault, prediction in [`resident-fel.jsonl`](../evidence/resident-fel.jsonl) record `resident-fel-no-usb0-proposal`), resetting cleanly to FEL (losing DRAM).

## USB0 core service and EL3 soft detach

In current OS builds, USB0 is a core service created at every boot (`apps/os/main.c`), watched by the supervisor without blocking application startup. USB0 failures record group `0xb` with stable codes in `include/sunstone_usb0_stop.h` (provider step in bits 7:0, rail index above, signed status in value, decoded by `tools/a733-crumbs.py`).

Before resetting on any software-driven exit (`a733_smp_stop` in `apps/os/boot.c`), EL3 invokes [`include/a733_usb0_detach.h`](../../include/a733_usb0_detach.h) to verify the USB0 clock gate and resets are open, clear `SoftConn` (a single byte store to `PCTL` bit 6 at `0x04100040`, never a 32-bit write), confirm readback, and hold 250 µs (two 125 µs high-speed microframes, USB 2.0 §7.1.7.3 Table 7-13) with no locks or OS state. Dropping the D+ pull-up gives the host an immediate clean disconnect instead of a 5-second xHCI stop-endpoint timeout. An unreached hardware hang resets via WDT0 while still attached, and an explicit halt keeps USB0 serving until `reboot` or power removal. `checks/usb0-detach.py` verifies the register model and confirms `PCTL` precedes WDT0 in `a733_smp_stop`. Host-side disconnect observation on hardware remains open.

## Open work

- Bind [USB ROM takeover](usb-session-takeover.md) controller, interrupt, and DMA exclusion before running USB0 after FEL entry.
- Establish current DCDC9 and ELDO6 rail readbacks before relaxing USB0's exact rail guards.
- Reconcile the EL1 watchdog renewal check requiring `BOOT` low with cold card entry.
