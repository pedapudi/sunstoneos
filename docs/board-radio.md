# Native board radio owner

The board radio owner (`apps/os/board-radio.c`, `apps/os/radio.h`, `apps/os/radio.c`, `apps/os/radio_profile.c`) binds [the radio station](radio-station.md) to the A733 OS providers, storage volume, CE entropy service, Wi-Fi credential store, and event-driven supervision. It is linked as an optional OS service (`OS_SERVICE_RADIO`) that starts lazily on the first network call, `ss_radio_status`, or Bluetooth open.

## Lazy bring-up and batched volume loading

At boot, `apps/os/main.c` creates the radio owner and network client tasks while leaving the radio hardware untouched. On the first open, `os_radio_bring_up()` reads six files from the storage volume in one `os_storage_read_files()` call so the radio's reads do not queue separately behind large application file reads on the storage worker, and all radio parsing stays on the radio task.

- `/sunstone/firmware/radio-profile.bin` (the 1,872-byte upload-form profile, version 8)
- Four firmware blobs (`/sunstone/firmware/fw_adid_8800d80_u02.bin`, `fw_patch_8800d80_u02.bin`, `fw_patch_table_8800d80_u02.bin`, `fmacfw_8800d80_u02.bin`), each verified by size and SHA-256 inside the firmware engine
- Optional `/sunstone/time` for the declared time server

Supervision windows for the radio owner and network client start only after the storage service's startup pass settles or when the radio opens (`OS_TASKS_AFTER_VOLUME`), so slow microSD fallback tuning never triggers a radio timeout. The owner borrows the shared `a733_native_usb` clock registry, counter, register mutex, pin manager, rail ledger, and PMIC provider without creating duplicate providers.

## Startup profile wire layout (1,872 bytes)

`os_radio_profile_runtime()` (`apps/os/radio_profile.c`) validates the upload-form scan profile (magic `0x3152464f52545353`, version `8`, 1,872 bytes), converts it to runtime version `7`, overwrites board- and boot-specific fields (handoff generation, topology identity, bus fabric, and owner tokens) from `include/a733_board.h` and `os_boot()`, sets the firmware bootstrap deadline to `now + 120 s` (`OS_RADIO_BOOTSTRAP_US`), and sets station startup and client deadlines to `OS_NO_DEADLINE_US`.

Versions 3 through 6 belonged to the retired FreeRTOS+TCP full-station profiles and remain defined solely so `board_radio_profile_network_valid()` refuses old files on disk at admission.

| Offset | Wire field | Validation rule |
| --- | --- | --- |
| `1336` | `uint16_t response_bytes` | Preserved fixed offset checked by `tools/radio_scan_prepare.py` and `tools/radio_result.py` |
| `1856` | `uint8_t network_dhcp` | `1` on stages 6, 7, and 8 (`ADDRESS`, `DATA`, `SERVE`), `0` on stages 0–3 and 5 |
| `1857` | `uint8_t network_dns[4]` | Optional IPv4 DNS server (all zero means unspecified) |
| `1861` | `uint8_t network_reserved[3]` | Byte 0 is the stage limit (`0`–`3` or `5`–`8`, stage 4 unassigned). Byte 1 is `1` on stages 5–8 (declaring unqualified bring-up CE entropy) and `0` otherwise. Byte 2 must be `0` |
| `1864` | `uint32_t address_timeout_ticks` | DHCP acquisition timeout in ms ticks (`0` when `network_dhcp == 0`, nonzero and `<= portMAX_DELAY / 2` when `1`) |
| `1868` | `uint32_t lease_cap_ticks` | Maximum DHCP lease lifetime in ms ticks (same bounds as above) |

The embedded `wifi` configuration inside the profile also carries `power_save` (`0` keeps the station awake, overridden if the application defines `ss_wifi`, see [radio-wifi.md](radio-wifi.md#power-save-is-the-openers-choice-and-off-by-default)) and `he` (`0` selects VHT by default), followed by two zero reserved bytes.

## Runtime identity, CE entropy ring, and polling loop

- **Platform chip ID.** `platform_id()` copies the four little-endian SoC identity words captured by EL3 boot into the runtime binding callback without issuing EL1 SID reads or secure monitor calls.
- **CE entropy ring.** On associating stages (5–8), the owner registers with [the CE owner](radio-entropy.md) (`os_ce_entropy_want`) and waits for `os_ce_entropy_ready()` (`>= 128` bytes). Before starting the network task, `address_refill()` fills a lock-free 16-word single-producer ring (`net_random[]`) from `os_ce_entropy_bytes()` (requiring at least 4 words ready before `aic8800_netdev_activate()`). An entropy failure closes admission and fails the station.
- **Advancing poll loop and event waits.** One call to `board_radio_poll()` repeats `a733_radio_poll()` while the controller, transport, platform, or station advances, stopping when a step waits, on any non-pending result, or after `BOARD_RADIO_POLL_BUDGET_US` (500 µs). Between passes, `board_radio_owner_wait()` blocks on INTID 194, task notifications, and the earliest transport/network/recovery deadline while certifying the wait to the supervisor (`board_service_blocked_wait`). A certificate refused because a short timer already matured is treated as ready work and does not fault the owner.
- **Stall watch and link recovery.** During active data exchanges, the CPU0 supervisor calls `board_radio_watch()` every ~20 ms to detect stalled transmit progress independently of the owner. On wireless link loss or failed join, `recover_poll()` tears down IPv4, retires keys, backs off with `wpa_supplicant` intervals, scans, and rejoins ([radio-service-stages.md](designs/radio-service-stages.md#link-loss-and-reassociation)).
- **Quiesce and fault isolation.** On OS stop (`os_radio_quiesce_poll()` in `apps/os/radio.c`), the owner waits for Bluetooth to close UART1, runs `a733_radio_stop()`, verifies `A733_STATION_DOWN`, wipes credentials (`os_wifi_card_release()`), and completes quiesce. If a fault occurs, `a733_radio_platform_retained_note()` records `SUNSTONE_CRUMB_FAIL_RADIO` in RTC breadcrumbs before clock retention, and a clean failure shutdown (`a733_radio_platform_clean()`) lets the board return the decoded radio record without resetting via watchdog.

## Host validation

[checks/board-radio.py](../checks/board-radio.py) compiles `apps/os/board-radio.c` with `SUNSTONE_A733_RADIO_IRQ` against `checks/board-radio.c`, `checks/board-radio-status.c`, a modeled network task over the real socket rings (`network/sockring.c`), and the real SDIO codec, Wi-Fi scan parser, and dispatcher (feeding genuine `SCANU_RESULT_IND` wire frames so beacon payload parsing matches the board). It verifies staged execution, RSN candidate filtering, credential erasure vs retained active transfers, link-loss recovery, profile fallback, last-join updates, and fault containment. Earlier host records live in `docs/evidence/board-radio.jsonl` (`tools/evidence.py table board-radio`).

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/board-radio.md#L188-L222)
