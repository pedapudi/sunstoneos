# Retired: Cold SD boot supplies the resident OS and recorded recognition inputs

This design described the session-based card bundle (typed session, SID binding, cold session) that the card boot used. It was retired on 2026-12-13 with the session. The card now boots the OS image from a slot and reads its inputs as files on the FAT32 partition: [boot slots](../boot-slots.md) and [card boot](card-boot.md).

The design as it stood, which the runs in [docs/evidence/autonomous-card-os.jsonl](../evidence/autonomous-card-os.jsonl) cite by this path, is [docs/history/autonomous-card-os-20261213.md](../history/autonomous-card-os-20261213.md).
