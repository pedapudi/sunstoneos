# Validate driver completion and timing

Writing a Memory-Mapped I/O (MMIO) register does not prove the peripheral has
applied the change. For example, the A733 CPU Phase-Locked Loop (PLL) can still
return its previous multiplier `N` while its `UPDATE` bit remains set. Checking
`N` before `UPDATE` clears can latch a false fault during a normal transition.

## Core rules

1. **Wait for documented completion before verifying.** Poll the peripheral's
   documented status bit (`UPDATE` clear, `LOCK` set, `BUSY` clear, `READY`
   set) or wait the documented minimum settle interval under an explicit
   deadline. An ordinary configuration readback proves only the sampled bits
   unless the specification defines it as a completion signal.
2. **Preserve write ordering and counter rounding.** Complete every device
   store with a Data Synchronization Barrier (`DSB SY`, defined in
   [a733_mmio.h](../include/a733_mmio.h)) before the next dependent write,
   poll or timestamp. A volatile store or Data Memory Barrier (`DMB`) does not
   wait for architectural write completion. Because `Device-nGnRE` mappings
   permit early write acknowledgment before endpoint arrival, `DSB SY` never
   replaces a device status poll or settle delay. Preserve every vendor
   inter-write hold (such as boot0's 20 µs between staging CPU PLL `N` and
   setting `UPDATE`). Because `platform/a733/counter_clock.c` converts 24 MHz
   ticks by floor division (`ticks / 24`), a minimum hold of `N` µs must start
   after the completed write and require strictly more than `N` reported
   microseconds (an extra unit of rounding margin).
3. **Model delayed completion and stale readback.** In host fixtures, keep old
   register fields visible until explicit virtual time reaches completion using
   [`checks/register_latency.h`](../checks/register_latency.h) (C) or
   [`checks/register_latency.py`](../checks/register_latency.py) (Python).
   Register reads must not advance virtual time. Separate posted CPU-side
   writes from peripheral application and readiness, test both delayed and
   stuck completion, and verify that removing the driver's wait causes a
   negative test to fail.
4. **Exercise full workload transitions.** Drive the real entry points and
   resource owners through raises, lowers, clock parks, restarts and varied
   completion delays. Host models prove software sequencing only. Physical
   timing requires recorded board runs.
5. **Retain the first fault's origin.** Record the failing predicate, register
   or operation, observed and expected values, completion status and deadline
   inputs, and preserve that record across later refusals.
6. **Establish a control first.** Run the same image and input with the new
   subsystem disabled to isolate startup or shared-resource defects before
   debugging inside the driver.
7. **Use only general registers in interrupt code.** In builds configured with
   `SUNSTONE_IRQ_FP_UNSAVED` (`configSS_IRQ_SAVES_FP == 0`), IRQ entry skips
   saving floating-point and SIMD registers. Compile every interrupt handler
   and everything it calls (driver ISRs, `vApplicationIRQHandler`, scheduler
   service and panic paths) with `-mgeneral-regs-only`, avoiding `printf`,
   `memchr`, SIMD assembly and compiler-emitted SIMD copies. Put float work in
   the notified task, where each task owns its own FP context (`add_sunstone_application`
   omits the flag so applications may use NEON). [`checks/irq-general-regs.py`](../checks/irq-general-regs.py)
   walks every `configSS_IRQ_SAVES_FP == 0` image from its EL1 vector table and
   rejects any reachable FP/SIMD instruction outside the guarded context switch
   or any reachable unit compiled without `-mgeneral-regs-only`.

Select checks under [the validation policy](validation.md), submit physical
tests through [the board runner](board-runner.md), use
[the probe contract](board-probe-contract.md) for native diagnostics, and see
[the driver completion audit](driver-completion-audit.md) for per-driver
register inventories.
