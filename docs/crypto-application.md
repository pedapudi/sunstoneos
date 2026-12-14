# CE clock provisioning

The CE clock driver (`drivers/crypto/a733_ce_clock.c`) brings the Crypto Engine's
clocks and resets up from their reset state. The OS CE owner (`apps/os/ce.c`)
uses it; the engine inventory and qualification are in
[security engines](security-engines.md). The standalone hash, HMAC and AES image
that this document described until 2026-12-13 was deleted with the board
session; it never ran on the board (docs/status/security.md).

The [clock source manifest](../drivers/crypto/clock-sources.json) pins the A733
manual and effective kernel clock, reset and CE sources. The fixed provider
runs on the FreeRTOS CPU. It uses the existing CE exclusive token and stable
oscillator, normalized reference, PERI0 and fabric leases. It neither changes
parent PLLs nor enables entropy features.

Under the board register mutex, the provider checks CE clock fields at CCU
`0xac0` against mask `0x8700001f` with value zero, and local gates/resets at
`0xac4` against mask `0x30003` with value zero. MBUS bit 2 must be clear, while
neighboring gate bits selected by `0x40302` must already be set. Those bits are
real neighboring gates, despite the kernel helper's key naming. Every write
preserves them and every other field outside the CE mask.

The provider selects PERI0-400 with divider one while the module gate is off.
It then releases CE and SYS reset, enables the CE bus gate, module gate, MBUS
bit 2 and SYS gate in the pinned CE initialization order. Each write has full
readback, authority and deadline checks. Final local state must match CE400
before any CE client is constructed.
