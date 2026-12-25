# Retired: Repeated A733 hardware random-byte requests

This page described the entropy service of the layered Crypto Engine (CE)
driver (`drivers/crypto/a733_ce_entropy.c`), which was deleted on 2026-12-17.
The current CE owner (`apps/os/ce.c`) maintains a 256-byte bring-up True Random
Number Generator (TRNG) reservoir for the Wi-Fi station and the Secure Shell
(SSH) service ([radio entropy](radio-entropy.md)). Its output remains
unqualified for production security use because the hardware health registers
stay at their defaults and the TRNG exports no raw samples
([security engines](security-engines.md)). The records in
[entropy.jsonl](evidence/entropy.jsonl) cite this path. The archived page is
available with `git show 31af6c937~1:docs/entropy.md`.
