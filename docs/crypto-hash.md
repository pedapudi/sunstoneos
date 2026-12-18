# Retired: Native SHA streams share one crypto-engine owner

This page described the hash and HMAC stream driver (`drivers/crypto/a733_ce_hash.c`), deleted on 2026-12-17 when `apps/os/ce.c` took over the engine; the OS now offers digests and HMACs through `ss_ce_hash` ([include/sunstone_ce.h](../include/sunstone_ce.h)). The records in [crypto-hash.jsonl](evidence/crypto-hash.jsonl) cite it by this path. The page as it stood is `git show 31af6c937~1:docs/crypto-hash.md`.
