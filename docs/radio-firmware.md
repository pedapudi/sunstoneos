# Native radio firmware preparation, upload, and start

SunstoneOS implements a bounded firmware engine for the source-selected
AIC8800D80 SDIO bootstrap protocol. It verifies pinned artifacts, uploads
Bluetooth data and patches, applies their configuration, loads the Wi-Fi image,
publishes its patch metadata, and requests application start. The engine uses
the [native SDIO transport](radio-transport.md), controller, and card APIs.
The board has uploaded and started the pinned firmware, completed runtime binding and
run Wi-Fi data transfers and SSH. [Radio evidence](evidence/radio.jsonl), [SSH evidence](evidence/ssh.jsonl)

`START_CONFIRMED` means that the published start-confirmation message arrived.
It does not establish Wi-Fi traffic, Bluetooth HCI operation, pairing, or audio.
The loader keeps Bluetooth patch application and Wi-Fi startup as separate
progress states. The subsequent runtime worker handles binding and continuous
receive. [Runtime worker](radio-runtime.md)

## Selection follows completed identity and pinned artifact availability

The transport admits firmware only after the complete bootstrap identification
transaction succeeds. The same awake processor, power/reset lifetime, and
exclusive owner must continue across the handoff. There must be no stale debug
responses or outstanding operations. The firmware engine recomputes revision
and H status from the raw identity words and compares those words with the
transport's completed identity before accepting ownership.

The [published normal-mode mapping][bootstrap] selects these artifacts:

| Verified identity | Bluetooth ADID, patch, and table | Wi-Fi image | Native admission |
| --- | --- | --- | --- |
| Non-H revision 3 or 7, source U02/U03 | linux-firmware U02 artifacts | linux-firmware `fmacfw_8800d80_u02.bin` | Accepted with exact sizes and hashes; run on the board |
| H flag with accepted revision 1, 3, 7, or 15 | linux-firmware U02 artifacts | Orange Pi `fmacfw_8800d80_h_u02.bin` | Accepted with exact sizes and hashes; this pairing has run on no hardware |
| Non-H revision 1, source U01 | U01 artifacts | U01 image | Refused because the inspected overlay lacks the required artifacts |
| Non-H revision 15, source D80 U04 | U04 artifacts | U02 Wi-Fi image | Refused because the required Bluetooth artifacts are absent |
| Any other revision | Unspecified | Unspecified | Refused |

The source validates revision 1, 3, 7, or 15 before testing the H flag. Its H
branch precedes the non-H revision branches and selects the U02 Bluetooth set
for every accepted H revision.

IDs alone never select firmware. A different available image, including an RF-test
or combined image, cannot substitute for a missing selected artifact.

The admitted profile matches the source's normal SDIO configuration: shared
antenna coexistence, Bluetooth UART at 1,500,000 baud, hardware flow control,
low-power signaling, and AMSDU reception (aggregated MAC service data units).
The Bluetooth port field uses `AICBT_BTPORT_UART`, numeric value 2. It uses the source's default hardware
information value of minus one and transmit-power value `0x6f2f`. Out-of-band
interrupt, adaptivity-test, RF-test, USB, and external configuration-file overrides
are outside this profile. UART/HCI and wake-signal bindings are still required
before claiming Bluetooth operation.

## Immutable blobs are verified before the first firmware command

[include/aic8800_firmware.h](../include/aic8800_firmware.h) defines four borrowed
blob roles: Bluetooth ADID data, Bluetooth patch, Bluetooth patch table, and Wi-Fi
image. These are memory descriptors, not runtime filesystem paths. Initialization
checks the selected sizes, disjoint storage, identity mapping, and profile without
performing I/O. Object storage must initially be zero; reinitialization is refused.

The caller must keep all bytes immutable and pinned throughout verification,
upload, completion, fault, and external disposal. The blobs cannot overlap one
another, either worker object, the card, or the controller. Callback storage must
also remain independent under the platform ownership contract.

Before any firmware command, the engine computes SHA-256 over every admitted
blob and compares the digest with its built-in artifact catalogue. Each step
hashes at most 4 KiB, so the four D80 artifacts need 98 steps. The accepted
sizes bound total work; the shared absolute deadline also applies during hashing
and table validation. The engine uses the existing software SHA-256 in
[storage_digest.c](../drivers/storage/storage_digest.c), which follows
[FIPS 180-4][sha256]. The host runner checks it against complete artifacts that
it hashes independently, and against a changed final byte of the Wi-Fi image.
This verifies artifact identity against the pinned catalogue.

