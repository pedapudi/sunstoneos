# Resident OS entry from the USB boot ROM

Status: the bounded resident completion diagnostic is qualified on port 3-3.
Continuous resident supervision and cold card boot remain unqualified.
FEL is the boot ROM's USB loader; the
[card boot design](card-boot.md) defines cold card boot.

## Resident entry accepts the established FEL state

Under FEL, secondary cores are OFF, have never started and retain policy
`0x100`. Returning board runs qualify startup from this state through the
existing hotplug sequence. Resident FEL entry uses that same sequence. Its
upload and cache-publication interval has the same predecessor conditions as
returning entry and requires no additional static-OFF hold.

The resident startup checks each core before its first register write:

| Entry | Policy/status | Additional requirement | Startup |
| --- | --- | --- | --- |
| FEL | `0x100/0x100` | Clear hotplug requests | Existing returning hotplug sequence; no policy write |
| Cold card | `0/0` | Clear hotplug requests and GIC wake-disable | Publish entry, release static OFF, then hotplug |

An ON core, unknown policy or mismatched acknowledgment refuses before startup
writes. The explicit cold controller profile retains its strict static-OFF check.
`platform/a733/cpu_start.c` selects the release sequence from the verified entry
state.

Stage 2 establishes static OFF before card loading, as described in the
[cold CPU contract](cold-cpu-static-off.md). Its policy-zero check and cache
cleanup remain part of cold boot. Resident OS entry selects its startup branch
from the observed policy; it does not infer whether the loader used FEL or the
card. FEL uploads use the qualified returning
entry assumptions and do not invoke the stage-2 ownership procedure.

## Reference sequence and implementation boundary

The [CPU startup reference](../cpu-start.md) and
[pinned sources](../../boot/a733/stage2/cpu-sources.json) identify the A733
vendor BL31 power map and hotplug sequence. CPU_ON publishes the reset entry
and architecture before requesting ON, then clears its software requests.
SunstoneOS binds the mailbox before this sequence, bounds acknowledgment and
retains resources on failure. Returning startup retains its register sequence.

Resident FEL admission adds exact policy/status checks for the inherited OFF
state. Resident cold entry retains `HELD_POLICY`, acknowledged static OFF and
GIC wake exclusion, then restores dynamic policy only after entry publication.
`checks/a733-cpu-start.py` covers both resident entry states, ON refusal,
retained failures and the returning writes against the pinned vendor helpers.

## The diagnostic retains its completion through reset

WDT0 uses mode `0x41`, configuration 1 and output 2, with zero FEL and redirect
fields. The launcher timestamps immediately before one CTRL restart and checks
readbacks and the one-millisecond publication bound. Native startup has a
one-second deadline; the initial contract expiry is four seconds after the
restart timestamp. The contract has no diagnostic deadline.

The diagnostic build uses hello-compute, healthy selected services and a
successful application result to stop renewal. Its supervisor runs on core 0
and suppresses the synthetic maintenance failure note for that intentional
exit. Real application, service and processor failures retain RTC records.
Ordinary builds continue supervision after application completion.
An immutable ELF marker identifies the completion diagnostic
(`os_resident_test_profile`).

## USB0 runs in every boot

USB0 is a core service: the board creates the USB0 task on every boot
(`apps/os/main.c`), and the supervisor requires its progress. The application
does not wait for USB0 readiness before it starts.

The qualified diagnostic run below ran hello-compute without a USB0 task or
USB0 platform. Shared PMIC, rail and GPU provider binding remained available;
binding without a USB task is still one-shot. The application ran and completed
without USB enumeration or a USB-ready publication.

USB0 failures use the retained failure group `0xb`. Each guard has a stable
reason in `include/sunstone_usb0_stop.h`. The site's auxiliary field carries
the provider step in bits 7:0 and rail index above it; the value carries the
signed provider result. Provider retention records its own reason before the
generic failure path can obscure it. `tools/a733-crumbs.py` decodes these fields.

USB0 leaves the bus before the board is reset or halted. Every end of a boot (the stop the OS asked for, a fatal exit,
a refused watchdog renewal, a fault on core 0, an admission refusal) enters the EL3 `a733_smp_stop` in `apps/os/boot.c`,
which first clears SoftConn (PCTL bit 6, one byte store) through `include/a733_usb0_detach.h` and holds 250 us, two
high-speed microframes, so the host's hub port has sampled the disconnect (USB 2.0 section 7.1.7.3, Table 7-13). The
reason is that a host with transfers in flight to a device that has stopped answering waits for its 5 s stop-endpoint
command timeout and may reset the port. The detach reads the USB0 clock gate and resets first and does nothing when
the controller is not running; it takes no lock and uses no OS state. A hang that reaches no software at all is
reset by WDT0 with USB0 still attached, and a halt keeps USB0 serving on purpose until `reboot` or power removal.
`checks/usb0-detach.py` runs the detach over a register model and, given an OS image, checks that the PCTL store
precedes WDT0's address and the terminal wait in `a733_smp_stop`. No board run has yet shown the host's view.

The runner accepts only the marked diagnostic's exact retained stop. It reads
no DRAM after reset. The [prediction record](../evidence/resident-fel.jsonl),
`resident-fel-no-usb0-proposal`, contains the time budget and expected result.
The frozen input manifest and exact host commands are in that record's evidence
directory. The [application evidence](../evidence/application.jsonl), entry
`1794474070488494360-23d98e20`, records the matching run and core-0
EL3 stop `0x0111/0x5000`, with no retained fault or board failure. The watchdog
resets to FEL and DRAM is lost. That run excluded USB0. This result qualifies
the marked completion test;
it does not measure indefinite resident supervision.

## Open work

- USB0 after a FEL entry requires the
  [ROM takeover mode](usb-session-takeover.md). Its controller, interrupt and
  DMA exclusion must be bound before USB0 runs after a FEL entry.
- USB0 requires current rail readbacks. The failed run captures neither DCDC9
  nor ELDO6; its programmed-voltage expectations differ from an older port-3-3
  observation. Keep the exact rail guards until current inputs are established.
- The current EL1 watchdog renewal check requires BOOT low. Its disagreement
  with cold card entry remains open.
