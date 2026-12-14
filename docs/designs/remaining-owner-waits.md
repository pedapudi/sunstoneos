# Remaining device-owner waits

Status: **the USB0 device, Type-C and GPIO power owners wait on their events
(host-checked); nothing here is measured on the board**. The scope is the PMIC, USB0, Type-C, GPIO power and supervisor tasks
assembled from [`apps/board/main.c`](../../apps/board/main.c) and
[`apps/os/main.patch`](../../apps/os/main.patch). Radio waits have a separate
owner. The legacy USB diagnostic adapter remains in scope as a separate path.

## Idle wake rates

These nominal rates follow from the source and the configured 1,000 Hz tick in
[`FreeRTOSConfig.h`](../../include/FreeRTOSConfig.h). They are not board
measurements. Idle means no request, transition or shutdown is pending, before
the session deadline. Type-C and GPIO power tasks exist only for host workloads.
Active I2C yields can add runnable passes beyond the timeout wakes below.

| Task and live function | Current wait | Nominal timeout wakes per second |
| --- | --- | --- |
| PMIC, `pmic()` | `ulTaskNotifyTake()` with the delay from `a733_power_service_step()` | Returning: 0 before the session deadline. Resident: 2 from the 500 ms idle cap. |
| USB0, `board_usb0_task()` (OS) | Controller interrupt, notifications and the session deadline ([below](#usb0-device-owner)) | 0 with an idle host. |
| Type-C, `typec()` (OS) | PL9 interrupt, notifications and the provider's next deadline ([below](#type-c-and-gpio-power)); `taskYIELD()` during a transfer | 0 with an empty port; 200 while a sink is attached. |
| GPIO power, `power()` (OS) | PL9 interrupt, notifications and the earlier lease expiry | 0 with an empty port; 200 while a sink is attached. |
| Supervisor, `supervise()` | Precise 20 ms deadlines | 50. |

The supervisor's [precise 20 ms cadence](supervisor-events.md) checks admission
and return progress, and drives watchdog supervision. It retains 50 timer events
per second. Reducing this rate requires a separate supervision-policy change.

## Where these owners run

None of the converted or open waits runs in a session the board queue admits
today, so no board run can measure them yet:

- The USB0 owner starts only when the session grants `usb-device`
  ([`session.c`](../../apps/os/session.c)). Admission refuses that grant in the
  returning lifetime ([`grants.c`](../../apps/os/grants.c), the first row of
  `refused_compositions`), and no application session grants it. The owner
  therefore runs only in a resident session.
- The Type-C and GPIO power tasks start only for a host workload
  (`a733_board_host_workload()`). The one application that declares a USB host
  device, `apps/usb-empty-fail`, is host-checked only. A host workload needs
  session facts that `tools/session-facts.json` (removed with the session on 2026-12-13)
  did not pin: the bank-L latch authority, source voltage and current, the
  comparator threshold, the FUSB302 identity, the USB2 revision and the Type-C
  and USB2 owners (`DEVICE_FACTS` in `tools/session.py`, removed,
  checked by [`admission.c`](../../apps/board/admission.c)). These are open
  work item 1 in [USB status](../status/usb.md), not a small admission change.

In every other session these tasks are not created, or the USB0 owner suspends
before its first wait.

## USB0 device owner

The OS owner ([`usb0.c`](../../apps/os/usb0.c) with
[`usb0-wait.h`](../../apps/os/usb0-wait.h)) sleeps until one of these events:

- **The controller interrupt.** The MUSB raises one level interrupt for every
  endpoint FIFO event and for bus reset, suspend, resume and disconnect: GIC
  SPI 156, INTID 188, in the vendor `udc` node. The handler masks the line in
  the distributor and notifies the owner. The owner's next pass reads and clears
  the controller status. The owner rearms the line only after a pass finds no
  work. An event after that pass keeps the level asserted, so the rearm
  delivers it. The route exists only in images whose application declares
  the USB device. In any other image no owner serves the MUSB, and a routed
  line that a bus event holds asserted stops the CPU return
  ([`card-boot.md`](card-boot.md), stage 1).
- **A notification from another owner.** These are the application's reply
  (`ss_host_send`) and a renewed USB2 observation while output waits on the
  export lease. During startup the PMIC owner also notifies after each service
  step, because PMIC requests publish no completion of their own.
- **A deadline.** During startup this is a USB0 platform register hold. At other
  times it is the end of the session.

The DCD enabled the start-of-frame interrupt, which fires every 125 µs
microframe on a connected high-speed bus. No class here consumes it, so
[`tinyusb-a733-dcd.patch`](../../patches/tinyusb-a733-dcd.patch) now enables it
only through `dcd_sof_enable()`, when the stack has an SOF consumer.

Three bounded retries cover conditions that publish nothing:

- A provider health check that finds the clock, rail or PMIC metadata busy
  retries after 50 µs.
- A startup step that finds the rail ledger or a PMIC slot busy retries
  after 1 ms, or at the next PMIC step if that comes first.
- A rearm that the distributor defers (GICD_CTLR.RWP) retries every 10 µs.
  After 1 ms of deferral the owner stops with `USB0_STOP_IRQ`.

Under load, a burst that spends its 200 µs budget sleeps until 1 ms after the
burst began. This keeps the share that the one-tick yield gave same-core work.

[`checks/usb0-wait.py`](../../checks/usb0-wait.py) compiles the wait header and
the shared service loop against a model of the controller level and the
distributor. An idle host costs no wake in one second. A reply leaves within
200 µs of the application's answer. A build that restores the 1 ms sleep after
every burst fails the idle count.

## PMIC and power-domain service

[`a733_power_service_step()`](../../drivers/power/a733_power_domains.c) already
blocks idle work through the task wrapper. PMIC submissions call the kick bound
by `a733_pmic_bind_service()`. Power-domain row requests notify the same task;
row completion and supply changes invoke registered consumer wake callbacks.
The native notifier is `notify()` in
[`a733_power_domains_native.c`](../../drivers/power/a733_power_domains_native.c).
The OS patch also calls the SD readiness subscriber after publishing PMIC ready.

Active waits still spin. `advance()` polls PCK status for up to the provisional
`A733_POWER_PCK_SPIN_US` value of 50 µs after a command. Later service steps check
once per tick, strictly before the 10 ms command deadline. The static `pmic()`
helper repeatedly reads the clock between byte phases, for up to
`A733_POWER_PMIC_SPIN_US`, 1,000 µs per service step.

[`a733_pmic_work(now, &until)`](../../drivers/power/a733_pmic.c) already provides
a phase hold: two bit times for START/repeated START/STOP, or nine for a byte,
with a quarter-bit delay after an unfinished poll. The bounded loop in
`transfer()` advances ready phases and exits on the first unfinished phase.
The outer service helper supplies the clock spin. PMIC request completion
publishes `DONE` without a client notification callback.

The service exports rounded ticks, without an absolute next-wait API. An exact
helper must cover the byte-phase hold, supply verification time, command
deadline and session bound. Supply settling is 5,160 µs when required;
verification has a 100 ms budget after readiness. Preserve those bounds and
the existing ownership and retained-failure rules.

## Type-C and GPIO power

The provider poll ([`a733_typec.c`](../../drivers/usb/a733_typec.c)) records
when it next needs a poll (`wait_until`) and whether INT_N carries the event it
waits for (`wait_irq`). The OS tasks
([`typec-wait.h`](../../apps/os/typec-wait.h)) sleep on that and on these events:

- **The FUSB302 interrupt.** INT_N is PL9, an EINT at level low, as the vendor
  tree's `fusb302` node declares. GPIOL raises one level line, r_pio GIC SPI
  198, INTID 230. The handler masks the line and notifies both tasks. Before a
  wait with `wait_irq`, the provider clears PL9's pending bit
  (`a733_typec_native_irq_arm()`) and rearms the line. A level still low latches
  again at once, so the rearm delivers it.
- **Notifications.** The provider notifies the GPIO task of a VBUS command and
  of GPIO readiness. The GPIO task notifies the provider when it answers a
  command. The PMIC owner notifies the provider once, at readiness. A stop
  request notifies both.
- **Deadlines**, each capped at the service deadline, where the loop revokes
  the provider.

The provider waits as follows:

| State | Wait |
| --- | --- |
| LOOK, toggling | I_TOGDONE on INT_N, the one unmasked source. |
| MEASURE | The 100 µs comparator settle. |
| DEBOUNCE | The end of the 120 ms window; I_COMP_CHNG latches while masked, so one read then finds a change at any time in it. |
| RISE | STATUS0 every 5 ms until VBUSOK, inside the 10 ms progress lease that each read renews. |
| MONITOR | The next 5 ms status refresh, or INT_N. Consumers hold a 10 ms freshness lease. |
| VBUS command pending | The GPIO task's answer, or the 5 ms command bound. |
| PREPARE | 1 ms rechecks: clock, rail and PMIC requests publish no completion to this task. |
| Busy lock or publication | 50 µs. |
| OFF_RETAINED, UNCERTAIN | A stop request. |

The 2 ms service-gap limit is removed. A late poll only lengthens a hold that
is a minimum, or checks a limit at the poll: startup, rise and discharge. The
gap limit protected against stale monitoring while VBUS is sourced. The GPIO
task already gives that protection: it drops VBUS when `progress_until` or
`power_until` lapses, independently of the provider.

The 1 ms power-service bound was the GPIO task's polling cadence. The task now
sleeps until `a733_typec_native_power_next()`. While VBUS is on or commanded,
that is the earlier of the two leases. A pin write that found its lock busy
retries after 50 µs. Otherwise the task waits for an event. A revocation while
VBUS is on takes effect at the earlier of the next lease expiry (at most 10 ms)
and the provider's next refresh (at most 5 ms).

The pin manager now reads an EINT pin's level. The vendor GPIO read remuxes to
input only for a controller that sets `irq_read_needs_mux`
(`sunxi_pinctrl_gpio_get()` in `pinctrl-sunxi.c`), and neither A733 controller
description sets it. The board grants the bank-L EINT to the pin manager for
host workloads. A board run would confirm the level read.

[`a733-typec-native.py`](../../checks/a733-typec-native.py) runs the native
provider against a modeled FUSB302, TWI and pin controller, under a model of the
OS loop. In 100 ms of attached monitoring each task wakes 20 times, with 20
status refreshes. With an empty port neither task wakes. A restored one-tick
loop wakes the GPIO task 99 times in each case, which shows the count sees a
poll.

The USB2 host task had the same gap before its controller starts. While its
platform waits in ATTACH for the provider's first publication,
`a733_usb2_host_deadline()` returned 50 µs ahead, so an empty port woke the
task about 20,000 times a second. The task now sleeps until the platform
deadline. The provider's wait (`typec_host_notify()` in
[`typec-wait.h`](../../apps/os/typec-wait.h)) notifies it once when the first
publication appears and once when the provider is revoked.
[`check-native.py`](../../apps/usb-empty-fail/check-native.py) counts the
three owners' wakes over one modeled second and fails a build that polls.
On the board (port 3-1, TYPEC24 empty, entry `1796755470812831084-aaa770a3`) the
Type-C, GPIO power and host owners woke 1, 0 and 0 times in one second once the
provider waited on its toggle interrupt.

## Interrupt routes and remaining provider gaps

The pinned vendor device tree declares GPIOL SPI 198, S_TWI0 SPI 203 and S_TWI1
SPI 204: GIC interrupt IDs **230, 235 and 236**, respectively. The OS route table
in [`image-tables.c`](../../apps/os/image-tables.c) binds
230 to the Type-C provider. Both TWI adapters establish operation with
controller interrupts disabled, so an I2C transfer is still polled with task
yields.

The vendor PCK node declares no interrupt property. PCK-600 has mask/status
registers at offsets `0x030` and `0x038`; their A733 GIC wiring is unproven.
The vendor driver polls with a 10 ms bound. Neither the node nor the current
driver establishes that the hardware lacks interrupts. The provisional 50 µs
spin does not establish a qualified deadline-based retry cadence.

## Existing OS wait machinery

[`sunstone_deadline_wait_until()`](../../include/sunstone_deadline.h) waits for
an absolute microsecond deadline or notification. Each permanent owner registers
once and rechecks its device predicate after every wake. The service certificate
in [`services.c`](../../apps/os/services.c) authenticates the owner's actual
wait sequence and retains a bounded observation window after wake.
`board_service_blocked_until()` publishes the certificate. Its argument is a
hard cutoff: past it, a service that has not reported is stale at once. An
owner whose certificate is the end of its own wait uses
`board_service_blocked_wait()`, which adds the service's reporting window
after that end, so the owner can wake and report; the caller's own budget and
the session stay hard. The radio, the NPU owner and the application's waits
use it; audio, the headset, USB2, Type-C and USB0 pass budgets or the
session's deadline. A certificate does not prove device completion. The PMIC wrapper needs deadline registration before using
these certificates.

The supervisor has no exported earliest-expiry helper. Its next check must cover
service/certificate expiry, renewal, session cutoff and return deadlines.
[`cpu-return.c`](../../apps/os/cpu-return.c) publishes return claims and drives
[`quiesce.c`](../../apps/os/quiesce.c); those publications do not currently wake
the supervisor. Fault claims also run in contexts where task APIs are illegal.
A deferred wake path must respect those contexts. `sunstone_deadline_kick()`
only requests timer rearming and does not notify the supervisor.

The legacy [`a733_usb.c`](../../drivers/usb/a733_usb.c) diagnostic adapter
paces its reset holds and its diagnostic protocol loop with tick delays; its
image links no precise-deadline backend. These paths are separate from the
integrated native USB owner and remain physically unqualified.

## Pinned references

All archives below are cached under `~/.cache/sunstoneos/sources/`; their SHA-256
values match [`sources.lock.json`](../../sources.lock.json).

| Reference and location | Revision and SHA-256 |
| --- | --- |
| Vendor `sun60iw2p1.dtsi`, `gpu-power/arch/arm64/boot/dts/allwinner/`; PCK lines 745–756, GPIOL 1374–1385, S_TWI0/1 1956–1984, USB0 device controller 2434–2438 | Linux `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`; `1c7313f655bdc4d018201664adcb1fa1d100280388b8975e193ebbfc6ad4ddfa` |
| Vendor `pck600_domains.c`, `gpu-power/drivers/pm_domain/`; command and acknowledgement bound, lines 112–121 | Same Linux revision; `2d9c2b60b3b264d1732538815d12570e45386d30b280a1d0b4f5b9780bdc49ee` |
| Arm PCK-600 TRM, `gpu-isolation/pck600-trm.pdf`; section 4.2, pages 41–42 | `101150_0005_01_en-r0p5-issue01`; `32bd49afc93c0ecdb2b11663f73fbe90742203ac296a1d4aabb8172c3988e6ac` |
| A733 user manual, `camera-research/A733_User_Manual_V1.00.pdf`; sections 18.11.6.1 and 18.11.7, TWI interrupt enable and control registers | `d0dc4d615be00b76e3a0818d0818eff8f69ffa15`; `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d` |
| Board schematic, `board-documents/schematic-v1.2.pdf`; sheet 11, FUSB302 PL9 interrupt and PL8 switch enable | V1.2; `4e0e92afbb1cca97a9c8593b8f2679178d9738f242ea431ed3650e893fe28ed0` |
| Vendor `pinctrl-sunxi.c`, `pins/`; `sunxi_pinctrl_gpio_get()`, lines 2016–2031 | Same Linux revision; `3bc32a1fd6be151be68979a7c44fe400adb657f21cb66f4e043d31aea4273406` |
| Vendor `pinctrl-sun60iw2-r.c`, `board-kernel/`; `sun60iw2_r_pinctrl_data`, lines 228–238 | Same Linux revision; `431fac7b767f5be39015cdf67fdd3dec230cbc1ebeb2fa0c0de08ca0f6e223a1` |
| Linux `fusb302.c`, `usb2-research/drivers/usb/typec/tcpm/`; `fusb302_init_interrupt()` lines 361–381, `fusb302_set_toggling()` lines 549–566 | Not in `sources.lock.json`; `checks/a733-typec-native.py` snapshots it; `e971831f8ceb99eea845bf4b62814da8699aca2394c566f68b63b11092b6275c` |
