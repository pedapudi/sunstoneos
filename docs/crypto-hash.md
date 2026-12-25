# Retired: Native SHA streams share one crypto-engine owner

This page described the hash and Hash-based Message Authentication Code (HMAC)
stream driver (`drivers/crypto/a733_ce_hash.c`), which was deleted on
2026-12-17 when `apps/os/ce.c` took over the Crypto Engine (CE). The OS now
exposes digests and HMACs through `ss_ce_hash` in
[include/sunstone_ce.h](../include/sunstone_ce.h), documented in
[security engines](security-engines.md). The records in
[crypto-hash.jsonl](evidence/crypto-hash.jsonl) cite this path. The archived
page is available with `git show 31af6c937~1:docs/crypto-hash.md`.
