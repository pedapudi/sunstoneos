# Bench-only microSD boot-area writer probe

A native FEL probe (built on the shared probe contract in
[board-probe-contract.md](../../docs/board-probe-contract.md)) that writes one
admitted extent below the FAT32 partition of a listed scratch card. Because it
is a standalone probe image rather than an OS image, the OS write fence
([include/a733_storage_fence.h](../../include/a733_storage_fence.h)) continues
to exclude sector 0 and the first stage from every OS build.

The probe runs the production SD0, clock, pin, rail and PMIC providers in two
FreeRTOS tasks, identifies the card in profile 2 (four-bit high speed, 50 MHz,
3.3 V), and builds the write-capable SD core (`A733_MMC_BOUNDED_WRITER=1`)
with `a733_storage_bounds` as the sole CMD25 enforcement in the driver and
register filter.

## Pre-write verification and write order

The runner delivers two admitted inputs into `sunstone_probe_input`
(`tools/board_probe.py`): the version 3 bounds blob (`tools/storage_bounds.py`
`encode_input`) and the raw-extent candidate (`write_extent_input`: a 512-byte
header naming mode 10 and the extent's first sector, followed by up to 1,024
candidate sectors, 512 KiB).

Before binding the bounds object or issuing any write command, the probe
checks:

1. the input envelope magic, version and lengths;
2. the bounds blob (version 3, one write range, backup ranges `0:1` and
   `16:496`, within the card's sector count);
3. the raw-extent header (mode 10, zero padding, matching first sector and
   sector count);
4. the extent class admitted by `admit_boot_area` (sector 0 alone, sectors
   `16..511`, or from sector 512 below the FAT32 partition);
5. sector addressing (SDHC/SDXC) and exact CID match against the live card;
6. the live MBR in sector 0 (one FAT32 entry, partition boundary, and for
   sector 0 alone a valid partition-start move);
7. re-reading all 497 backup sectors (`0:1` and `16:496`) in order and
   matching their SHA-256 against the blob.

Only after every check passes does the probe call
`a733_mmc_platform_native_bind_bounds` and begin writing:

- For every non-MBR extent (`first != 0`): write the first sector as zeros and
  verify it reads back zero; write sectors `1..count-1` and read them back;
  write the first sector last; read back the full extent and hash it. If the
  final read-back differs, re-zero the first sector and verify it reads back
  zero. While the first sector is zero, the ROM finds no boot0 header and
  enters FEL, and boot0 ignores a zeroed training-record header.
- For an MBR move (`first == 0`, `count == 1`): write sector 0 directly and
  read it back.
- Re-read sector 0 (unchanged for non-MBR writes, equal to the candidate for an
  MBR write) and mount the MBR's FAT32 partition read-only (`fat32_ro.c`).

On any controlled refusal or read-back mismatch with a healthy controller, the
probe closes the card, restores the baseline registers and returns a 616-byte
`struct sbw_report` with status 1 through the probe ABI. An uncloseable
controller fault retains the platform and records its stop word in RTC.

## Build, submit and decode

Configure with `CMAKE_PROJECT_sunstoneos_INCLUDE` set to
`apps/sd-boot-write-probe/probe.cmake`:

```sh
python3 tools/configure.py . BUILD \
    -DCMAKE_PROJECT_sunstoneos_INCLUDE="$PWD/apps/sd-boot-write-probe/probe.cmake"
PATH="$HOME/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH" \
    cmake --build BUILD --target sunstone-a733-sd-boot-write-probe -j4
```

Submit through the coordinator with a `storage_boot_area` descriptor and the
two inputs (`input-0.bin` bounds blob, `input-1.bin` raw-extent input):

```sh
python3 tools/board.py submit --worker coordinator --port 3-3 --kind probe \
    BUILD/sunstone-a733-sd-boot-write-probe.elf \
    --storage-write --approved-by coordinator \
    --descriptor DESC/image.board.json \
    --input DESC/input-0.bin --input DESC/input-1.bin \
    --reference REF --hypothesis TEXT --wait
```

Decode and verify the returned report:

```sh
python3 apps/sd-boot-write-probe/input.py decode \
    --report ENTRY/run/output.bin --expected-sha256 CANDIDATE_SHA256
```