The complete Bluetooth table is authenticated by its pinned digest before its
records are interpreted. Bounded record validation checks lengths, types,
mode-field count, and the first record's destinations. The engine never mutates
the artifact: configuration substitutions are applied to individual outgoing
requests. The pinned table contains seven records, no extension images, and
2,878 executable address/value pairs. Its version record is informational.

## Bluetooth patching precedes Wi-Fi startup

The [published loader][sender] transfers image data in chunks of at most 1,024
bytes. Its block-write request always contains a 1,032-byte parameter structure,
including the full data array, even for the final short chunk. The native encoder
zeros unused bytes and the transport pads each request to 1,536 bytes.

| Stage | Implemented operation |
| --- | --- |
| Bluetooth ADID | Upload 1,708 bytes to radio address `0x00201940` |
| Bluetooth patch | Upload 28,468 bytes to `0x001e0000`, the destination selected by the table |
| Bluetooth table | Apply all executable pairs in source order; replace the nine mode values with the admitted defaults |
| Bluetooth power-on delay | Wait at least 500 microseconds after the power-on record |
| Wi-Fi image | Upload the selected normal image to `0x00120000` |
| Wi-Fi metadata reads | Read configuration base, patch-structure base, version, and patch-buffer base from the uploaded image's source-defined locations |
| Wi-Fi patch publication | Publish both magic words, three patch pairs, and zero block sizes for the four optional patch blocks |
| Wi-Fi start | Send `HOST_START_APP_AUTO`, value 1, at `0x00120000` and retain its confirmation |

These addresses belong to the radio processor's memory space. They are never
used as A733 CPU or MMIO pointers.

## Block writes for long table runs

The source loader writes each Bluetooth table pair with its own confirmed memory
write. In the pinned table, the trap record ends with 2,763 pairs whose radio-RAM
addresses increase by four from `0x0020b43c`. Each word write is a 512-byte
request followed by a status poll and a confirmation, so that run dominates the
bootstrap command count.

Setting the firmware configuration field `table_bursts` to 1 writes such runs
with the block-write request that image uploads already use. A run qualifies when
at least 16 consecutive pairs in one record have consecutive word addresses below
`0x40000000`; each block write carries up to 256 words. Register writes at
`0x40000000` and above, the substituted mode record, and shorter runs keep
individual word writes in record order. With the pinned table, the Bluetooth
table needs 126 commands instead of 2,878, and the complete upload needs 509
instead of 3,261.

Staged OS radio sessions enable block writes for the pinned table. A qualification
build with `SUNSTONE_RADIO_TEST_TABLE_BURSTS` read back all 2,763 block-written words
and matched them against the artifact before starting Wi-Fi. The measured table
write phase was 23.6 ms with bursts, excluding 602 ms of diagnostic reads, versus
507 ms with word writes. Standalone Bluetooth firmware loading retains the
vendor's per-pair sequence. [Radio evidence](evidence/radio.jsonl)

The accepted images contain version `0x06090101`. Both name patch structure
`0x00174000`. The non-H image names pair buffer `0x0017b57c` and configuration
base `0x00170f40`; the H image names `0x0017cd7c` and `0x0017310c`. The engine checks each device-read
value against the corresponding bytes in the verified image before publishing
patch pointers. This checks the required metadata; it does not read back and
compare the entire uploaded image.

The engine writes three patch pairs, each an offset in the firmware's
configuration structure and a value. They are the SDIO table of the vendor's
driver release 2026_0123 built with 5 GHz and AMSDU receive
(`patch_tbl_8800d80` in its `aic8800d80_compat.c`):

| Offset | Value | Meaning |
| --- | --- | --- |
| `0x00b4` | `0xf3010001` | The value the vendor's table gives with 5 GHz enabled. The vendor's driver for linux-firmware writes the same word. The pinned driver source of 2024 did not write it. |
| `0x0170` | `0x0100000a` | AMSDU receive. Access points send A-MSDUs only to HT stations, and the Wi-Fi profile claims HT. |
| `0x0188` | `0x00000001` | The default user flags, which the image also holds before the write. |

