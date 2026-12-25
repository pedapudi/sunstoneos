# Retired: A733 crypto-engine random output

This page described the layered Crypto Engine (CE) controller and the
SHA-256-conditioned 32-byte True Random Number Generator (TRNG) requests of
`drivers/crypto/a733_ce_engine.c`. That driver was deleted on 2026-12-17 when
`apps/os/ce.c` took over the engine as a single device owner. The records in
[crypto-engine.jsonl](evidence/crypto-engine.jsonl) cite this path. The current
engine owner and its limits are documented in
[security engines](security-engines.md). The archived page is available with
`git show 31af6c937~1:docs/crypto-engine.md`.
