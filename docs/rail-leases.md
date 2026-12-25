# The rail ledger is the only authority for PMIC outputs

The rail ledger in [a733_rail_leases.h](../include/a733_rail_leases.h) and
[a733_rail_leases.c](../drivers/power/a733_rail_leases.c) tracks which driver
holds each AXP8191 Power Management Integrated Circuit (PMIC) output in shared
or exclusive mode. The [PMIC provider](pmic-runtime.md) separately owns the
S_TWI0 I²C bus and requires an exclusive rail token before issuing any PMIC
write. The ledger performs no I²C transfer, voltage measurement, or hardware
check.

Status is implemented and host-modeled. Physical rail stability and voltage
settling require separate board evidence.

## Accepted rails and write authority

`enum a733_rail` preserves all 39 outputs from the pinned U-Boot table
(`drivers/sunxi_power/pmu_axp8191.c` at revision
`b791be842935b27268ae3d00e943a9075495f30a`), indexed with
`A733_RAIL_BIT(rail)`. `A733_RAIL_ACCEPTED` admits the 15 outputs used by
production drivers plus the two `DCDC1` switch aliases. Every other output
returns `A733_RAIL_INVALID`.

- **Accepted rails.** `DCDC1`–`DCDC5`, `DCDC8`, `DCDC9`, `BLDO1`, `BLDO2`,
  `BLDO5`, `CLDO1`, `CLDO2`, `CLDO3`, `CLDO5`, and `ELDO6`.
- **Aliases.** `DC1SW1` and `DC1SW2` share `DCDC1`'s voltage register.
  Acquiring any of the three expands to all three, and exclusive mode dominates
  shared mode on overlap.
- **Exclusion and writes.** Shared holders exclude exclusive holders, and an
  exclusive holder excludes every other holder. The ledger maintains an
  `exclusive_held` bitmask and per-rail `sharers[]` counts so admission tests
  two bitmasks without scanning holders. An exclusive lease permits selector
  writes only for `DCDC3` (CPU-B), `DCDC4` (GPU), and `DCDC5` (CPU-L and DSU),
  plus power-on and power-off writes for `BLDO5` (radio I/O). On all other
  outputs an exclusive lease provides software exclusion only.
- **No boot floor.** `DCDC3` and `DCDC5` have one exclusive owner, the
  [CPU clock driver](cpu-clock.md), which sets the voltage required by active
  CPU and DSU rates. The ledger stores no boot-baseline floor.

The clock registry's legacy `A733_POWER_DCDC2` scope grants no rail authority.

## Slots, borrows, and power-domain pins

An image supplies one 64-byte `struct a733_rail_holder` cache line per
simultaneous rail lease and initializes the ledger once before concurrency.
Each token identifier packs its slot index in the low bits and a never-reused
generation above them, giving constant-time authentication in
`a733_rail_status`, `a733_rail_poll`, `a733_rail_borrow`, `a733_rail_pin`, and
`a733_rail_release`. When all holder slots are occupied, `a733_rail_acquire`
returns `A733_RAIL_BUSY` and leaves the output token unchanged.

- **Acquire and poll.** `a733_rail_acquire` admits the lease immediately and
  returns `A733_RAIL_PENDING`. `a733_rail_poll` delegates to `a733_rail_status`
  and returns `A733_RAIL_READY` on its first call with no bus access, keeping
  existing polling call sites intact.
- **Borrows.** `a733_rail_borrow` allocates one of `A733_RAIL_BORROWS` (10)
  slots and increments the parent holder's `pins` counter. The borrow struct
  must remain at its original address until `a733_rail_end_borrow`, and release
  returns `A733_RAIL_BUSY` while `pins` is nonzero.
- **Power-domain pins.** The [power-domain owner](power-domains.md) calls
  `a733_rail_pin` when counting a consumer row and `a733_rail_unpin` after
  domain 5 reaches OFF. Pins share the holder's `pins` counter without
  consuming a borrow slot.

## Fault isolation and the power-authority state word

The ledger embeds the 64-byte [power-authority state word](power.md#one-state-word-carries-power-readiness-and-revocation)
and binds the [clock registry](clock-leases.md) to it during
`a733_rail_leases_init` so registry faults set `A733_POWER_CLOCK_FAULT`.

- **Per-holder fault.** Calling `a733_rail_retain` after a device fault frees
  only that token's borrows, pins, and rail reservations with no deadline. The
  ledger and every other holder continue running. Any queued PMIC request
  referencing a cleared borrow expires cleanly at admission.
- **Global ledger fault.** A failed or backward time source, a missing pinned
  borrow parent, or an unpin on a holder with zero pins sets
  `A733_POWER_LEDGER_FAULT`. All subsequent ledger calls then return
  `A733_RAIL_RETAINED`.

The ledger lock is a nonblocking atomic flag (`busy`). A contended call returns
`A733_RAIL_BUSY`. Only `a733_rail_acquire` and `a733_rail_release` invoke the
monotonic microsecond clock callback.

## Measured cost and checks

`checks/rail-leases-cost.py --limits` compiles the ledger, clock registry, and
GPU resource manager with `-march=armv8-a -mtune=cortex-a55 -mstrict-align -O2`
and runs each operation under Unicorn at 42 clock / 16 rail leases and 129
clock / 64 rail leases. Identical counts in both sizes confirm constant-time
indexed lookup.

| Operation | Measured instructions | Design budget |
| --- | ---: | ---: |
| Rail status (one-rail token) | 41 | 60 (at most 3 cache lines) |
| Clock token status | 49–52 | 54 (`CLOCK_STATUS_BUDGET`: 45 lookup + 6 retained test + 3 DAIF mask) |
| Rail acquire, poll, and release | 380 | 450 |
| Borrow / end borrow | 222 / 86 | Constant in holder count |
| Authority check per PMIC transaction | 6 | 6 (1 acquire load) |
| Power-domain row state read | 12 | 100 (1 acquire load, 0 exclusive accesses) |

Ledger structure size is bounded at 1,632 bytes by static assertion, plus
64 bytes per declared holder. Historical sanitizer and comparison records live
in [docs/evidence/rail-leases.jsonl](evidence/rail-leases.jsonl)
(`tools/evidence.py table rail-leases`).
