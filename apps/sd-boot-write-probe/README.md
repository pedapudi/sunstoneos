# Bench-only microSD boot-area writer probe

A native FEL probe (built on the shared probe contract in
[board-probe-contract.md](../../docs/board-probe-contract.md)) that writes one
admitted extent below the FAT32 partition of a listed scratch card. Because it
is a standalone probe image rather than an OS image, the OS write fence
([include/a733_storage_fence.h](../../include/a733_storage_fence.h)) continues
to exclude sector 0 and the first stage from every OS build.

The probe uses the SD0, clock, pin, rail and PMIC providers in two
FreeRTOS tasks. The driver and register filter enforce the verified
`a733_storage_bounds` on every CMD25 write.

The default image uses 3.3 V high speed after power-on. To install just
the first stage on a partitioned scratch card still signalling at 1.8 V,
build with `-DCMAKE_C_FLAGS=-DSBW_REENTER_SDR25=1`. First verify a
successful [read-only capture](../sd-backup-probe/README.md) with
`--uhs-mode 2` on the same uninterrupted power supply. Closing the
controller restores PF to 3.3 V while the card stays at 1.8 V. The warm
image selects four-bit SDR25 at 50 MHz without CMD11 or tuning. It checks
ACMD41, CMD6 and the live partition against the card capacity before
binding writes. A power interruption invalidates the warm observation.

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
4. the extent class. A boot extent lies in sectors 16 through 511 or
   between sector 512 and the FAT32 partition. A replacement partition
   table occupies sector 0 alone.
5. sector addressing (SDHC/SDXC) and exact CID match against the live card.
6. the live MBR for boot writes. For a new layout, the only accepted MBR
   has one type 0x0c partition from sector 139,264 to the end of this card.
7. re-reading all 497 backup sectors (`0:1` and `16:496`) in order and
   matching their SHA-256 against the blob.

Only after every check passes does the probe call
`a733_mmc_platform_native_bind_bounds` and begin writing:

For boot extents, the probe writes and verifies a zero header, writes and
verifies the remaining sectors, then commits the header and reads back the
whole extent. A mismatch clears the header. It checks that sector 0 is
unchanged and mounts the existing FAT32 volume read-only.

### Repartitioning disposable media

Repartitioning destroys the existing layout. Use it only on a card the
owner has explicitly released for erasure. Capture sectors 0 and 16 through
511 with the read-only probe. Check the CID, port and capacity against the
scratch registry. Keep the original capture as a metadata restore point.
It cannot recover the files after formatting.

Use `storage_bounds.scratch_mbr(sectors)` as the candidate for range
`[0, 1]`. The coordinator record at `approval_path(blob)` names
`port`, `card_cid`, `backup_sha256`, the exact probe hash in `image` and
the candidate hash in `repartition_sha256`. Boot approval alone cannot
authorize this operation. The probe writes one sector once and compares
every byte on readback. It never zeroes the MBR or tries to mount an
unformatted volume. Stop on any failure and inspect sector 0 read-only.

After a matching readback and clean return, retire the wipe approval.
Register the new partition for data writes and use
`apps/storage-write-test/host.py`'s `format_input(first, count)` with
the entire new partition. Mode 9 writes the FAT32 metadata and validates
the volume by mounting and cleanly unmounting it. Formatting leaves
unallocated data blocks untouched and installs no bootloader.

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
