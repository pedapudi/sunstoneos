# Retired: Cold SD boot supplies the resident OS and recorded recognition inputs

This design described the retired session-based microSD card bundle, which
packaged typed session records bound to one board's Security ID (SID) alongside
the OS image. It was retired on 2026-12-13 when session records were removed.
The card boot path now loads an OS image from a verified boot slot and reads
configuration, firmware, and application inputs as files on the card's FAT32
partition. See [boot slots](../boot-slots.md) and [card boot](card-boot.md)
for the current design.

Committed board runs in
[docs/evidence/autonomous-card-os.jsonl](../evidence/autonomous-card-os.jsonl)
still cite this path. The archived text as it stood at retirement is preserved
in Git history at `docs/history/autonomous-card-os-20261213.md`.
