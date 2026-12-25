# Native radio receive dispatcher

The receive dispatcher (`include/aic8800_dispatch.h`, `drivers/net/aic8800_dispatch.c`) is a passive FIFO sink attached to an AIC8800D80 [SDIO transport](radio-transport.md) once the runtime starts. It decouples asynchronous firmware events (scan results, station link indications, and unclaimed EAPOL frames) and unsolicited diagnostics (firmware print records, unsupported data frames, and unclaimed control messages) from the transport's single receive loop so stray records cannot stall network traffic.

## Attachment and passive FIFO architecture

`aic8800_dispatch_init()` attaches a zeroed `struct aic8800_dispatch` to a `RUNTIME`-state transport with no pending host request and a `SUNXI_SDIO_READY` controller, verifying disjoint storage. Attachment installs three hooks on the transport (`dispatch_event`, `dispatch_record`, and `dispatch_event_full`) and remains pinned for the transport's lifetime. `aic8800_dispatch_poll()` advances the underlying transport and propagates any transport fault into `d->faulted`.

Inside the transport's single receive loop, each decoded record follows a fixed priority order.

| Record class | Handling |
| --- | --- |
| Active command confirmation | Consumed by the waiting runtime, Wi-Fi, or security worker |
| EAPOL accepted by active supplicant | Delivered directly to the RSN supplicant ([radio-security.md](radio-security.md)) |
| Validated ordinary Ethernet frame | Delivered in place to the transport `rx_cb` callback ([radio-data.md](radio-data.md)) |
| Scan result, station event, or unclaimed EAPOL | Copied into the 4-slot `events[]` FIFO via `aic8800_dispatch_push_event()` |
| Firmware print, unsupported data, unclaimed or malformed-unclaimed control | Copied (up to 4,096 bytes) into the 4-slot `records[]` diagnostic FIFO via `aic8800_dispatch_push_record()` and retired |

## Event backpressure and diagnostic retirement

- **Event FIFO (`AIC8800_DISPATCH_EVENTS = 4`).** Each copied `struct aic8800_dispatch_event` carries a monotonic `sequence`, the active `association_generation`, validated metadata (with raw pointers nulled because payload bytes now live inside `payload[1514]`), and payload length. When all four slots are full, `dispatch_event_full()` returns true and the transport sets `rx_paused`, halting further receive reads while deadlines keep advancing. Calling `aic8800_dispatch_take_event()` copies out the oldest event, zeroes its slot, and clears `rx_paused`. Queued events remain readable after a fault so the owner can inspect a terminal disconnect indication.
- **Diagnostic FIFO (`AIC8800_DISPATCH_RECORDS = 4`).** Each `struct aic8800_dispatch_record` stores up to `AIC8800_DISPATCH_RECORD_BYTES` (4,096 bytes) and sets `truncated` if the original record was longer. If all four diagnostic slots are occupied, new diagnostic records still retire and increment the saturating `discarded_diagnostics` counter so unsolicited firmware prints never block data traffic. The dispatcher also tracks the last eight unclaimed message IDs in `recent_ids[8]`, total `retired_records`, and `unclaimed_scan_results` (`0x1004` records retired without an event). Diagnostic payloads are never printed because raw radio frames can carry sensitive data.

## Unambiguous claim checking

Before retiring an unclaimed control message, the transport queries `aic8800_runtime_takes()`, `aic8800_security_takes()`, and `aic8800_wifi_takes()` so no message belonging to a waiting operation can be discarded. Each worker's response handler uses the exact same predicate. A malformed inner message retires as `AIC8800_DISPATCH_MALFORMED_UNCLAIMED` only when its outer boundary and header fields prove no active operation owns it. Truncated outer records, ambiguous headers, and malformed active confirmations fault the transport immediately without searching for a guessed next header.

## Host model and protocol references

[cmake/radio-dispatch.cmake](../cmake/radio-dispatch.cmake) builds the `radio-dispatch-model` QEMU target via [cmake/radio-model.cmake](../cmake/radio-model.cmake) and `checks/aic8800-dispatch.c` over the real FreeRTOS kernel, radio drivers, and modeled SDIO registers. It verifies retirement of foreign or duplicate scan and station indications ahead of a pending scan confirmation, ordered 5-event backpressure across the 4-slot queue, ownership checks, and terminal fault retention on malformed confirmations.

All protocol references come from `linux-orangepi` revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`.

| Reference | SHA-256 | Relevant behavior |
| --- | --- | --- |
| [SDIO receive](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/aicwf_txrxif.c) | `2c22a400aa25e38fa908d0f43313081811aa8b988641464555ed1643585e8ce4` | Record extents, subtype dispatch, and advancement |
| [Command manager](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/rwnx_cmds.c) | `41e06e13c9ad59c244710c89abd9fd53d665739744f73323e8ed9297c11bc71a` | Waiting-command confirmation correlation |
| [Message handlers](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/rwnx_msg_rx.c) | `9eed44d33b2f6241171e47648ba67e5d193d0e54558fa9f878e8821afe8f9f2b` | Asynchronous handlers and firmware-print separation |
