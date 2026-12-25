# NPU PLL enable table

The [startup sequencer](../drivers/npu/a733_npu_startup.c) holds the `PLL_NPU`
method-2 enable table, the rate-change (retune) table, and the control-word
checks as private static data. A Phase-Locked Loop (PLL) multiplies the board's
24 MHz crystal reference clock up to the hundreds of megahertz required by the
Neural Processing Unit (NPU). The sequencer runs the PLL table under the shared
platform register lock after power domain 4 is ON, waits for the `LOCK` status
bit to stabilize, and opens the PLL output gate at the start of the local open
stage ([npu-platform.md](npu-platform.md)).

Both boards passed native startup and inference at the default 852 MHz
operating point, and port 3-1 completed live stopped-PLL switching between
852 MHz and 492 MHz ([NPU status](status/npu.md)). Both operating points run at
800 mV on the shared DCDC2 rail, which the [power-domain owner](power-domains.md)
verifies once per boot. The PLL's internal Low-Dropout regulator (LDO) is a
separate on-chip control bit inside the PLL register.

## Source basis

The pinned *A733 User Manual V1.00* (central source-lock identity
`a733-user-manual-1.00`) defines the `PLL_NPU` hardware behavior.

| Manual section | Requirement |
| --- | --- |
| 4.1.4.1, pages 25–27 | Method-2 enable for a disabled PLL, with a warning that enabling or disabling a PLL can disturb other PLLs |
| 4.1.4.2 | Three consecutive `LOCK` observations separated by at least 3 µs |
| 4.1.4.6, 4.1.6.255, and 4.1.6.264 | Dedicated software gate enabled before selecting No-Auto, with effective gate status checked |
| 4.1.6.56–60 | PLL enable, internal LDO, lock control, output gate, multiplier and divider factors, modulation, and bias fields |
| 4.1.6.76, 114–116, and 120–124 | MBUS, video encode and decode, NPU, and DRAM0 consumer selectors and gates |

