# Stage 2: the slot loader in the boot0 monitor payload

Stage 2 is the monitor that boot0 loads from the card's TOC1 package to
`0x47000000`. It reads the two boot slot headers, copies the newest slot whose
SHA-256 hashes match into memory, writes the OS contract and branches to the
image. [boot-slots.md](../../../docs/boot-slots.md) describes the slot format
and the loading rules. [card-boot.md](../../../docs/designs/card-boot.md)
describes the watchdog rules that return the board to FEL.

## Builds

One source builds three monitors (`cmake/a733-standalone-boot.cmake`):

| Target | Behaviour after a slot loads |
| --- | --- |
| `a733-stage2` | Enters the slot's image |
| `a733-stage2-armed-stop` | Never enters the image. In a boot-once boot it resets the system through the watchdog's software reset register |
| `a733-stage2-expiry-stop` | Never enters the image. In a boot-once boot it stops restarting the watchdog and waits for the expiry |

The monitor's code may occupy 32,768 bytes before the fixed cold report. The
flat binaries of the three builds are 32,272, 32,056 and 32,072 bytes. The loader, admission and
CPU control code build with `-Oz`, the SD driver with `-Os`, and the SHA-256
code with `-O2`.

## Hashing with the SHA-256 instructions

While a slot loads, `a733_stage2_hashing` (`cpu.c`) clears CPTR_EL3.TFP so that
FP/SIMD instructions do not trap, and turns on the instruction cache. When
ID_AA64ISAR0_EL1.SHA2 reports the SHA-256 instructions, the loader hashes with
them (`drivers/storage/storage_digest_ce.S`); otherwise it hashes with the C
code, which gives the same digest. After the load the function turns the
instruction cache off, invalidates it with `IC IALLU` and restores the saved
CPTR_EL3, so the entry-state check (`admission.c`) and the OS image see the
same SCTLR_EL3 and CPTR_EL3 that boot0 left.

The data cache stays off. With the MMU off, every data access is
Device-nGnRnE whatever SCTLR_EL3.C holds, and on the Cortex-A55 setting C
without the MMU would only let instruction fetches allocate in L2 and L3. The
instruction cache needs no translation, and `IC IALLU` removes every line it
holds. An identity-mapped MMU would make the loaded bytes cacheable. It would
also need translation tables, invalidation of each 128 KiB piece that DMA
writes, a clean of the payload before entry, and a change to the DMA ownership
rule that refuses caches on. The predicted hash time of the SHA-256 loop
leaves it at most about 0.15 s to save on a 10.5 MB payload.

The loop keeps the 64 round constants in vector registers and loads each
64-byte block with 64-bit element loads, at most eight Device reads per block.
Device memory faults on an unaligned element, so
`storage_digest_add_extensions` passes the loop only blocks at an 8-byte
aligned address and hashes any other block in C. Per 64-byte block the loop runs about 100 instructions
(`checks/storage-digest.py` counts them under emulation), against about 2,240
for the C code.
[boot-slots.md](../../../docs/boot-slots.md#load-time) gives the predicted load
time, which no board has measured yet.

## Entry from the card first stage

The monitor accepts two entry states. In the first, WDT0 is disarmed and RTC
general-purpose register 2 (GP2) is zero. In the second, the card first stage
has run its cold path (`boot/a733/card-fel-gate.S`): GP2 holds its record, and
WDT0 holds mode `0xb1` (16 s) with configuration 1 and output 2. Any other
state is refused after loading.

In the second state the monitor restarts WDT0 first, then clears GP2 and
requires the clear to read back. It stores the record it read in report word
`reserved1[22]` (byte offset 368). While loading it restarts WDT0 after every
card read, so the 16 s interval does not expire during a load; each read is
bounded by 0.5 s.

`a733-stage2` enters the image when the stored record marks a boot-once boot
(`0x1000`) or the slot header carries the autonomous-boot flag. It reads the
WDT0 state again, closes boot0's console UART0, writes the restart key once
and writes the contract. Every other entry, including the first state, returns
to FEL through ROM `0x20` with status 8 and detail `0xb1`.

Only a matching [one-shot trial](../../../docs/boot-slots.md#try-a-candidate-on-a-working-image)
can select a pending image. Stage 2 verifies the fallback before loading
that image and sets GP2 to boot the card normally on the next reset.

## The contract

The contract at `0x42004000` is `struct a733_smp_contract`
(`platform/a733-smp-cached/boot.h`), version 3, with the OS contract magic
written last. The restart's counter value is the epoch, `armed_at` and the
lease. The slot header supplies the generation and the image's build ID.
`boot_source` is 1, which names a card boot, and `volume_base` and
`volume_bytes` are zero: the image mounts the card's FAT32 partition and reads
its configuration and firmware from files there. The report carries the
card identity and [trial details](../../../include/a733_card_trial.h)
at byte 400. The trial contract repeats the slot and attempt.

Stage 2 loads nothing but the slot's extents and writes no memory outside its
report, the result record at `0x42000000` and the contract.

## Host checks

From the repository root:

```sh
cache="$HOME/.cache/sunstoneos"
build="$cache/build/stage2"
"$cache/bin/cfg.sh" "$PWD" "$build" -DSUNSTONE_A733_STAGE2=ON
cmake --build "$build" --target a733-stage2 a733-stage2-armed-stop a733-stage2-expiry-stop -j8
python="$cache/venv/bin/python3"
"$python" -B checks/stage2-entry.py --build "$build" --output NEW1
"$python" -B checks/stage2-entry.py --build "$build" --variant armed-stop --output NEW2
"$python" -B checks/stage2-entry.py --build "$build" --variant expiry-stop --output NEW3
"$python" -B checks/standalone-boot-loader.py --build "$build" \
  --boot0 "$cache/sources/board-boot/boot0_sdcard_orangepizero3w.fex" --output NEW4
```

Each output directory must be new. `stage2-entry.py` runs the linked entry
function with modeled watchdog, console and counter registers. It checks every
contract field, the single watchdog write and the entry decision.
`standalone-boot-loader.py` runs the linked loader from a modeled card. Neither
check models the card's electrical state or a physical reset.

## Reports

The stage-2 report at `0x47008200` holds the status and detail
([status table](../../../docs/boot-slots.md#the-loader-selects-the-newest-verified-slot)).
It is in DRAM and does not survive a reset. Stage 2 also writes its progress,
its SD admission snapshot and its finish or exception record to the RTC
general-purpose words `0x07090100..0x0709011c`, which a WDT0 reset keeps
([card-boot-chain.md](../../../docs/designs/card-boot-chain.md), "Stage-2
progress words").

`a733-stage2.bin` is a cold boot0 monitor payload. Its predecessor and CPU
ownership checks refuse a FEL entry, so it cannot be launched as an image
uploaded over FEL.
