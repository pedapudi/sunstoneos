# The virtual OS board

The virtual OS board in `platform/qemu-os/` boots the unmodified SunstoneOS
kernel and services (`apps/os/` and driver cores) on an eight-core QEMU `virt`
machine so startup, supervision and fault paths can be tested on the host in
seconds without physical hardware. See [status/qemu-os-boot.md](status/qemu-os-boot.md)
for coverage and open services.

## Division of work

`checks/qemu-os-boot.py` reads the linked A733 OS source list and substitutes
only the platform entry and hardware providers that QEMU lacks.

| Interface | Virtual board provider (`platform/qemu-os/`) |
| --- | --- |
| MMIO accessors (`include/a733_mmio.h`) | `a733_mmio.h` routes plain reads and writes to the register model in `mmio.c`. The check compares both headers line by line outside those eight accessors. |
| Thermal sensors (THS) | `mmio.c` models write-1-to-clear status flags, sensor data registers, factory calibration efuses and per-sensor timing, temperature and slope from the scenario. |
| PMIC and S_TWI0 bus | `mmio.c` models S_TWI0 START/address/byte/STOP transactions with bit-time delays and status codes plus the AXP8191 register file, driven by the real A733 PMIC driver. |
| Power domains, leases and pins | Real A733 driver cores and adapters reading boot0-style seeded register state. |
| Launch contract and volume | `kernel_main` (`board.c`) stamps a version-3 bench contract like `apps/os/bench-launch.c`, validates it through `a733_smp_contract_valid()` (`apps/os/admission.c`), writes `os_boot_record` and exposes a RAM FAT32 volume mounted by the real storage service. |
| USB0 device transport | `board_usb0_task` (`board.c`) signals enumeration after a scenario delay and simulates stalls or silent hangs without carrying bulk requests. |
| Watchdog (WDT0) | `mmio.c` tracks the loader's armed interval, restarts on `0x14af` writes and terminates the run with exit status 5 on expiry. |
| Shared peripheral interrupts | `gicv3_spi_*` (`board.c`) track enable flags (the thermal interrupt never fires, and polling reads sensors every 25 ms). |
| Unmodeled subsystems | NPU, GPU, Type-C, USB host and radio are omitted, with `absent.c` reporting any unexpected call. |

QEMU's architectural counter runs at 62.5 MHz, whereas A733 runs at 24 MHz.
Because EL1 is the highest implemented exception level in this QEMU machine,
each core writes `24000000` to `CNTFRQ_EL0` at startup so OS division by 24 and
frequency checks run unchanged. Guest time therefore advances 2.6× faster than
wall time, and every logged duration is guest time.

## Scenario page and console records

`checks/qemu-os-boot.py` loads a `struct qemu_os_scenario` page at `0x41e00000`
specifying any injected fault, sensor delays, temperatures, slopes, USB0 ready
delay, run duration and trace mask.

Console lines report boot progress and outcomes (`BOOT`, `APP-MAIN` with core,
`ss_live()` and `ss_throttled()`, `THROTTLE-CLEARED`, `APP-FINISHED`,
`DEADLINE-OWNERS` counting registered and refused `sunstone_deadline_register`
calls via `--wrap`, and `STOP`). OS failure breadcrumbs (`include/sunstone_crumb.h`)
print `FAILURE-RECORD` (and `LATER-FAILURE` for subsequent records) and end the
run 60 ms later to stand in for a watchdog reset.

## Inherited stack register and context-save check

Each core enters the kernel with `SP_EL0` pointing into the read-only code
block (reproducing the A733 inherited state `0x41039f60`). Because the FreeRTOS
port saves task context on `SP_EL0`, any save before the first task restore
faults here as it does on silicon. `platform/qemu-os/start.S` also checks on
every EL1t or EL0t exception that `SP_EL0` is 16-byte aligned and inside
writable RAM below the exception stacks, printing `SP-EL0-VIOLATION` and
exiting with status 6 otherwise. A negative-control case verifies this trap by
removing the scheduler's pre-start yield refusal.

## Deterministic guest time and limits

Runs execute on one host thread under `-icount shift=0,sleep=off`, advancing
guest time strictly by executed instructions and skipping idle time so host
load cannot distort service deadlines.

The virtual board validates protocol, admission and task-lifecycle logic only.
It models no electrical behavior, cache latency, physical timing, CPU clock
owner, stop supervisor (`apps/os/cpu-return.c`), newlib/C++ runtime or unlisted
MMIO registers (unlisted addresses behave as plain memory).
