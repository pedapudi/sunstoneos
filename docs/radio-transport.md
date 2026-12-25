# Bounded SDIO radio transport

The AIC8800D80 SDIO transport (`include/aic8800_sdio_transport.h`, `drivers/net/aic8800_sdio_transport.c`) sits between the enumerated [SDIO card and controller](sdio.md) and the higher radio workers (firmware loader, runtime binding, Wi-Fi management, packet data, security, and passive dispatcher). It owns the 64-byte-aligned DMA command (`1,536` bytes) and receive (`57,344` bytes) buffers, executes one serialized step per poll, enforces deadlines, manages chip buffer credits and host-awake power control, and routes incoming records directly from its single receive loop.

Board runs on ports 3-1 and 3-3 exercise this transport through bootstrap, 200 MHz SDR104 operation, WPA2 association, 253.2 Mbit/s HTTP downloads, and SSH ([status/radio.md](status/radio.md)). Card-interrupt delivery after an empty status read remains an open board qualification item (`checks/event-misc-sdio.py --transport-only`).

## Initialization and function setup

`aic8800_transport_init()` requires zeroed private storage, a ready `sdio_card`, `AIC8800_TRANSPORT_D80_BOOTSTRAP`, at least two SDIO functions with function 2 matching `c8a1:0182` (the board's function 1 reports `c8a1:0082`, and all SDIO I/O runs on function 1 per [aicsdio.c][sdio]), 512-byte block capability, and multi-block support. `aic8800_transport_init_refusals()` returns a bitmask naming any failing prerequisite.

`aic8800_transport_setup()` configures function 1 via CMD52 while preserving unrelated bits in shared CCCR registers. Original values are retained for diagnostics.

| Step | Register | Behavior |
| --- | --- | --- |
| Function-1 block size | FBR `0x110`–`0x111` | Read prior size, write 512, and read back both bytes |
| Enable function 1 | CCCR `0x02` (`IOEx`), `0x03` (`IORx`) | Set bit 1, preserving other bits, and poll `IORx` bit 1 within the enable timeout |
| Chip setup registers | Function 0 `0xf2`, `0xf1` | Write `0x7f` to `0xf2`. Either keep `0xf1` (`AIC8800_PAD_KEEP`) or write `0x80` (`AIC8800_PAD_WRITE_80`) |
| Pad settling | Timer wait | Wait at least 1 ms |
| Disable byte mode | Function 1 `0x07` | Write `1` |
| Interrupt enables | CCCR `0x04` (`IEN`), Function 1 `0x00` | Read-modify-write mask `0x07` on both |
| Initial wake | Function 1 `0x02`, `0x01` | Write `0x11` to reg 2 and poll reg 1 bit 4 (up to 10 reads 200 µs apart across 20 writes 100 µs apart, about 42 ms) |

Setup performs no rollback on error. Any failed register write retains card and transport ownership until external shutdown or reset.

## Bootstrap identity exchange

`aic8800_transport_read_identity()` requires `READY` state and an explicit `struct aic8800_identity_admission` naming the fixed write (`0x40500058 = 0x40`) with a nonzero record ID, awake attestation, and no outstanding debug commands. Polling runs four ordered steps using [the identity codec](radio-codec.md).

1. Send the padded 512-byte CMD53 setup write (`0x0402`) to fixed function-1 FIFO address `0x10` and await write confirmation `0x0403`.
2. If `AIC8800_PAD_WRITE_80` was selected, restore function-0 `0xf1` to `0` and wait 1 ms.
3. Read chip word `0x40500000` and subrevision word `0x00000004` via confirmed CMD53 requests.
4. Decode revision, subrevision, and H-variant flags into `transport.identity` and enter `AIC8800_TRANSPORT_COMPLETE`.

## FIFO transfers, aggregates, and soft interrupts

Every command write polls function-1 credit register `0x03` (each unit represents 1,536 bytes, strict less-than check) before issuing a fixed-address CMD53 write to FIFO `0x10`.

Receive polling reads function-1 status register `0x04`. If bit `0x80` (soft interrupt) is set, the transport reads function-1 register `0x01`, writes it back with bit 0 cleared, and still decodes the low seven bits of the saved status. The low seven bits encode either a block count up to 112 blocks (`112 × 512 = 57,344` bytes, `AIC8800_TRANSPORT_RX_BYTES`), a short function-2 count when bit 3 is set above the byte-mode code, or byte mode (`120`, reading word count from register `0x05`, at most 512 bytes).

One CMD53 from fixed FIFO address `0x0f` reads the entire reported aggregate into `rx[]`, matching the vendor's single `sdio_readsb` call ([sdio_io.c][io]). The configured command timeout scales by one timeout per started 4,096 bytes of transfer.

## Host-awake power control and data flow control

The transport implements the vendor's `CONFIG_SDIO_PWRCTRL` state machine for the AIC8800D80.

- **Runtime handoff.** Once the runtime receives and any early binding confirms, the transport executes the vendor transition (`4` to F1 reg 2, `1` to F1 reg 7, `0x11` to F1 reg 2, 5 ms wait, read F1 reg 1) before permitting Wi-Fi management startup.
- **Sleep and wake.** After 30 ms (`POWER_IDLE_MS`) with no pending bus transfer, no outstanding command or EAPOL confirmation, and no unread receive data, the transport writes `0x02` to F1 reg 2 so the chip interface can sleep. Before the next transmit or after handling received frames, it wakes the chip by writing `0x11` to F1 reg 2 and polling reg 2 until bit 0 clears (up to 50 reads 200 µs apart, counting misses in `power.missed`).
- **Data credit reserve and cap.** Before each data aggregate write, the transport reads F1 reg 3 directly without caching counts across transfers. It reserves 2 buffers (`DATA_RESERVE`) for commands and holds ordinary data when `credit_pool - credit_read >= AIC8800_FRAME_CAP` (64 buffers in use, one A-MPDU window). Urgent frames (ARP, ICMP, TCP ACKs marked `ahead`) bypass the 64-frame cap while still honoring the 2-buffer reserve. At the reserve, retries follow the vendor backoff (200 µs for 29 reads, 2 ms through 39, then 10 ms), interrupted immediately by a received frame or urgent frame.
- **Stall probe and recoverable link loss.** If a data frame waits at the reserve or frame cap for `AIC8800_PROBE_AFTER_MS` (100 ms), the transport runs a one-time probe reading F1 regs 1–4, issuing a wake (`0x11`), rereading regs 1–4, and sending `MM_GET_STA_INFO_REQ`. If the frame later hits its deadline after the firmware answered that liveness probe, the transport sets `data_link_lost` so the owner can disconnect and reassociate cleanly while keeping the transport alive. If the firmware did not answer, the transport faults.

## Single receive loop, callbacks, and event planning

The transport advances all attached workers inside `aic8800_transport_poll()` (or `aic8800_transport_poll_at(t, now)` when the owner already read the clock). Every poll that changes state, completes a bus step, or advances the receive cursor increments `progress`, so owners can repeat advancing polls within a bounded budget and block when idle.

Incoming records in `rx[]` are dispatched directly in order without extra intermediate copies.

- **Protocol confirmations.** Directed to the firmware loader, runtime binding, Wi-Fi management, security worker, or data TX confirmation handler (`aic8800_data_tx_cfm`) according to each worker's active state.
- **Ethernet frames.** Decoded in place by `aic8800_data_rx()` and handed directly to the callback registered with `aic8800_transport_set_rx()` (or to the RSN supplicant for EAPOL). If the access point's first EAPOL message arrives between the connect indication and supplicant attachment, the transport stores it in `early_eapol[]` and replays it when security attaches.
- **Events and diagnostics.** When a [passive dispatcher](radio-dispatch.md) is attached, scan results, station indications, and unclaimed EAPOL frames go to `dispatch_event`, while firmware prints, unsupported data, and unclaimed control messages go to `dispatch_record`. A full 4-slot event queue sets `rx_paused`, halting aggregate advancement until `aic8800_dispatch_take_event()` frees a slot. Without a dispatcher, unmatched records go to `aic8800_transport_set_unclaimed()`.

For event-driven owners, `aic8800_transport_card_interrupt()` marks an interrupt wake, `aic8800_transport_event_work()` reports immediate pending work, and `aic8800_transport_event_deadline()` returns the earliest credit, power-sleep, or protocol timer deadline. `aic8800_transport_attachment_ready()` reports a drained idle boundary safe for attaching security or network state.

## Fault retention, evidence, and pinned references

An expired command or transfer deadline, backwards clock, malformed active confirmation, or unrecovered bus error transitions to `AIC8800_TRANSPORT_FAULT`, records `fail_site`, stops every attached worker and `sunxi_sdio`, and refuses all further backend access. A queued frame can expire on its own while waiting for chip buffers. The stall probe above distinguishes recoverable link loss from an unresponsive chip. Host sanitizer evidence lives in `docs/evidence/radio-transport.jsonl` (`tools/evidence.py table radio-transport`), and board results live in `docs/evidence/radio.jsonl`.

All vendor references below come from `linux-orangepi` revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`.

| Reference | SHA-256 |
| --- | --- |
| `bsp/drivers/net/wireless/aic8800/aic8800_bsp/aicsdio.c` | `f08bcfa63f9b7226f4b26832ee9b6088c057fd5ee06389f3ad872f13f9246f0c` |
| `bsp/drivers/net/wireless/aic8800/aic8800_bsp/aicsdio.h` | `af520385376df1843a6e24c01cc7128a151b148fea18d73c0d20f1a345bc6571` |
| `bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.c` | `43439d69cd1c3f537ee90f50d4bc52d2a54379f41092f625ded080daacf7de6e` |
| `bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.h` | `9f72ebdd743ac0af134df50ebc36ea25876b9a361a89b82e17a4a8c2e4d918b3` |
| `bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_8800d80.c` | `fcf647395a7f007f22cd19f4e15dcc821e924da55b72528395a9972e5c6290e8` |
| `drivers/mmc/core/sdio_io.c` | `2f9db1b81f01d359faa689fb7609c04d6a9fdd7d833d16e201f74d7201e51e44` |

[aic_bsp_driver.h](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.h)

[sdio]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aicsdio.c
[io]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/drivers/mmc/core/sdio_io.c