The pinned board kernel at commit
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` uses the same PLL register
(`CCU+0x2a0`), 24 MHz reference parent, multiplier `N` (range 53–105), and
output divider `P0`. Its lock helper waits for three `LOCK` observations spaced
3 µs apart, caps the wait at 100 reads, and waits another 20 µs before opening
the output gate. [`checks/npu-pll.py`](../checks/npu-pll.py) verifies the
profile math and register sequence against these pinned sources and records
their SHA-256 digests.

## Two profiles and the rate change

By default, the register pass selects the highest operating point that the
vendor table lists at the inherited 800 mV supply for the chip's Security ID
(SID) speed bin
([job overhead design](designs/npu-job-overhead.md#default-operating-point)).
For speed-bin columns `vf0201`, `vf0400`, and `vf0500` (codes `0x12`, `0x04`,
and `0x05`, which include both boards at code 4), that default is 852 MHz.
Every other bin code is refused before any local write because its vendor top
point requires a different DCDC2 voltage or has no table row. Before task
binding, `a733_npu_startup_rate` can select an explicit profile of 492 MHz or
852 MHz. Both profiles derive from the 24 MHz reference, lie inside the board
kernel's `N` range of 53–105, and use `M1 = 1` at 800 mV.

| Rate | Multiplier `N` | Output divider `P0` | Oscillator | Factor field (`0x0070ff02`) |
| --- | --- | --- | --- | --- |
| 852 MHz (default for `vf0201`, `vf0400`, `vf0500`) | 71 | 2 | 1,704 MHz | `0x00104600` |
| 492 MHz (optional low mode) | 82 | 4 | 1,968 MHz | `0x00305100` |

An explicit 852 MHz selection is admitted only for a speed bin whose column
lists 800 mV for 852 MHz in both 24 MHz and 26 MHz oscillator tables. The
register pass reads SID word `0x0300624c`, extracts bits 23:16 (`dvfs_bak`)
when nonzero or otherwise bits 15:8 (`dvfs_ori`), and maps that code through
`vf_mapping_table` (`sun60iw2p1-cpu-vf.dtsi` lines 3–17). The 852 MHz row
(lines 2069–2091) lists 800 mV in both oscillator columns for `vf0200` (`0x02`),
`vf0201` (`0x12`), `vf0400` (`0x04`), `vf0500` (`0x05`), and `vf0501` (`0x15`).
Every other code refuses before any write, including an unprogrammed 0, columns
missing from the NPU table (`vf0100`, `vf0101`, `vf0300`, `vf0600`), and
`vf0401` (which lists 820 mV). Both current boards read code 4 (`vf0400`).

When an earlier startup left `PLL_NPU` locked at the other supported profile
with its output gate open and gate controls set, or when the OS calls
`a733_npu_startup_retune` or `a733_npu_startup_retune_until` on a stopped NPU,
the sequencer retunes the PLL in the order of the board kernel's
`ccu_nm_set_rate` under `CONFIG_AW_STANDARD_CCU` (`ccu_nm.c` lines 250–344).

1. Close the output gate (bit 27).
2. Write the new `N`, `P0`, and `M1` factor fields in one write.
3. Clear lock enable (bit 29), then set lock enable again.
4. Wait for three consecutive `LOCK` observations and the 20 µs settle.
5. Open the output gate again (during the open stage on startup, or immediately
   in `a733_npu_startup_retune_until`).

Every write is verified by readback. Rate changes occur only while the NPU
module and bus gates are closed and the NPU resets are asserted.

## Entry state, table, and LOCK

When `PLL_NPU` starts disabled, the register pass requires PLL enable (bit 31),
lock enable (bit 29), `LOCK` (bit 28), and output gate (bit 27) all clear.
Reserved bit 24 may be either clear or set, while every other bit outside the
documented fields must be clear. The initial read captures bit 24 once, and
every later PLL comparison requires that captured value to remain unchanged.
The LDO and factor fields may hold any initial value because the enable table
overwrites them. The register pass also requires the `PLL_NPU` pattern and bias
words (`CCU+0x2a4`–`+0x2b0`) at their reset values and verifies that the video
encode, video decode, NPU, and DRAM0 consumers are idle or clocked from other
sources ([npu-startup.md](npu-startup.md)).

The A733 User Manual marks bits 26:23 reserved without requiring software to
clear them. The pinned kernel's `ccu_nm.c` and `ccu_gate.c` preserve bit 24
across read-modify-write updates without assigning a frequency or spread-spectrum
role to it. Preserving the captured bit 24 avoids unintended changes, while
rejecting any unexpected drift during table writes, `LOCK` sampling, pre-open,
final check, or local stop retains resources. Bit 24 never appears in a writable
mask.

The method-2 enable table applies six steps in order, verifying each by readback.

1. Set the software gate enable at `CCU+0x1920` bit 16.
2. Set No-Auto at `CCU+0x1920` bit 0.
3. Enable the internal LDO at `CCU+0x2a0` bit 30.
4. Write the selected profile's factors (`0x00104600` for 852 MHz or
   `0x00305100` for 492 MHz) into `N`, `P0`, and `M1`.
5. Set PLL enable at `CCU+0x2a0` bit 31.
6. Set lock enable at `CCU+0x2a0` bit 29.

`LOCK` (bit 28) is read-only status, so the table writes it as zero and ignores
it on readback. The output gate (bit 27) stays closed until lock settles.

After releasing the shared register lock, the sequencer waits for `LOCK` using
the parameters shared with the CPU clock and video decoder in
[`include/a733_pll_lock.h`](../include/a733_pll_lock.h). The wait reads
`CCU+0x2a0` until three consecutive reads show `LOCK`, up to 100 reads, spacing
each read at least 3 µs after the previous read completed, then waits 20 µs
after the third read. Only the holder of the exclusive `PLL_NPU` clock token
writes this register, so sampling requires no lock. In OS builds
(`SUNSTONE_A733_OS`), the wait sleeps between samples using compare-timer
deadlines (`sunstone_deadline_wait_until`). In standalone and host models,
`a733_pll_lock_wait` spins on the raw counter. The open stage checks that the
control word equals `0xe0000000 | factors | LOCK | inherited_bit24`, then opens
the output gate to reach `0xe8000000 | factors | LOCK | inherited_bit24`. If
`LOCK` never stabilizes, startup retains every token with the output gate
closed.

## Adopting a running PLL

Local stop leaves `PLL_NPU` enabled and locked with its output gate open. A
restart or a later startup in the same power lifetime finds `0xf8104600`
(852 MHz) or `0xf8305100` (492 MHz), plus the captured bit 24 when set, with
gate control bits at `CCU+0x1920` (`0x10001`) and effective gate status at
`CCU+0x19a0` (bit 16) set. When the running rate matches the target profile,
the sequencer adopts it with no PLL or gate-control write, re-reads the control
word under the register lock, samples `LOCK` three times, and leaves the output
gate open. This matches the board kernel helper (`ccu_gate.c:171-174`), which
returns without a write when enable, LDO, and output gate bits are already set.
When the running rate matches the other supported profile, startup runs the
retune sequence above. Any other enabled state (unrecognized factors, closed
output gate, cleared gate controls, or missing `LOCK`) refuses before any write.

## Enabling the PLL while DRAM runs

The sequencer enables `PLL_NPU` from a DRAM-resident FreeRTOS task. The board's
Linux driver does the same at the pinned revision. `vip_drv_device_platform.c`
calls `clk_set_rate(pclk)` and `clk_prepare_enable(mclk)` with `PLL_NPU` as
parent, and the CCU clock core (`drivers/clk/clk.c:2278`) enables
`CLK_SET_RATE_UNGATE` clocks before updating their rate.

That Linux precedent does not eliminate the analog risk noted in the manual,
which warns that enabling a PLL can disturb other PLLs. Safe operation still
requires independent DRAM and PHY clock sources, exclusive `PLL_NPU` software
ownership, and no autonomous parent-selector writers. Whereas the Linux helper
only logs a warning on a lock timeout, the SunstoneOS sequencer retains the
failure without opening the output gate.

## Native write rules

The [native register adapter](../drivers/npu/a733_npu_platform_native.c)
enforces five rules on `PLL_NPU` writes (`CCU+0x2a0` and `CCU+0x1920`).

- `LOCK` (bit 28) is never written as 1.
- PLL enable (bit 31) and internal LDO enable (bit 30) are never cleared.
- Factor fields change only to `0x00305100` (492 MHz) or `0x00104600` (852 MHz)
  and only while the output gate (bit 27) is closed.
- The output gate opens only when PLL enable, LDO enable, lock enable, and
  `LOCK` are all already set.
- The software enable and No-Auto bits at `CCU+0x1920` are never cleared.

These register checks backstop table bugs while the clock-lease token remains
the ownership authority.

## Checks

- [`checks/npu-pll.py`](../checks/npu-pll.py) verifies the manual sections,
  kernel multiplier bounds, and enable/retune order against cached primary
  sources.
- [`checks/npu-startup-host.c`](../checks/npu-startup-host.c) exercises cold
  enable, `LOCK` timeout retention, `--second-start` adoption with bit 24 clear
  and set, `--inherited-pll` drift detection and refusal of reserved bits 23,
  25, and 26, and `--retune` transitions between 492 MHz and 852 MHz.
- [`checks/npu-stop-native.py`](../checks/npu-stop-native.py) tests the linked
  native adapter's PLL write allowlist in Unicorn.

Earlier host check records remain archived in
[npu-pll.jsonl](evidence/npu-pll.jsonl).

[clk.c](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/drivers/clk/clk.c#L2278)
