# SDIO radio identity codec

The AIC8800D80 SDIO codec (`include/aic8800_sdio_codec.h`, `drivers/net/aic8800_sdio_codec.c`) serializes the fixed bootstrap setup write and chip-identity read requests, exports the shared D80 command header and CRC-8 helpers, and decodes control responses from a receive buffer. It allocates no memory, performs no I/O, and holds no global state. The [SDIO transport](radio-transport.md) uses it during bootstrap and runtime, which are exercised on the board and verified on the host by `checks/aic8800-sdio-codec.py`.

## Command and response wire layouts

All multi-byte fields use little-endian byte order, and buffers need no word alignment.

Host commands ([vendor command serializer][commands]) consist of a 4-byte SDIO transport header, a 4-byte zero dummy word, an 8-byte firmware message header, and the request parameters. `aic8800_sdio_header_crc()` computes the D80 CRC-8 over bytes 0 to 2 (polynomial `0x107`, initial value 0, no bit reflection, no final XOR). `aic8800_sdio_command_header()` writes the 16-byte command header for any message ID and parameter length, deriving the destination task as `id >> 10` and setting the source task to 100 (`DRV_TASK_ID`). The firmware, runtime, Wi-Fi, and security workers all share this helper.

| Identity read offset | Field |
| --- | --- |
| 0–1 | Outer payload length `16` (bytes after the 4-byte header) |
| 2 | Command type `0x11` |
| 3 | CRC-8 of bytes 0–2 |
| 4–7 | Zero dummy word |
| 8–9 | Message ID `0x0400` (`DBG_MEM_READ_REQ`) |
| 10–11 | Destination task `1` (`TASK_DBG`) |
| 12–13 | Source task `100` (`DRV_TASK_ID`) |
| 14–15 | Parameter length `4` |
| 16–19 | Target radio address (`0x40500000` for chip ID, `0x00000004` for subrevision) |

Control responses ([vendor receive path][receive]) use a 4-byte outer header followed by a 12-byte message header and parameters.

| Control response offset | Field |
| --- | --- |
| 0–1 | Outer payload length (bytes after the 4-byte header) |
| 2 | Control subtype (bit 7 is ignored, matching the vendor driver) |
| 3 | Unspecified receive byte (left uninterpreted) |
| 4–5 | Message ID (`0x0401` for read confirmation, `0x0403` for write confirmation) |
| 6–9 | Dummy destination and source identifiers (left uninterpreted) |
| 10–11 | Parameter length (at most `1024`, `AIC8800_SDIO_MAX_PARAMETERS`) |
| 12–15 | IPC pattern word (left uninterpreted) |
| 16 onward | Parameters (for read/write confirmations, 4-byte address then 4-byte value) |

Each decoded record consumes `4 + ((payload + 3) & ~3)` bytes. Both read and write confirmations require at least 8 parameter bytes, allowing longer confirmations as the vendor command manager does. Trailing bytes, alignment padding, receive byte 3, dummy routing IDs, and the IPC pattern word have no checked invariant in the vendor source and are never rejected by invented rules.

## Fixed bootstrap setup write

`aic8800_sdio_encode_bootstrap_setup()` encodes a single 24-byte `DBG_MEM_WRITE_REQ` (`0x0402`) writing `0x40` to radio address `0x40500058` (outer length 20, parameter length 8). It takes no address or value arguments, preventing arbitrary memory writes through the bootstrap API.

`aic8800_sdio_decode_bootstrap_setup_response()` matches write confirmation `0x0403` with at least 8 parameter bytes and copies the address and value fields into `struct aic8800_sdio_response`. Because the vendor driver discards those fields without verifying echo semantics, the decoder accepts any values and relies on the transport's exclusive single-command ownership for correlation.

## Buffer ownership, return codes, and identity decoding

Every encoder and decoder rejects NULL pointers, overlapping input/output buffers, and overflowing spans without modifying caller output. Borrowed pointers in `struct aic8800_sdio_response` (`record` and `parameters`) stay valid only while the caller's receive buffer remains unchanged, so callers must copy bytes before reusing the buffer.

| `enum aic8800_codec_result` | Meaning and output behavior |
| --- | --- |
| `AIC8800_CODEC_OK` | Complete confirmation matches the expected identity address or setup write ID |
| `AIC8800_CODEC_UNRELATED` | Valid control record for another message or address, returned as a borrowed view for dispatch |
| `AIC8800_CODEC_END` | Zero outer length marks the end of the SDIO aggregate, output unchanged |
| `AIC8800_CODEC_UNSUPPORTED` | Data record (bit `0x10` clear in byte 2) uses data framing, output unchanged |
| `AIC8800_CODEC_TRUNCATED` | Input buffer lacks the declared record bytes, output unchanged |
| `AIC8800_CODEC_MALFORMED` | Message header or parameter length violates the checked format, output unchanged |
| `AIC8800_CODEC_INVALID` | Invalid selector, NULL pointer, overflowing span, or aliased input/output, output unchanged |

`aic8800_sdio_identity()` combines two confirmed read responses (`0x40500000` and `0x00000004`) using scalar fields only, producing `struct aic8800_radio_identity` per [vendor identity definitions][identity-definitions] and [bootstrap logic][bootstrap]. Revision is `(chip_word >> 16) & 0x3f`, the H-variant flag requires bits 22 and 23 both set (`((chip_word >> 16) & 0xc0) == 0xc0`), subrevision is `(uint8_t)(subrevision_word >> 4)`, and `known_revision` is set only for vendor revision codes `1`, `3`, `7`, or `15`.

## Host validation and pinned references

[checks/aic8800-sdio-codec.py](../checks/aic8800-sdio-codec.py) verifies the pinned vendor source hashes, extracts the vendor CRC function outside Git, and runs an AddressSanitizer and UndefinedBehaviorSanitizer host test covering both identity requests, unaligned buffers, consecutive responses, identity bit decoding, unknown revisions, unrelated retention, truncation, malformed sizes, padding, and alias rejection.

```sh
python3 checks/aic8800-sdio-codec.py \
  --reference-dir /path/to/pinned/aic8800_bsp \
  --evidence /path/outside/repository/radio-codec-evidence
```

All references below come from `linux-orangepi` revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` under `bsp/drivers/net/wireless/aic8800/aic8800_bsp/`.

| Reference | SHA-256 |
| --- | --- |
| `aic_bsp_driver.c` | `43439d69cd1c3f537ee90f50d4bc52d2a54379f41092f625ded080daacf7de6e` |
| `aic_bsp_driver.h` | `9f72ebdd743ac0af134df50ebc36ea25876b9a361a89b82e17a4a8c2e4d918b3` |
| `aicsdio.c` | `f08bcfa63f9b7226f4b26832ee9b6088c057fd5ee06389f3ad872f13f9246f0c` |
| `aic_bsp_txrxif.c` | `e8ed777e6c7c26c77e0914f48a89ffde4f6bdaf798445b04489abb7c399d3573` |
| `aic_bsp_export.h` | `10c913d5c5ab6d5f48e70be8a710ffe99416496f1718f12bc2dd901b380c00a5` |
| `aic_bsp_8800d80.c` | `fcf647395a7f007f22cd19f4e15dcc821e924da55b72528395a9972e5c6290e8` |

[commands]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.c
[receive]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_txrxif.c
[identity-definitions]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_export.h
[bootstrap]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_8800d80.c
