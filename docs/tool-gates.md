# Host execution gates and retained safety

Host tools under `tools/` and `apps/` validate the exact input bytes and live
hardware state before talking to a board. A review note, frozen-input marker,
queue-ready state, claim string or image hash never substitutes for live
admission.

## Inputs that gate execution

The runner packages application inputs into a FAT32 bench volume under
`/input/NAME`, and the image symbol `ss_result_bytes` bounds the result area.
A fixed native model catalogue defines which bytes a driver accepts. Runtime
inventories hash every file uploaded to the board or parsed as a safety input,
excluding ancillary source copies, logs and unused archives. Compiled-object
reuse requires matching object and header records whenever native layouts
depend on those headers.

## Output paths

Launch tools print the resolved evidence directory before acquiring a board.
Reusing an evidence parent creates a timestamped child so earlier runs stay
intact. Slot plans, build outputs, generated inputs and launch bundles require
the exact requested path to be unused and refuse any existing destination so
later commands cannot read stale files.

## Runtime safety

Every physical operation requires the port's `board_lock`, the USB safety
guard, access verification, and boot ROM and FEL sanity checks. Transports use
bounded exchanges and verify every uploaded byte before launch.

Native images enforce build-ID binding, memory and DMA ownership, cache
publication, clock and power coordination, reviewed clock and voltage limits,
thermal bounds and result integrity. Bench runs require the host-armed WDT0
watchdog and retained Real-Time Clock (RTC) breadcrumbs. Terminating a host
process never proves hardware retirement.

A DRAM comparison mismatch with verified restoration and a durable journal
refuses launch without quarantining the ROM instance, allowing DDR
initialization afterward. Incomplete reads, transport loss, failed restoration
or a failed journal write retain quarantine and ownership.

[Storage authority](goal.md#preserve-recovery-and-storage) follows the medium.
Keep approved bounds and restore points for boot updates, slot fallback and
the ordinary data partition fence. No review or queue entry widens an extent.

SD profile 3 requires `--allow-sd-1v8` during both preparation and launch.
Before execution, the runner durably records `power_removal_required` and keeps
ownership across success, failure and forced ROM return because the card can
remain at 1.8 V until board power is removed. Only a verified refusal before
native entry clears that marker. Profile 2 keeps normal return.

## Host gate scripts

| Script | Gate it provides |
| --- | --- |
| [tools/board.py](../tools/board.py), [tools/board_state.py](../tools/board_state.py) | Runs bench images, services the per-board queue, and validates board state and the pinned rail helper ([board runner](board-runner.md)). |
| [tools/usb_guard.py](../tools/usb_guard.py) | Tracks USB re-enumerations, pauses after errors and refuses work after an xHCI controller or port fault. |
| [tools/usb-access.py](../tools/usb-access.py) | Grants and revokes ACL access to one selected FEL device and refuses ambiguous matches. |
| [tools/fat32_image.py](../tools/fat32_image.py) | Builds the FAT32 bench volume for inputs, Wi-Fi network reservation and radio firmware ([the bench volume](board-runner.md#the-bench-volume)). |
| [tools/board_usb_power.py](../tools/board_usb_power.py) | Observes and recovers the VBUS enable on PL8 (TYPEC24). |
| [tools/host_space.py](../tools/host_space.py), [tools/host_priority.py](../tools/host_priority.py) | Keep gate, landing and runner temporaries off `/tmp`, enforce free disk and inode thresholds, and lower gate CPU and I/O priority below the runner. |
| [tools/integration-gate.py](../tools/integration-gate.py) | Runs selected builds and host checks without opening USB ([validation](validation.md#select-the-integration-gate-explicitly)). |
| [tools/land.py](../tools/land.py) | Merges a worker branch with `main`, checks prose and known data inputs directly or runs affected checks, fast-forwards and pushes ([landing](landing.md)). |
| [tools/git-hooks/pre-push](../tools/git-hooks/pre-push) | Blocks outgoing commits that add secrets, credential files, session scratch paths or assistant attribution. |
| [tools/evidence.py](../tools/evidence.py) | Validates evidence logs against the schema, queue results, address rules and status citations. A normal return alone leaves the claim inconclusive ([evidence](evidence.md)). |
| [checks/check-index.py](../checks/check-index.py), [checks/affected.py](../checks/affected.py), [checks/gate-inputs.py](../checks/gate-inputs.py) | Classify checks, select checks affected by a diff and verify gate-input declarations. |
