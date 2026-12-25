# Route the shared SRAM to the NPU in every NPU startup

**Status.** Implemented in the Neural Processing Unit (NPU) startup sequencer
and runtime backend, demonstrated on both boards for routing correctness and
repeated local stops and restarts, and host-tested for second-start adoption
and failure classes. Evidence records live in
[npu-sram-route.jsonl](../evidence/npu-sram-route.jsonl) and
[NPU status](../status/npu.md).

## Problem and reference

The A733's 512 KiB shared Static RAM (SRAM) appears in the CPU physical address
space at `0x00074000`–`0x000f3fff` and serves as the NPU's internal SRAM. Bit 1
of System Control (SYSCTRL) register `0x03000008`, which the user manual does
not document, selects which side owns that SRAM. Setting bit 1 routes the SRAM
to the CPU, and clearing bit 1 routes it to the NPU.

- The boot Read-Only Memory (ROM) sets bit 1 at ROM offsets `0x20c`–`0x220`
  before using its stack at `0x000f3400` in that SRAM. The USB FEL loader
  scratchpad at `0x000ee800` also resides inside that range. Cold reset at
  `0x0` sets bit 1 before touching the SRAM.
- Board U-Boot clears bit 1 and reads it back during board initialization
  before changing any NPU clock or reset.

Images loaded over FEL bypass U-Boot, so both boards enter SunstoneOS with
`0x03000008` equal to `0x2` (CPU routing). Board runs proved that NPU jobs
produce wrong outputs while the SRAM stays routed to the CPU and match the
simulator reference once bit 1 is cleared (`npu-sram-route-routing-effect`).

The vendor Linux kernel powers domain 4 before changing any NPU clock or reset
([NPU reference backsolve](../reference-backsolve-npu.md)). Its NPU driver
compiles out runtime power management, and the platform bus attaches the device
to power domain 4 and powers it on before probe. The SunstoneOS startup
sequencer follows that same order.

## Startup sequence

`a733_npu_startup_step` runs six hardware stages on the bound Exception Level 1
(EL1) bootstrap task ([npu-startup.md](../npu-startup.md)).

1. **Tokens and supply.** Acquire the clock, DCDC2 rail, and PCK resource
   tokens, then wait for the power-domain owner to verify DCDC2 at 800 mV.
