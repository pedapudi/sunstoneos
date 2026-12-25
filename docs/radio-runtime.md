# Radio binding and continuous SDIO receive

The runtime worker (`include/aic8800_runtime.h`, `drivers/net/aic8800_runtime.c`) attaches to [the SDIO transport](radio-transport.md) after [the firmware loader](radio-firmware.md) reaches `START_CONFIRMED`. It answers the AIC8800D80 firmware's binding challenge-response handshake and frames incoming SDIO data and control records for higher layers. Board runs execute this path on every Wi-Fi bring-up using the board's EL3-captured SoC chip ID (`docs/evidence/radio.jsonl`, `tools/evidence.py table radio`).

## Binding challenge-response algorithm

When the firmware issues a 16-byte binding challenge (`0x0417`), `aic8800_runtime_step()` executes five bounded steps matching [the vendor verifier][verify] (whose helper named `hmac_sha256` computes unkeyed SHA-256 via [storage_digest.c](../drivers/storage/storage_digest.c)). Let `majority(a, b, c) = (a & b) ^ (a & c) ^ (b & c)` and `choose(a, b, c) = (a & b) ^ (~a & c)` operate bytewise.

1. **Platform ID and seed recovery.** Call `config.read_platform_id(context, platform_id)` and require exact return `1` (matching `sunxi_get_soc_chipid` in the Allwinner driver, whose 16 bytes are retained for diagnostics without entering the hash). Recover 4 seed bytes by computing `random[i] = majority(challenge[3*i], challenge[3*i+1], challenge[3*i+2]) ^ challenge[12+i]`.
2. **Challenge verification.** Hash `random[0..3]` with SHA-256, interleave each 8-byte digest slice with its seed byte into 36 bytes (`expand`), apply `choose` and `majority` (`confuse`) to reconstruct 16 bytes, and fault with `AIC8800_RUNTIME_CHALLENGE_ERROR` on any mismatch.
3. **Keyed transform.** Run `expand(random)` again, reduce triples with `majority` to 12 bytes, and reduce those triples with `choose` to 4 bytes (`encrypted[0..3]`).
4. **Reply generation.** Compute `reply[0..15] = confuse(encrypted)`.
5. **Command encoding.** Encode `DBG_BINDING_REQ` (`0x0415`) with the 16 reply bytes into the zero-padded 512-byte request block.

| Message | ID | Minimum payload | Native behavior |
| --- | --- | --- | --- |
| Binding indication | `0x0417` | 16 challenge bytes | Copy the first challenge (including an early one imported from the firmware loader). Later duplicates stay unrelated |
| Binding request | `0x0415` | 16 reply bytes | Encoded with CRC-8 header and padded to 512 bytes |
| Binding confirmation | `0x0416` | 1 status byte | Zero sets `binding_confirmed` and returns to `RECEIVING`. Nonzero faults with `AIC8800_RUNTIME_BINDING_REJECTED` |

Only one binding exchange is admitted per radio lifetime. `aic8800_runtime_takes()` reports true only for the first `0x0417` indication and for `0x0416` while in `AIC8800_RUNTIME_WAITING`, so the transport and dispatcher share one routing predicate.

## Record framing in the transport receive loop

The transport's single receive loop passes each incoming aggregate slice to `aic8800_runtime_response()` to compute its outer extent and classify it per [the vendor receive path][receive].

| Record kind | Byte 2 rule | Frame extent | Next handler |
| --- | --- | --- | --- |
| Data frame | Bit `0x10` clear | `length + 60` bytes (60-byte hardware receive header), rounded up to 4 bytes | Handed to `aic8800_data_rx()` ([radio-data.md](radio-data.md)) |
| Command or event | `(byte2 & 0x7f) == 0x11` | `4 + length` bytes, rounded up to 4 bytes | Binding takes `0x0417`/`0x0416`, others go to Wi-Fi, security, or the dispatcher |
| Transmit confirmation | `(byte2 & 0x7f) == 0x12` | `4 + length` bytes, rounded up to 4 bytes | Handed to `aic8800_data_tx_cfm()` |
| Firmware print or unknown control | Bit `0x10` set, other low bits | `4 + length` bytes, rounded up to 4 bytes | Retired into [the passive dispatcher](radio-dispatch.md) diagnostic FIFO |

## Deadlines, ownership, and references

`aic8800_runtime_init()` requires zeroed storage and disjoint buffers. No reset or reinitialization API exists. Binding runs under `config.binding_timeout` starting when the challenge enters runtime ownership. Any callback failure, invalid challenge, nonzero binding status, malformed length, or expired deadline enters `AIC8800_RUNTIME_FAULT`, preserving the challenge, reply, platform ID, and status for post-mortem inspection.

Host vector comparison (eight vectors against the unmodified vendor verifier) and sanitizer register-model results are recorded in `docs/evidence/radio-runtime.jsonl` (`tools/evidence.py table radio-runtime`). All references use `linux-orangepi` revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`.

| Source | SHA-256 |
| --- | --- |
| `aic8800_bsp/aic_bsp_verify.c` | `76ccd57c0ddb2f2c5b074575f709d4816a0dd7a0fbb3ba9cfa763d69d1b76ed1` |
| `aic8800_fdrv/aicwf_txrxif.c` | `2c22a400aa25e38fa908d0f43313081811aa8b988641464555ed1643585e8ce4` |
| `aic8800_fdrv/aicwf_txrxif.h` | `d70fb2f1382b5612d1efccb04fb59a7a56183765d05b731637c2c241587ad69a` |

[verify]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_verify.c
[receive]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_fdrv/aicwf_txrxif.c
