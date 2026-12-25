# Retired: Cached SMP results over USB

The standalone `a733-smp-observe` diagnostic image, its CMake definition
(`cmake/a733-smp-observe.cmake`), its platform patches
(`platform/a733-smp-observe/`) and its host check (`checks/a733-smp-observe.py`)
were removed from the tree after the integrated OS image adopted the shared
USB0 result and console transport ([apps/os/usb0.c](../apps/os/usb0.c),
[a733-smp-cached.md](a733-smp-cached.md)).

The retired image combined the cached eight-core diagnostic with a USB0
programmed-I/O (PIO) bulk vendor interface (`1f3a:efe8`, revision `0101`,
endpoints `02` OUT and `81` IN, 64-byte challenge requests with magic
`53534f53` and 528-byte SHA-256-sealed responses with magic
`415337334f425331`). Its host-only instruction-model and digest evidence
remains cached under `~/.cache/sunstoneos/evidence/smp-observe-20261016/`. The
image never ran on physical hardware.
