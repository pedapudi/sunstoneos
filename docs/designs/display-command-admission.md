# Validate CPU command spans before constructing display work

Status: implemented and host-tested. Physical pixels, interrupts and buffer
retirement are separate qualification requirements.

The G2D command builder accepts a 4096-byte output page and an operation
(`struct a733_g2d_operation`) that describes its geometry. These CPU spans are
validated independently of the device addresses written into the commands.

G2D rejects an operation that overlaps its output page (`a733_ranges_overlap_or_wrap`
in `drivers/g2d/a733_g2d.c`); otherwise clearing the page would change the
operation after geometry validation and before command construction. Operation and
output spans must have representable exclusive ends before the builder reads
the operation or writes commands.

The check runs once per command-bank construction: G2D adds one range-pair
predicate.
Accepted calls produce identical command bytes with the same copies and clears.
Refused calls leave all accessible input and output bytes unchanged. The change
adds no allocation, translation, lock, barrier, register access or scheduler
wakeup, and no clock, voltage or power-domain control.

## Checks

`checks/display-command-admission.py` tests G2D with adjacent and overlapping
operations, and wrapping spans under address and
undefined-behavior sanitizers. It compares accepted G2D pages with the earlier
builder across every admitted operation and RGB order. The result is in
[display-command-admission.jsonl](../evidence/display-command-admission.jsonl)
(`display-command-admission-host`).
