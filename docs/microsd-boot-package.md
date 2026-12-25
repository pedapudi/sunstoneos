# Ordinary-file microSD monitor packaging

`tools/prepare-microsd-boot.py` builds a 20 MiB ordinary file containing the pinned Orange Pi first-stage bootloader (`boot0`) and one caller-supplied flat monitor payload. This tool performs host-side packaging only. CPU entry, application execution, physical boot, and storage security require separate qualification on hardware. A successful pack does not admit the artifact for a board run or verify that the monitor instructions work on the SoC.

The resident stage-2 monitor follows the fixed nonsecure SD0 entry contract in [remote-writers.md](remote-writers.md#ordinary-nonsecure-sd-boot-has-a-caller-owned-entry-contract). The caller must establish a fresh power-on lifetime with the Crypto Engine (CE) idle before the Boot ROM or `boot0` reuses DRAM. Whole-system reset routes require separate physical qualification. `boot0`'s local AArch64 handoff inherits that power-on lifetime, whereas an arbitrary warm jump or FEL (Allwinner USB recovery mode) upload does not. The pinned stock `boot0` (or validated restore derivative) and the monitor-only package constrain the predecessor state. Runtime checks on the Security ID (SID), eGON header, media type, and BOOT input detect mismatches, though they cannot attest reset history on their own.

The tool never opens a block device or writes a card. It reads existing ordinary regular files and creates private regular output files (mode `0600`) with a caller-selected filename prefix. It refuses symbolic links in input and output paths, device paths under `/dev` (except ordinary files under `/dev/shm` used by host checks), and existing output entries including the prefix itself. Neither current board has eMMC or UFS populated, so neither belongs in a boot probe.

## Inputs

Supply the pinned board `boot0` file explicitly. The preparer verifies its full byte length and SHA-256 digest before use. It never downloads files or runs external shell scripts. The vendor `dragonsecboot` executable is an optional cross-check (see [the TOC1 packer](#toc1-packer)), verified by size and SHA-256 the same way when supplied.

| Input | SHA256 |
| --- | --- |
| `boot0_sdcard_orangepizero3w.fex` | `829ea8e3b65d71a02f2d0e094bc073de3a10869f948f62db49dbf023d07fabe3` |
| `external/packages/pack-uboot/tools/dragonsecboot` (optional) | `e5f9076504a0ccde29c5978bcfc341c1c5ac02d947c47b849a5e8d26433545f6` |

Both files come from Orange Pi build revision `a95129bf30ea11886cc35f08ebb3e69695a26656`. The vendor packer is a static x86-64 GNU/Linux executable with no dynamic loader or shared-library dependencies. Packaging runs on the host and adds no Linux runtime dependency to the board.

The input JSON file must contain these exact fields, with the example byte length and hash replaced by the actual flat monitor file's size and SHA-256 digest.

```json
{
  "schema": 1,
  "kind": "a733-microsd-monitor-container-input",
  "monitor": {
    "format": "sunstone-a733-flat-monitor-v1",
    "path": "monitor.bin",
    "bytes": 268,
    "sha256": "<whole-file SHA256>"
  }
}
```

Relative payload paths resolve against the JSON file's directory. The tool rejects ELF files, including FEL probe ELFs. The flat monitor payload must meet three header requirements that the pinned `boot0` expects.

- Bytes 4 through 11 must hold `monitor\0`.
- Offset `0x2c` must hold the little-endian 32-bit load address `0x47000000`.
- Offset `0x00` must hold an AArch64 unconditional immediate branch (`B`) whose target skips the entire `0x108`-byte mutation header (`boot0` overwrites runtime metadata inside those bytes) and lands on a complete instruction inside the payload.

Validating this header shape checks format structure only and does not execute the instruction stream. The pinned `boot0` parser reads the load address from offset `0x2c` before writing runtime metadata into the header and ignores the Table of Contents (TOC) `run_addr` field.

The reserved monitor memory interval is `0x47000000..0x47400000` (4 MiB). The packaged monitor must also fit inside the container's package capacity of 4,177,920 bytes (`20 MiB - 16,793,600`). Because the TOC1 payload starts at offset 1,024 and rounds up to 1 KiB and 16 KiB boundaries, the largest admitted flat monitor is 4,176,896 bytes, so a full 4 MiB payload does not fit. Package staging begins at `0x42e00000`, and application ELF ranges below `0x42200000` stay outside the monitor reservation. These address limits define packaging bounds and do not establish CPU entry or memory ownership on hardware.

Run the preparer with an input JSON contract, the pinned `boot0`, and a new output prefix.

```sh
python3 tools/prepare-microsd-boot.py \
  --input /ordinary/path/input.json \
  --boot0 /ordinary/cache/boot0_sdcard_orangepizero3w.fex \
  --output /ordinary/path/new-package
```

Pass `--packer /ordinary/cache/dragonsecboot` to also run the vendor executable in a private temporary directory. When that flag is set, the preparer compares the vendor output against `tools/toc_package.py` byte for byte and fails on any difference.

The output parent directory must already exist. For the example above, output filenames begin with `new-package.` and no subdirectory is created. The packer runs with a fixed two-line CRLF configuration (`[package]\r\nitem=monitor, monitor.fex\r\n`) naming only `monitor.fex`, so no stock monitor, U-Boot, SCP, or OP-TEE image is added automatically. Before publishing outputs, the wrapper validates the produced TOC header, sole item record, reserved fields, payload bytes, zero padding, extent length, and checksum with an independent decoder. If packing or validation fails, no output files are created. Publication holds the parent directory open, creates each file exclusively (`O_EXCL | O_NOFOLLOW`), and calls `fsync` on each file and the parent directory so concurrent existing files remain untouched. A failure partway through publication can leave a partial set of new files, and retrying with existing output entries fails without overwriting them. The manifest is written last and carries no board-admission authority.

## Outputs and format authority

The preparer emits six files by appending a period and suffix to the caller-selected prefix. The suffixes are `monitor.bin` (the copied flat monitor), `boot_package.cfg` (the exact configuration), `boot_package.fex` (the TOC1 package), `packer.log` (the packer log), `microsd-monitor-container.bin` (the merged 20 MiB container), and `manifest.json` (the JSON manifest).

The manifest records complete file hashes, the `boot0` URL and SHA-256, the packer details (the SHA-256 of `tools/toc_package.py` and whether the optional vendor cross-check matched), the monitor format and extent, and explicit `false` qualification fields. It carries no board-admission flag. Its `card_writes` list names the two extents that carry container data (`boot0` and `monitor-package`) with byte offset, length, and SHA-256. Card installation tools (`tools/boot-slots.py plan --container` and `apps/os/card.py install`) write only those extents so the zero-filled gaps in the container file never overwrite the [boot-slot headers](boot-slots.md) or the unused backup package location at sector 24,576.

| Container extent | Contents |
| --- | --- |
| Total length | 20,971,520 bytes (20 MiB), initially zero-filled |
| Offset 8,192 (sector 16) | Unmodified pinned 245,760-byte `boot0` |
| Offset 16,793,600 (sector 32,800) | Validated monitor-only TOC1 package |
| Remaining bytes | Zero padding with no partitions or filesystems |

The pinned [A733 build recipe](https://github.com/orangepi-xunlong/orangepi-build/blob/a95129bf30ea11886cc35f08ebb3e69695a26656/external/config/sources/families/sun60iw2.conf#L182) defines the vendor executable and merged-file offsets. Its default recipe packs additional firmware components, whereas the monitor-only configuration is supplied explicitly here. The U-Boot header also defines a backup package sector at 24,576, which neither the vendor merged recipe nor this wrapper populates. Zero-filled gaps inside the container file do not imply that the corresponding sectors on a physical card are unused.

The produced TOC1 container starts with a 64-byte main header (magic `0x89119800`) followed by one 368-byte item record. The item payload starts at offset 1,024, and the total package size rounds up to a 16 KiB boundary. The monitor item has type 3 (binary file), no encryption, zero `run_addr` and index, and exact payload length, with zero padding everywhere else. The checksum is the modulo 32-bit sum of all little-endian 32-bit words over the padded package extent, computed with the checksum field temporarily replaced by `0x5f0a6c39`.

## TOC1 packer

`tools/toc_package.py` builds the TOC1 package directly in Python without invoking the vendor binary. It implements the format from the published [packer source](https://github.com/HandsomeMod/allwinner-bsp-tools/blob/9906775be064de771723ec2e2b716f0a531f93f4/toc_tools/toc/create_package.c) and its configuration parser. It runs either as a CLI command (`toc_package.py boot_package.cfg --directory DIR --output boot_package.fex`) or as a Python module (`pack`, `unpack`, `pack_config`).

The configuration uses the vendor `[package]` section format with one `item=name, file` line per item, at most 16 items, `;` or `#` comments, and spaces, tabs, or commas separating the item name and filename. Items are placed in order. The item table begins at offset 64, the first payload begins at the next 1 KiB boundary after the table, each later payload aligns to 1 KiB, and the total package length rounds up to 16 KiB. Every item uses type 3, no encryption, and zero `run_addr` and index. The packer explicitly rejects inputs that overflow the vendor tool's unchecked buffers, namely more than 16 items, item names of 64 bytes or more, configuration lines of 255 bytes or more, a `[package]` section of 1,024 bytes or more, or a finished package larger than 10 MiB.

Encryption, signing, certificates, key ladders, and the TOC0 container format are not implemented. Both the monitor-only package and standard multi-item packages (U-Boot, monitor, SCP) use plain binary items, so the boot path needs none of those features.

`checks/toc-package.py` exercises 15 monitor sizes (including 1 KiB and 16 KiB boundaries and an empty file), standard three- and four-item configurations, a 16-item package with varied lengths, empty middle items, a 63-byte item name, and configuration syntax variants. It validates every output with an independent decoder and, when the pinned vendor binary is available (via `--packer` or `sources/board-boot/dragonsecboot` in the local cache), verifies identical package bytes and identical log output. It also corrupts each header and item field to confirm that the decoder rejects every corruption. A packer using a different checksum seed or alignment fails this check with or without the vendor binary.

The packer is derived from the published source linked above, whose files carry Allwinner copyright notices. The project owner confirmed that this use is permitted.

`checks/microsd-boot-package.py` runs a synthetic, nonbootable monitor payload through `tools/prepare-microsd-boot.py` and checks bounds enforcement and file preservation locally. With `--packer`, it also checks byte-for-byte agreement with the vendor executable. Passing these host checks establishes packaging correctness only. Production monitor code, cold entry, physical storage security, and board boot require separate physical qualification evidence.

## Optional card DRAM restore image

`tools/prepare-microsd-boot.py` packs only the pinned stock `boot0` and refuses card DRAM restore manifests. The card DRAM restore variant halts in `card_stop` on post-edit failures and depends on the FEL recovery gate's armed 16 s watchdog timer (WDT0) to return the board to FEL. Packaging that variant without the gate would leave `card_stop` without a watchdog. Compose the restore variant with the FEL recovery gate using `tools/card-fel-image.py --restore-variant MANIFEST` instead ([restore design](designs/dram-training-restore.md#card-boots-compose-the-fel-gate-with-the-restore-boot0-variant)).