The configuration structure has the same layout in the images of 2024-07-03 and
2025-12-12: their initial values differ in two words only, at `0x0044` and
`0x00b8`. System and masked RF configuration tables are empty
for the selected SDIO profile. The engine does not copy USB-only operations.

## A studied patch of the HE trigger responder is not applied

The addresses of code and data in this section are those of the non-H image
built on 2024-07-03, which the loader pinned when the patch was studied. They
do not hold for the image pinned now.

The non-H Wi-Fi image is Thumb-2 code for a Cortex-M processor. It loads and
runs at `0x00120000`, with its vector table first. The vendor's patch structure
at `0x00174000` lets the host change words of that image without changing the
file. The host writes two magic words, a count and a list of pairs, each an
address and a value. The firmware's start-up code writes every value to its
address before the Wi-Fi stack runs, and then copies up to four blocks, which
the source leaves empty. The source uses its pairs for configuration words. One more pair can therefore
replace any word of the image.

One such patch was built and run on the board, and then withdrawn:

- **Purpose.** Under HE the station's transmission freezes
  ([Wi-Fi](radio-wifi.md#the-station-associates-with-vht-not-he-by-default)).
  The image's code answers a Basic Trigger frame with data from an access
  category's queue, and starts that category's MU EDCA timer when the answer
  completes. `ME_CONFIG`'s `he_ul_on` is stored and never read. The patch was
  meant to keep the station out of that path.
- **Site.** The word at `0x0013badc` is `0xd41907da`. Its upper half is a
  conditional branch to the code that answers a trigger with a QoS Null frame,
  taken only while an earlier answer is in progress. The word `0xe01907da`
  makes the branch unconditional.
- **Safety.** Only the trigger responder runs this code. The QoS Null answer is
  the firmware's own, and it starts no MU EDCA timer.
- **Loader.** The loader held the patch as an address, the image's word and the
  new word. After the upload it read the address back and stopped with a
  readback error, without starting the radio, unless the word was the image's.
  It then published the new word as a second pair. Commit `44edc462e` has this
  loader and its host check; the next commit reverts it.
- **Result.** In the board run with the patch, the firmware started and
  associated with HE, and the site read back as the new word in every one of
  17 memory reads. The pair mechanism therefore changes the image's code. The
  freezes and the throughput did not change, because the access point sent the
  station no trigger frame. The firmware's trigger handler recorded none in
  that run, and its record of the last trigger addressed to the station was
  also empty in the run without the patch.

The runs read these words of the non-H image's memory with `DBG_MEM_READ_REQ`
while the stack ran. The HE transmit state is at `0x001882f8`:

| Offset | Content |
| --- | --- |
| `0x18`, `0x34`, `0x50`, `0x6c` | Each access category's MU EDCA timer callback; nonzero while the MU EDCA parameters are in use |
| `0xb4` | Six bytes that the trigger handler fills from every trigger frame it is given |
| `0xbc` | The last trigger addressed to the station: uplink length in bits 11:0, the access category chosen for the answer in 23:16, the trigger type in 31:24 |
| `0xd0` | Flags of a trigger-based answer in progress |

## Confirmations, backpressure, and uncertain effects retain ownership

The transport accepts firmware requests only from its claimed engine after
completed identity. It exposes no raw application command interface. Each poll
performs bounded firmware preparation, controller progress, or record parsing.
One outstanding message remains owned until its matching confirmation arrives.

| Request and confirmation IDs | Required confirmation payload | Interpretation |
| --- | --- | --- |
| Memory write `0x0402` / `0x0403` | Eight bytes | Preserve address/data fields without an invented echo comparison |
| Block write `0x040b` / `0x040c` | Four bytes | Preserve `wstatus`; the source sender ignores it and specifies no success-value rule |
| Memory read `0x0400` / `0x0401` | Eight bytes | Correlate the requested address and verify the returned metadata value |
| Start application `0x040d` / `0x040e` | Four bytes | Preserve `bootstatus`; the source uses its low byte as hardware information |

The engine keeps the latest confirmation fields and the first nonzero opaque
block status for diagnosis. It does not reinterpret the start status as a
zero-means-success error code. Unexpected message IDs, wrong read addresses,
and other valid control records remain unrelated messages in the transport's
owned receive aggregate.

The consumer receives a borrowed view and must copy any asynchronous work before
consuming it. While a record is held, the aggregate remains unchanged and no new
command is submitted. The deadline still advances. Binding indication `0x0417`
requires at least its declared 16-byte challenge, remains subject to the same backpressure,
and sets a retained `binding_required` flag. The loader preserves the first
challenge for the runtime worker, which computes the reply and checks confirmation.

After the start confirmation, the transport drains the current aggregate before
reporting `START_CONFIRMED`. This endpoint does not provide continuous runtime
receive service. The [runtime worker](radio-runtime.md) handles later aggregates
and binding indications. Normal network operation remains separate work.

A failed callback may follow a partial transfer or a write that took effect.
Faults retain both workers, immutable blobs, outgoing bytes, the controller
request, received bytes, and diagnostic state. The first error remains terminal;
there is no reset, retry, image substitution, rollback, or disposal shortcut.
External recovery must quiesce the device before releasing this lifetime.

## Artifact provenance and redistribution remain separate

The Bluetooth data, Bluetooth patch, patch table and non-H Wi-Fi image come
from [linux-firmware][artifacts] at revision
`8d279b943f1f55a9be0dfbe8df7329e4a233791f`, directory `aic/aic8800d80`. The
vendor submitted them there together with its Linux driver. The Wi-Fi image was
built on 2025-12-12 and reports version `v6.9.1.1`. linux-firmware's
`LICENSES/LICENSE.aic` permits anyone to copy and redistribute the files
unchanged and to use them on their intended hardware. It does not permit
modifying the binaries.

linux-firmware has no image for the H chip, and the vendor's driver for it
refuses H chips. The H image stays the one from the
[Orange Pi firmware repository][artifacts-h] at revision
`dc163b0ed2e0272d9ee31977a0e0a04884f0ae61`, which states no licence. The
implementation records each file's identity and loads caller-supplied bytes. It
adds no firmware blob to Git or an OS distribution.

| Artifact | Source | Bytes | SHA-256 |
| --- | --- | --- | --- |
| `fw_adid_8800d80_u02.bin` | linux-firmware | 1,708 | `a526cbd02fcdc495f049f3ad6b5933cb08cd984b16790c716a060d582fee1a56` |
| `fw_patch_8800d80_u02.bin` | linux-firmware | 28,468 | `be3d13e5cf1adb18a57dc829da34f6bf9450ace5c92b8d9baa39f55ba310318f` |
| `fw_patch_table_8800d80_u02.bin` | linux-firmware | 23,272 | `6fb9284b3d1d6ba88e1495adce7c2da02c0cc8cd0df83a6ca23c2f8a5f0d8a45` |
| `fmacfw_8800d80_u02.bin` | linux-firmware | 332,536 | `ea91583a4b0004d8e8e7fb304b49a85df9468ddca42fb52841e37c7bb825de42` |
| `fmacfw_8800d80_h_u02.bin` | Orange Pi | 341,260 | `ae8d548df96c132c445f888b91eab5ef03c19991b8bdef4fc12ebfcbf9f953e7` |

Until 2026-12-09 the loader pinned Orange Pi's files for every role, with a
Wi-Fi image built on 2024-07-03. The board runner still serves an image built
with that catalogue: `tools/radio_scan_prepare.py` lists both sets and gives an
image the set whose Wi-Fi image hash its catalogue carries.

### The host interface did not change between the two builds

The comparison used the pinned driver source of 2024, the vendor's driver for
the linux-firmware files (the wireless-next series "wifi: aic: Add AIC8800D80
and D80N SDIO FullMAC driver", version 5 of 2026-11-16) and the vendor's SDIO
driver release 2026_0123:

- **Messages.** Every message this driver sends has the same number and the
  same structure in all three sources. Both firmware images register handlers
  for the same message numbers, apart from four the driver does not use.
- **Data path.** The transmit descriptor, the transmit confirmation and the
  receive descriptors are the same.
- **Upload and start.** The block-write upload, the four metadata reads, the
  patch structure and the start request are the same. The Bluetooth patch
  table keeps its record types and its first record's two destinations.
- **Patch pairs.** The newer drivers write the configuration word at `0x00b4`;
  the engine now does too.
- **Not adopted.** The vendor's driver for linux-firmware also asks the
  firmware for temperature compensation every 15 s and enables per-channel
  power limits in the user flags. The vendor's own SDIO release leaves both
  off, and so does this driver. The transmit power table still comes from the
  2022 user configuration file of the Orange Pi repository.

## Integrated evidence and focused follow-up checks

[checks/aic8800-firmware.py](../checks/aic8800-firmware.py) verifies source and
artifact hashes, constructs an independent expected command transcript from
those artifacts and the pinned message enum, then builds the real firmware,
transport, codec, card, and controller implementations with sanitizers.

The complete H-image model traversed 3,261 commands: 364 image blocks, 2,878
Bluetooth pairs, four metadata reads, fourteen Wi-Fi patch writes, and start. The model
checks 1,536-byte packet padding, FIFO credits, stage order, the power-on delay,
non-echo write fields, nonzero opaque block status, and unrelated/binding record
backpressure. Fault cases cover missing confirmation, partial transmission, and
corrupted artifact rejection before the first firmware command. Selection checks
refuse unavailable revisions and an H image used for non-H identity.

The model forks a verified simulated checkpoint for transport fault cases,
avoiding repeated hashing and bootstrap execution. Existing SDIO and bootstrap
suites were not rerun. Raw commands, source/header identities, transcript,
executable, and result are under
`~/.cache/sunstoneos/evidence/radio-firmware-20261016/model/`.

Evidence reuse excludes the Bluetooth UART selection word from that complete
transcript: its model and implementation both used value 1 before source enum
review established value 2. The focused `--case mode-alias` check derives the UART
value from the pinned enum and passes the corrected command encoding. It also
passes refusal of message-view output pointers that overlap the firmware object
or immutable artifact bytes, with retained-message deadline coverage.
Results are under the adjacent `mode-alias/` directory. Evidence for the remaining
3,255 commands and unaffected state transitions is reused without another upload
simulation.

The focused `--case table-bursts` check runs the complete upload twice from the
same identified device model: once with per-pair table writes and once with
block writes for long runs. A radio-memory model applies every word and block
write and answers metadata reads from that memory. Both runs leave identical
radio RAM between `0x00100000` and `0x00300000` and the same ordered register
writes, and the block-write run needs 126 table commands instead of 2,878.

Both changed runtime files compile once for freestanding AArch64 with Clang
21.1.8 and warnings as errors. Commands, source/object hashes, and symbols are
in the adjacent `aarch64/results.json`. Their runtime dependencies beyond the
native radio/card/controller APIs are `memcpy` and `memset`. Final input hashes
and the evidence-reuse rationale are in `final-inputs.json` at the evidence root.

```sh
python3 checks/aic8800-firmware.py \
  --artifacts /path/to/radio/source/cache \
  --reference-dir /path/to/pinned/aic8800_bsp \
  --evidence /path/outside/repository/radio-firmware-evidence
```

Physical execution still requires qualified recovery, shared power/pin/clock
ownership, controller bindings, and the selected radio identity. Physical binding
verification, normal network traffic, Bluetooth HCI/profiles, runtime interrupts,
and sleep/wake operation remain outstanding. No board operation, test-queue
submission, or performance measurement was performed.

Source references use kernel revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`. The focused runner pins
`aic_bsp_driver.c` (`43439d69cd1c3f537ee90f50d4bc52d2a54379f41092f625ded080daacf7de6e`),
`aic_bsp_driver.h` (`9f72ebdd743ac0af134df50ebc36ea25876b9a361a89b82e17a4a8c2e4d918b3`),
`aic_bsp_8800d80.c` (`fcf647395a7f007f22cd19f4e15dcc821e924da55b72528395a9972e5c6290e8`),
and `aicsdio.c` (`f08bcfa63f9b7226f4b26832ee9b6088c057fd5ee06389f3ad872f13f9246f0c`).

[bootstrap]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_8800d80.c
[sender]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/net/wireless/aic8800/aic8800_bsp/aic_bsp_driver.c
[artifacts]: https://gitlab.com/kernel-firmware/linux-firmware/-/tree/8d279b943f1f55a9be0dfbe8df7329e4a233791f/aic/aic8800d80
[artifacts-h]: https://github.com/orangepi-xunlong/firmware/tree/dc163b0ed2e0272d9ee31977a0e0a04884f0ae61/aic8800d80
[sha256]: https://nvlpubs.nist.gov/nistpubs/FIPS/NIST.FIPS.180-4.pdf