2. **Register pass and domain-4 request.** Under the shared register lock, run
   the owner's domain-4 check and the read-only register pass, which requires
   SYSCTRL `0x03000008` bit 1 set (the boot ROM's routing). Refusal here writes
   nothing and releases the software tokens. Otherwise the step requests domain
   4 ON through its row. When domain 4 is OFF, startup waits for ON before
   touching `PLL_NPU`. When domain 4 is already ON, the owner adopts it without
   a PCK-600 write while startup moves on to `PLL_NPU`.
3. **Row completion.** Wait for the power service to answer the domain-4 row
   within `A733_POWER_PCK_BOUND_US` (10 ms) plus two ticks. Any failure from
   this stage onward retains all tokens.
4. **`PLL_NPU`.** Apply the method-2 enable table ([npu-pll.md](../npu-pll.md)),
   verify an adopted PLL word unchanged, or run the vendor retune sequence if
   locked at the other supported rate, then verify three consecutive `LOCK`
   reads and the 20 µs settle.
5. **Open.** Under one register-lock acquisition, open the PLL output gate,
   re-read SYSCTRL `0x03000008` bit 1 to verify it is set, clear bit 1 with
   readback while NPU resets remain asserted, and apply the local open table to
   release AHB, AXI, and core resets and open the bus and module gates. Wait
   2 ms for hardware settle.
6. **Final readback.** Verify domain 4 ON, bit 1 clear, open gates, released
   resets, and locked `PLL_NPU` with output open. Publish `window_open = 1` and
   return `A733_NPU_PLATFORM_READY`.

Clearing bit 1 happens after `PLL_NPU` locks and opens its output gate and
immediately before the first write to `CCU+0xb04`. The register pass proved
that the NPU resets are asserted and its gates closed, and the exclusive
NPU-local clock token blocks concurrent writers.

After the controller's `CLOSE` succeeds, `a733_npu_startup_stop` clears
`window_open`, applies the local stop table (module gate off, bus gate off,
AHB, AXI, and core resets asserted), and sets bit 1 back to 1 with readback.
Startup fault containment (`contain()` in `a733_npu_startup.c`) applies the
same local stop and restores bit 1 whenever the NPU-local clock token is held.

The native allowlist adapter
([`a733_npu_platform_native.c`](../../drivers/npu/a733_npu_platform_native.c))
permits modifying only bit 1 of `0x03000008`, and only while `CCU+0xb04` holds
the AHB, AXI, and core resets asserted with the bus gate closed and `CCU+0xb00`
holds the module gate closed.

### A second start in one power lifetime

Local stop leaves `PLL_NPU` locked at the active profile with its output gate
open and leaves power domain 4 ON. A subsequent startup or restart in the same
power lifetime adopts `PLL_NPU` when `CCU+0x2a0` matches `0xf8104600` (852 MHz)
or `0xf8305100` (492 MHz), ignoring inherited reserved bit 24, with gate
controls at `CCU+0x1920` and `CCU+0x19a0` set. Adoption writes neither the PLL
nor its gate controls, matching the vendor kernel's enable helper. A PLL locked
at the other supported profile runs the retune sequence instead. Any other
enabled PLL state refuses before writing any local register. In the host model,
a second start with adoption takes 4,414 µs (`npu-sram-route-host-cost`).

## Register window

`struct a733_npu_startup` holds an atomic field `window_open`. The bootstrap
task stores 1 with release ordering upon reaching `READY` and stores 0 at the
start of `a733_npu_startup_stop` or on any startup fault. Before every NPU
Memory-Mapped I/O (MMIO) read or write,
[`a733_npu_runtime.c`](../../drivers/npu/a733_npu_runtime.c) checks
`a733_npu_startup_window_open` using an acquire load and refuses the access
when it reads 0. A refused access touches no bus register, faults the
controller with an I/O error, and retains resources. Because `READY` requires
the SRAM routed to the NPU, an open window guarantees NPU ownership of the
shared SRAM at the cost of one acquire load and compare per MMIO access.

The raw register adapter ([`npu_native.c`](../../platform/a733/npu_native.c))
carries no startup object or window check and is used directly only in host and
QEMU unit models.

## Exit paths and watchdog resets

In the integrated OS image, `reboot`, `reboot usb`, and clean application
shutdown (`ss_finish`) close the NPU service and execute `a733_npu_startup_stop`
at EL1, which restores bit 1 to CPU routing before reset or return to FEL. On a
startup fault, `contain()` restores bit 1 if the register lock can be acquired
within `A733_NPU_CONTAIN_US` (2,000 µs).

If an unrecoverable hang triggers the hardware watchdog (`WDT0`) while bit 1 is
clear, the board resets into the boot ROM without running EL1 local stop. A
cold reset enters the ROM at `0x0`, which sets bit 1 before touching the SRAM.
A forced-FEL warm reset enters at `0x20`, which zeroes `0x00044000`–`0x000f3ffc`
before reaching `0x20c`. What SYSCTRL retains across a `WDT0` reset has not
been independently measured on hardware ([resident NPU](resident-npu.md)).

## Shared SRAM exclusion while routed to the NPU

- **OS image layout.** All loadable segments and runtime pools live in DRAM,
  outside `0x00074000`–`0x000f3fff`.
- **EL1 page tables.** The first gigabyte of physical address space is mapped
  as Device memory (`platform/a733/cpu_coherence.c`), which prevents speculative
  CPU fetches or prefetches into shared SRAM.
- **Boot ROM.** The boot ROM stack (`0x000f3400`) and FEL scratchpad
  (`0x000ee800`) are inactive while SunstoneOS runs and are accessed again only
  after reset or FEL return.

## Failure classes

- **Register-pass refusal (including bit 1 already clear or unadoptable PLL).**
  Nothing is written and all software tokens are released.
- **Domain-4 row refused after an inherited ON read.** `PLL_NPU` may already be
  enabled or locked with its output gate closed. All tokens are retained, NPU
  resets remain asserted, and shared SRAM stays routed to the CPU.
- **Domain-4 ON timeout.** Tokens and row are retained with no NPU clock,
  reset, or routing write.
- **Routing write readback mismatch.** The register lock and all resources are
  retained before any reset is released.
- **MMIO access while `window_open` is 0.** The runtime refuses the bus access
  and faults the controller, retaining resources.
- **Restore readback failure at local stop.** The sequencer returns `RETAINED`
  and latches failure.

## Checks

- [`checks/npu-startup-host.c`](../../checks/npu-startup-host.c) runs the
  sequencer with the real PMIC provider, rail ledger, clock registry, GPU/PCK
  resource manager, and power-domain owner. It verifies domain-4 power-on
  before the first local CCU write, SRAM routing between PLL output open and
  the first reset release, `window_open` gating, refusal of pre-routed SRAM,
  retention on ignored writes and failed restores, and `--second-start`
  adoption with bit 24 clear and set.
- [`checks/npu-startup.c`](../../checks/npu-startup.c) runs the sequencer on
  two QEMU cores under FreeRTOS.
- [`checks/npu-stop-native.py`](../../checks/npu-stop-native.py) tests the
  linked native allowlist adapter in Unicorn, including refusal of routing
  writes while any reset is released or the module gate is open.
- [`checks/accelerator-shared-owner.py`](../../checks/accelerator-shared-owner.py)
  exercises shared GPU/NPU startup and retirement composition with the register
  window active.

## Figures

| Figure | Value | Record |
| --- | --- | --- |
| Boot to READY, domain 4 OFF at entry, host model | 4,628 µs, 4 calls | `npu-sram-route-host-cost` |
| Second start, `PLL_NPU` and domain 4 adopted, host model | 4,414 µs, 6 writes, 3 `LOCK` samples | same |
| Routing effect on hardware | Outputs match the reference only with NPU SRAM routing | `npu-sram-route-routing-effect` |
| Images changed by the routing rollout | 22 of 68 ELF files | `npu-sram-route-image-comparison` |

[Resident soak 1797184389530580263-b2e185c4](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/designs/npu-sram-route.md#L61-L66)
