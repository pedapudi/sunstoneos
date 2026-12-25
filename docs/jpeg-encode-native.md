# Historical retained A733 JPEG encoder

This historical record documents the retired single-picture Video Graphics
Array (VGA) JPEG encode probe and its archived host evidence. For the active
multi-size, multi-format FreeRTOS service, see the
[OS video encoder service](designs/video-encode.md) and
[video status](status/video.md).

The retired standalone probe implemented one retained 640 × 480 `NV12` job
(stride 640, quality 75, copied baseline JPEG up to 1 MiB) whose host models
and native build passed. Physical JPEG and H.264 encoding were subsequently
verified through the OS encoder service on port 3-1.

## Encoder authority comes from the encoder resource

Video Engine 1 (`VE1`) uses memory-mapped I/O (MMIO) base `0x01c10000`
(`TOP+0x800`, `ENCPP+0xa00` and `JPEG+0xb00`), Input-Output Memory Management
Unit (IOMMU) master 3, interrupt `INTID 80`, NSI port 9 and PCK600 power
domain 3, with `PLL_VE0` and `PLL_VE1` swapped in its clock mux relative to
the decoder. The provider holds exclusive `A733_CLOCK_VE_ENC` ownership plus
shared parent, fabric, rail and oscillator/PCK leases, while IOMMU setup
excludes `SYS`, `VI`, `DE` and `VE_DEC` writers without reacquiring `VE_ENC`.

The probe's inherited mode adopted already-powered hardware. Before accessing
encoder registers, it verified PCK3 policy and status low nibbles equal to 8
(ON), module and shared clock gates, parent rate, released external reset and
a masked, inactive `INTID 80`. Physical admission also required drained prior
transactions, excluded IOMMU masters and absent remote writers. The admitted
compound hardware identity is `0x0003331000021320` (later confirmed on port
3-1 by the OS encoder service).

The reviewed encoder reset branch pulses `TOP+4` bit 24 high with readback,
then clears it, and selects `TOP` bit 6 with readback followed by bit 7
without toggling external CCU reset. In the vendor library, the creator flags
`decoder = 0, encoder = 1` select encoder `TOP` at `+0x800` (a zeroed context
routes to decoder `TOP`).

Register derivations come from the pinned A733 CedarC package in
[the JPEG encode source manifest](vendor-firmware/jpeg-encode-sources.json),
including `libvencoder` (`VideoEncCreate` `0x2a5c`–`0x2a64`), `libVE`
(`VeInitialize` `0x53d4`–`0x5428`, `VeReset` `0x7854`–`0x786c`,
`enableEncoder` `0x6c64`–`0x6c7c`), `cedar_ve.c` lines 507–535 and
`pck600_domains.c` lines 87–118 and 547–569. The opaque vendor binaries were
used strictly for offline host instruction tracing and are never linked into
FreeRTOS images.

## One sealed input and one copied output remain owned

The retired probe used an 856-byte session struct (including the 592-byte
board prefix) binding executable identity, target generation, resource owners,
four physical evidence digests and a nonzero SHA-256 of the 460,800-byte
input, with the reference digest field zeroed. Its 224-byte protected contract
preserved validation across the cached multicore startup path.

USB upload headers bound length, epoch and generation into private write-back
(WB) RAM, hashing the full upload before publishing it to the encoder and
rejecting truncation, duplicate commits, post-commit writes or mismatched
sessions. Only one encode ran per boot.

Memory allocations comprised 1,560,576 non-cacheable (NC) bytes (32 KiB page
tables, page-rounded input and output buffers and two guard pages per buffer),
1,511,424 WB bytes for upload and copied JPEG output, and 36,192 bytes of
application metadata (including a 32 KiB task stack within a 64 KiB budget).
Master 3 mapped input read-only and output read-write with no extra scratch
buffer observed in the traced profile.

The CPU wrote the 623-byte JPEG header and 128 reciprocal quantization words,
while hardware generated the entropy bitstream. The controller cleared stale
status, verified clean low status bits before trigger, accepted only a fresh
low-nibble finish value of `1` (failing on stall or error bits), and required
a nonempty, byte-aligned bit count leaving 2 bytes for the End-of-Image (EOI)
marker without overflow.

The probe checked status, bit count, guard pages and fresh IOMMU scans around
each copy chunk (at most 32 KiB), appended EOI in private RAM and hashed the
finished JPEG before publication. The host `fsync`ed fragments, JPEG bytes and
result header before acknowledging completion, tolerating intermediate
TinyUSB zero-length packets. All buffers, mappings and leases stayed retained
until whole-board power removal because neither codec status nor host
acknowledgment proved fabric drain.

## Evidence separates modeled bytes from hardware qualification

The archived ELF binary is
`~/.cache/sunstoneos/evidence/jpeg-encode-native-20261020/build/sunstone-a733-jpeg-encode.elf`
(SHA-256 `71eb42dc31533beccc53f2c73a3e182082fd91a4c650a58e1df288a7359a945c`,
169 linked objects and 447 compiler inputs in `compiled/image-input-manifest.json`,
layout review in `root/layout-review.json`).

Host checks verified allocation bounds, upload checks, lower native MMIO
policy, register writes, master-3 IOMMU isolation, copied output, completion
and count errors, late-copy retention, launcher admission, supervisor entry
and durable host capture using modeled hardware completion and placeholder
entropy bytes. Because the single-core emulator skipped real kernel critical
sections in the memory ledger and placeholder entropy could not prove JPEG
math, physical pixel quality remained for later board runs. Reference traces
and fixture notes are archived at
`~/.cache/sunstoneos/evidence/jpeg-encode-trace-20261020`.
