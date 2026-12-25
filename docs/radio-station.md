# One native task owns radio startup and the network

The radio station driver (`include/a733_radio.h`, `drivers/net/a733_radio.c`) composes the entire AIC8800D80 stack under one serialized FreeRTOS owner task, spanning [platform](radio-platform.md), [SDIO transport](radio-transport.md), [firmware loader](radio-firmware.md), [runtime](radio-runtime.md), [passive dispatcher](radio-dispatch.md), [Wi-Fi management](radio-wifi.md), [packet worker](radio-data.md), [RSN security](radio-security.md), and the embedded [network task](network-task.md) (`aic8800_netdev`).

Board runs execute this driver on every OS Wi-Fi and Bluetooth boot ([status/radio.md](status/radio.md)). Host composition is checked by [checks/a733-radio.c](../checks/a733-radio.c).

## Startup state graph and deadlines

`a733_radio_init()` initializes a zeroed `struct a733_radio` over an unstarted `a733_radio_platform`, verifying disjoint storage for the station, platform, shared providers, and all four firmware blobs. `a733_radio_init_bootstrap()` builds the same firmware/runtime/dispatcher graph without Wi-Fi management, security, or networking.

Calling `a733_radio_poll()` from the owner task advances the internal startup stages in order.

1. `PLATFORM` advances `a733_radio_platform_poll()` through rail checks, PM1 power-on, SDIO enumeration, and SDR104 speed selection. When `four_bit` was requested, the station refuses any card that settles below 4 bits and 25 MHz before borrowing it. If `config.enumeration_only` is set (without `identity_only` or `firmware_only`), polling stops at `A733_STATION_ENUMERATED`.
2. `ADOPT` and `SETUP` initialize the SDIO transport and configure function 1.
3. `IDENTITY` executes the fixed bootstrap write and chip-ID reads (stopping at `ENUMERATED` when `identity_only` is set).
4. `FIRMWARE` verifies SHA-256 digests, uploads Bluetooth and Wi-Fi images, and awaits `START_CONFIRMED` (stopping at `ENUMERATED` when `firmware_only` is set so a UART Bluetooth client can hold the module).
5. `START_RUNTIME` and `DISPATCH` attach the runtime binding worker and passive dispatcher.
6. `WIFI` and `DATA` (skipped in bootstrap-only mode) run Wi-Fi management startup and attach the packet worker, reaching `A733_STATION_MANAGEMENT`.

Bring-up through `START_CONFIRMED` is bounded by `config.bootstrap_deadline` (120 s in the OS image). Once firmware starts, `s->deadline` becomes `A733_RADIO_NO_DEADLINE`, and every later operation (scan, connect, disconnect, security, stop) uses the deadline supplied by its caller.

## Embedded network task, recovery, and pre-network frames

`a733_radio_start_network()` activates `aic8800_netdev` on the same owner task (available only in builds with `SUNSTONE_A733_RADIO_IRQ`). Each `a733_radio_poll()` in `NETWORK` runs one `aic8800_netdev_poll_at()` pass and records `net_calls` and `net_us` for profiling.

- **Parking and link-loss recovery.** `a733_radio_park_network()` stops network passes and returns the station to `MANAGEMENT` once the last transfer leaves. The owner uses `a733_radio_link_down()`, `a733_radio_retire_security()`, `a733_radio_finish_security()`, `a733_radio_rearm_security()`, and `a733_radio_resume_network()` to tear down IPv4 and keys, reassociate, and resume networking after a wireless link loss ([board-radio.md](board-radio.md)).
- **Pre-network data discard.** Between controlled-port authorization and `a733_radio_start_network()` (or while parked), an access point can deliver broadcast frames such as ARP. In `MANAGEMENT` and `BOOTSTRAP`, the transport counts and discards ordinary data frames (`discarded_data`) so they cannot stall receive parsing before network activation. EAPOL remains routed to the supplicant.

<a id="a-bluetooth-client-shares-the-firmware-generation"></a>

## Shared Bluetooth generation, faults, and orderly stop

Because the firmware upload loads the Bluetooth patches first, a full Wi-Fi station also boots the Bluetooth controller. `a733_radio_bootstrap()` reports the borrowed firmware `generation` once the runtime is ready (`BOOTSTRAP`, `MANAGEMENT`, or `NETWORK`) so a Bluetooth owner can run UART1 HCI across Wi-Fi associations and recoveries without polling the station.

- **Fault isolation.** Any platform, transport, protocol, or external (`a733_radio_fail()`) failure records `fail_line`, `fail_stage`, and `fail_detail`, stops `sunxi_sdio` and `netdev`, calls `a733_radio_platform_retain()` (running failure shutdown and SDC1 containment), and stays `A733_STATION_FAILED` until the next boot. Other OS services keep running.
- **Orderly stop and Bluetooth release.** `a733_radio_stop()` closes admission under one absolute deadline and advances `a733_radio_platform_poll()` until `A733_STATION_DOWN` (all shutdown readbacks matched) or fault. When Bluetooth shares the module, `a733_radio_stop_held()` holds power while Bluetooth closes HCI connections, `a733_radio_stop_release()` permits physical shutdown, and `a733_radio_peer_stopped()` confirms PM2 reset when a Bluetooth stop contract was supplied ([radio-platform.md](radio-platform.md#shutdown-reads-back-every-step)).

## Host validation

[checks/a733-radio.c](../checks/a733-radio.c) composes the real platform, PMIC, rail, pin, clock, SDIO, card, and station workers under FreeRTOS against modeled MMIO registers. It verifies startup handoffs, refusal of `start_network` without `SUNSTONE_A733_RADIO_IRQ`, guard failure while a frame is in flight, alias and wrong-task refusal, and discarding a pre-network broadcast ARP frame before network activation. Earlier session recovery host records are preserved under `docs/evidence/radio-session.jsonl` (`tools/evidence.py table radio-session`).

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/radio-station.md#L162-L167)
