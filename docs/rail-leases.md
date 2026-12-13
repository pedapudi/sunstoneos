# The rail ledger is the only authority for PMIC outputs

The rail ledger records which software owner holds each AXP8191 output that
the images use, and in which mode. The PMIC provider writes an output only
under an exclusive ledger token, and it writes only the CPU rails DCDC3 and
DCDC5, so no other output changes after boot. The ledger performs no I2C
transaction, voltage change, clock operation or electrical qualification. A
usable lease still requires verified board wiring, voltage, enable state,
settling time and exclusion of other firmware. The
[PMIC provider](pmic-runtime.md) separately owns S_TWI0 and its pins.

The public API is [a733_rail_leases.h](../include/a733_rail_leases.h). Private
storage is initialized once before concurrent access and stays at its address
for the platform lifetime. Status: implemented and host-modeled; no physical
rail behavior is qualified by it.

## Fifteen outputs are accepted

The ledger accepts the fifteen outputs that production code acquires: DCDC1,
DCDC2, DCDC3, DCDC4, DCDC5, DCDC8, DCDC9, BLDO1, BLDO2, BLDO5, CLDO1, CLDO2,
CLDO3, CLDO5 and ELDO6. Every other output in the pinned U-Boot table
(`drivers/sunxi_power/pmu_axp8191.c` at revision
`b791be842935b27268ae3d00e943a9075495f30a`) is refused with `INVALID`. The rail
enum keeps all 39 table entries in table order, and a rail mask uses
`A733_RAIL_BIT(enum_value)`.

DC1SW1 and DC1SW2 use DCDC1's voltage selector. They are accepted as aliases:
reserving any of the three reserves all three in the same mode, and exclusive
wins when shared and exclusive requests name the same group. Other outputs'
enable bits share PMIC bytes; the provider serializes read-modify-write
operations and preserves every unowned bit.

## Exclusive excludes every other holder

A shared holder excludes exclusive holders of its outputs, and an exclusive
holder excludes every other holder. The ledger keeps the union of exclusive
masks and a count of shared holders per output, so admission compares two masks
instead of scanning holders. An exclusive token grants a selector write only for
DCDC3 and DCDC5; on any other output it only excludes other holders.

The PMIC rail ledger grants authority to change a rail. The clock registry's
`A733_POWER_DCDC2` scope reserves a legacy clock scope. The GPU resource
manager's ordinary DCDC4 lease verifies the inherited voltage for its
registered GPU client.

## A token names its slot

The image declares one holder record for every simultaneous rail lease its
providers and enabled consumers can take. The token holds the slot index in
the fewest low bits that cover those records and the generation above it.
Status, poll, release and borrow authenticate one record. When every
declared holder is in use, acquisition returns `BUSY` and preserves the
caller's output. Borrow records cover outstanding PMIC requests and
peripheral borrows.

`a733_rail_acquire` admits the request and returns `PENDING` with the token;
`a733_rail_poll` returns `READY` on its first call without bus access. The
pair keeps the existing poll call sites working. Changing acquire to return
`READY` and removing the poll calls belongs to the consumers' packages.

## A borrow pins its parent token

A borrow pins its parent token for one PMIC request. The ticket stays at its
original address until `a733_rail_end_borrow`, and a copy cannot authenticate or
end it. Release returns `BUSY` while any borrow of the token remains, so a rail
cannot be released under a pending request. Borrow and status operations make
no timer or hardware callback.

## A counted power-domain row pins its token

The power-domain owner ([docs/power-domains.md](power-domains.md)) calls
`a733_rail_pin` when it counts a consumer's row and `a733_rail_unpin` after
domain 5 reaches OFF. A pin raises the holder's pin count, which borrows also
use, so release returns `BUSY` while the row is counted. A pin needs no borrow
slot. An unpin of a holder with no pin is corruption and latches a ledger
fault. A failed domain keeps its pins, so the token cannot be released while
the domain is uncertain.

## Faults latch in the power-authority state word

The ledger embeds the power-authority state word, one 64-byte line described in
[power.md](power.md). A ledger fault (a clock that runs backwards, a replaced
time source, a pinned parent that has disappeared, or `a733_rail_retain`) sets
`A733_POWER_LEDGER_FAULT`. All later status, borrow, release and acquire calls
then return `RETAINED`, and every reservation and borrow stays held.
Initialization also binds the clock registry to this word, so a registry fault
sets `A733_POWER_CLOCK_FAULT` there. One registry reports to one ledger.

The ledger lock is a nonblocking atomic flag; a busy ledger returns `BUSY`.
The only callback is the time source, which acquire and release call once.
Only trusted privileged code handles these records. Exact authentication and
address checks detect stale tokens and copied ledgers; they do not provide a
hostile-task memory sandbox.

## CPU rails hold no floor

DCDC3 and DCDC5 have one exclusive holder, the
[CPU clock driver](cpu-clock.md), which sets each rail to the voltage its
consumers' rates need: DCDC3 feeds only CPU-B, DCDC5 only CPU-L and the DSU.
The ledger records no boot baseline. boot0 writes no CPU rail, so the first
reading is the PMIC's 800 mV default or what an earlier image left raised,
and neither is a voltage any consumer needs.

## Measured cost

`checks/rail-leases-cost.py` compiles the ledger, registry and GPU manager with
the production flags (`-march=armv8-a -mstrict-align -O2`, tuned for the
Cortex-A55) and runs each operation once under Unicorn. It counts the
instructions outside the measuring wrappers and the 64-byte lines of the ledger,
registry and GPU manager that each operation touches. The configurations hold
42 clock and 16 rail leases, then 129 clock and 64 rail leases. The check
also fills the declared tables and verifies refusal and slot reuse.

| Operation | Instructions in both configurations |
| --- | ---: |
| Rail status | 41 |
| Clock token status | 49 |
| Rail acquire, poll and release | 380 |
| Borrow | 222 |
| End borrow | 86 |
| Authority check per PMIC transaction | 6 |

Equal instruction counts reflect the indexed lookup of the declared holders.
The power-domain row read costs 12 instructions with
one acquire load and no exclusive access; load/store exclusive instructions and
ARMv8.1 LSE atomics count as exclusive accesses. With `--limits`, which the gate passes (`GATE_RUNS`), the check
enforces the budgets of `docs/designs/power-authority.md`. The clock status budget is the sum of the instructions that the operation must do,
each with its reason in `CLOCK_STATUS_BUDGET`: the lookup and the registry entry and exit (45, the design measurement) and the retained-token
test that makes a retained token report FAULT (6, added by `a6124e535`). The cost still does not grow with the holders, which is what the check
protects; the instruction budget only keeps code from growing unnoticed in the poll that three drivers make against their tokens. The comparison with
a 128-slot ledger design is in [the evidence file](evidence/rail-leases.jsonl).

## Checks

- `checks/rail-leases-cost.py` measures the costs above and the power-domain
  row read.
- Acquire, poll and release for all fifteen outputs, refusal of every other
  output, exclusion, aliases, borrow capacity, fault retention and row pins
  are covered by a sanitizer run in the evidence file.

These checks establish metadata behavior only; physical PMIC, rail and
peripheral qualification remains pending.
