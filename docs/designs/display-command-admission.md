# Validate CPU command spans before constructing display work

This check is implemented and host-tested. Physical pixels, interrupt delivery
and buffer retirement on hardware remain separate qualification requirements.

The 2D graphics accelerator (G2D) command builder in
[`drivers/g2d/a733_g2d.c`](../../drivers/g2d/a733_g2d.c) writes a Register
Command Queue (RCQ) into a caller-supplied 4,096-byte CPU page from a
`struct a733_g2d_operation` descriptor. Before emitting any command words, the
builder must validate those CPU memory spans independently of the device I/O
virtual addresses encoded inside the commands.

The builder calls `a733_ranges_overlap_or_wrap` to reject any call where the
operation struct overlaps the 4,096-byte output page or where either pointer
plus byte length wraps past the end of the address space. Without that check,
zeroing the output page at the start of command construction would overwrite
the operation struct after geometry validation had already passed. Both spans
must have representable exclusive end addresses before the builder reads the
operation or writes command bytes.

This validation adds one range-pair check per command-bank build. Accepted
calls emit byte-identical command pages using the same copies and clears, and
rejected calls leave every accessible input and output byte untouched. The
check adds no heap allocation, Input-Output Memory Management Unit (IOMMU)
mapping, lock, barrier, register access, scheduler wakeup, clock change,
voltage change or power-domain transition.

## Checks

[`checks/display-command-admission.py`](../../checks/display-command-admission.py)
runs on the host under AddressSanitizer and UndefinedBehaviorSanitizer. It
tests adjacent spans (which must pass), overlapping spans and wrapping spans
(which must fail without mutating output), and verifies that accepted G2D
command pages match the reference builder across every admitted operation and
RGB channel order. The host evidence record is
[display-command-admission.jsonl](../evidence/display-command-admission.jsonl)
(`display-command-admission-host`).
