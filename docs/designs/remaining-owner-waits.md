# Remaining device-owner waits

Status is **implemented and host-tested for USB0, Type-C, and GPIO power**, with empty-port Type-C/GPIO/USB2 wake counts verified on board 3-1 (`1796755470812831084-aaa770a3`). Active attached Type-C, USB0, PMIC, and supervisor wake rates remain unmeasured on hardware. This design covers the core-0 PMIC, USB0, Type-C, GPIO power, and supervisor tasks assembled in [`apps/os/main.c`](../../apps/os/main.c).

## Idle wake rates and startup

Nominal idle wake rates derive from source inspection under the 1 kHz tick in [`FreeRTOSConfig.h`](../../include/FreeRTOSConfig.h). USB0 starts at every boot with its interrupt routed in [`image-tables.c`](../../apps/os/image-tables.c). Type-C and GPIO power start sleeping on `os_service_await(OS_SERVICE_USB_HOST)` and touch no hardware until USB host opens, reading board constants from [`include/a733_board.h`](../../include/a733_board.h).

| Task | Wait mechanism | Nominal idle timeout wakes/s |
| --- | --- | --- |
| PMIC (`pmic()`) | `ulTaskNotifyTake()` with `a733_power_service_step()` delay | 2 (500 ms idle cap) |
| USB0 (`board_usb0_task()`) | MUSB IRQ, notifications, startup register hold ([USB0 device owner](#usb0-device-owner)) | 0 |
| Type-C (`typec()`) | PL9 IRQ, notifications, provider deadline ([Type-C and GPIO power](#type-c-and-gpio-power)) | 0 empty port (200 nominal while attached) |
| GPIO power (`power()`) | Notifications and earliest VBUS lease expiry | 0 empty port |
| Supervisor (`supervise()`) | Precise 20 ms deadlines ([supervisor events](supervisor-events.md)) | 50 |

## USB0 device owner

The USB0 owner ([`apps/os/usb0.c`](../../apps/os/usb0.c), [`apps/os/usb0-wait.h`](../../apps/os/usb0-wait.h)) sleeps until one of three events.

- **MUSB interrupt (GIC SPI 156, INTID 188).** The handler masks the level line and notifies the owner, which drains controller status and rearms the line only after an idle pass. [`tinyusb-a733-dcd.patch`](../../patches/tinyusb-a733-dcd.patch) disables the 125 µs Start-of-Frame interrupt unless `dcd_sof_enable()` is requested.
- **Notifications.** Application replies (`ss_host_send`) and startup PMIC step notifications wake the owner.
- **Bounded retries.** Busy metadata retries at 50 µs, busy startup rail/PMIC slots at 1 ms, and deferred GIC rearm (`GICD_CTLR.RWP`) every 10 µs up to 1 ms (`USB0_STOP_IRQ`). Bursts exhausting their 200 µs slice yield until 1 ms after burst start to preserve core-0 sharing.

[`checks/usb0-wait.py`](../../checks/usb0-wait.py) verifies zero idle wakes in 1 s, sub-200 µs reply latency, and failure if 1 ms polling returns.

## PMIC and power-domain service

[`a733_power_service_step()`](../../drivers/power/a733_power_domains.c) wakes on PMIC kicks (`a733_pmic_bind_service()`) and power-domain requests, invoking consumer callbacks (`a733_power_domains_native.c`, including `os_sd_pmic_ready`). However, active transitions still spin inside `advance()` (up to 50 µs `A733_POWER_PCK_SPIN_US` for PCK status, then tick-paced up to 10 ms) and `pmic()` (up to 1,000 µs `A733_POWER_PMIC_SPIN_US` between S_TWI0 byte phases). `a733_pmic_work(now, &until)` already computes exact phase holds, though the service currently exports rounded ticks without an exact next-deadline helper covering the 5,160 µs settle wait and 100 ms verification budget.

## Type-C and GPIO power

[`drivers/usb/a733_typec.c`](../../drivers/usb/a733_typec.c) publishes `wait_until` and `wait_irq`, and [`apps/os/typec-wait.h`](../../apps/os/typec-wait.h) sleeps on FUSB302 `INT_N` (PL9 low-level EINT, GIC SPI 198, INTID 230), cross-task notifications (VBUS commands/replies, PMIC ready, stops), and deadlines. Before waiting with `wait_irq`, the provider clears PL9 pending status (`a733_typec_native_irq_arm()`) and rearms INTID 230. Busy pin/ledger locks retry at 50 µs, and 100 consecutive pending distributor disables revoke the provider (`checks/typec-wait.py`).

| Provider state | Wait condition |
| --- | --- |
| `LOOK` (toggling) | `I_TOGDONE` on `INT_N` |
| `MEASURE` / `DEBOUNCE` | 100 µs comparator settle / 120 ms window (`I_COMP_CHNG` latches while masked) |
| `RISE` / `REOFF` | Poll `STATUS0` every 5 ms within 10 ms lease / up to 650 ms for VBUS low |
| `MONITOR` | Refresh publication every 5 ms or on `INT_N` (reread status every 50 ms when `INT_N` high, 10 ms consumer lease) |
| `VBUS` pending / `PREPARE` / lock busy | 5 ms command bound / 1 ms recheck / 50 µs retry |
| `OFF_RETAINED`, `UNCERTAIN` | Stop request only |

The GPIO power task sleeps until `a733_typec_native_power_next()` (earliest of `progress_until` and `power_until` while VBUS is active, else event-only) and independently drops VBUS on lease expiry, eliminating the old 2 ms service-gap limit and 1 ms poll. Because A733 pin controllers do not set `irq_read_needs_mux`, the pin manager reads PL9's level directly without remuxing (pending board confirmation).

The USB2 host task now sleeps during `ATTACH` until `typec_host_notify()` signals the first Type-C publication or revocation, eliminating its former 20,000/s 50 µs poll. Host tests [`checks/a733-typec-native.py`](../../checks/a733-typec-native.py) and [`apps/usb-empty-fail/check-native.py`](../../apps/usb-empty-fail/check-native.py) verify zero empty-port timed wakes and at most 21 timed wakes per 100 ms attached. On board 3-1 with `TYPEC24` empty (`1796755470812831084-aaa770a3`), Type-C, GPIO power, and USB2 host woke 1, 0, and 0 times in 1 s.

## Remaining provider gaps and OS wait machinery

- **Unwired interrupts.** Device tree declares S_TWI0 SPI 203 (INTID 235) and S_TWI1 SPI 204 (INTID 236), though both PMIC and Type-C TWI adapters still poll with interrupts disabled. PCK-600 exposes mask/status offsets `0x030`/`0x038`, while its GIC wiring on A733 is unproven and the vendor polls up to 10 ms.
- **Supervision certificates.** Owners use [`sunstone_deadline_wait_until()`](../../include/sunstone_deadline.h) and publish wait certificates via [`apps/os/services.c`](../../apps/os/services.c) (`board_service_blocked_until()` for hard cutoffs, `board_service_blocked_wait()` adding reporting margin). The PMIC wrapper still needs deadline registration to issue certificates. Supervisor return/fault wakes from [`apps/os/cpu-return.c`](../../apps/os/cpu-return.c) and [`quiesce.c`](../../apps/os/quiesce.c) remain open because fault paths run in non-task contexts. Legacy [`drivers/usb/a733_usb.c`](../../drivers/usb/a733_usb.c) retains tick delays.

## Pinned references

Cached under `~/.cache/sunstoneos/sources/` matching [`sources.lock.json`](../../sources.lock.json) (Linux revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` where noted).

| Reference | Revision and SHA-256 |
| --- | --- |
| `sun60iw2p1.dtsi` (PCK lines 745–756, GPIOL 1374–1385, S_TWI0/1 1956–1984, USB0 2434–2438) | Linux `2ac08e8c…`, `1c7313f655bdc4d018201664adcb1fa1d100280388b8975e193ebbfc6ad4ddfa` |
| `pck600_domains.c` (lines 112–121) | Linux `2ac08e8c…`, `2d9c2b60b3b264d1732538815d12570e45386d30b280a1d0b4f5b9780bdc49ee` |
| Arm PCK-600 TRM (§4.2, pp. 41–42) | `101150_0005_01_en-r0p5-issue01`, `32bd49afc93c0ecdb2b11663f73fbe90742203ac296a1d4aabb8172c3988e6ac` |
| A733 User Manual V1.00 (§§18.11.6.1, 18.11.7) | `d0dc4d615be00b76e3a0818d0818eff8f69ffa15`, `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d` |
| Board schematic V1.2 (sheet 11, FUSB302 PL9/PL8) | V1.2, `4e0e92afbb1cca97a9c8593b8f2679178d9738f242ea431ed3650e893fe28ed0` |
| `pinctrl-sunxi.c` (`sunxi_pinctrl_gpio_get()`, lines 2016–2031) | Linux `2ac08e8c…`, `3bc32a1fd6be151be68979a7c44fe400adb657f21cb66f4e043d31aea4273406` |
| `pinctrl-sun60iw2-r.c` (`sun60iw2_r_pinctrl_data`, lines 228–238) | Linux `2ac08e8c…`, `431fac7b767f5be39015cdf67fdd3dec230cbc1ebeb2fa0c0de08ca0f6e223a1` |
| Linux `fusb302.c` (`fusb302_init_interrupt` 361–381, `fusb302_set_toggling` 549–566) | Snapshotted by `checks/a733-typec-native.py`, `e971831f8ceb99eea845bf4b62814da8699aca2394c566f68b63b11092b6275c` |
