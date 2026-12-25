# Design — memory-bus priority barriers, failure classes and decode check

**Status** — Implemented and host-tested in `drivers/dram/` ([dram-bus-priority.jsonl](../evidence/dram-bus-priority.jsonl)). Non-secure Exception Level 1 (EL1) reads of Network System Interconnect (NSI) registers are board-qualified ([DRAM bandwidth](dram-bandwidth.md)). Only `apps/board-bundles-dram` links the priority hook, and no image links the latency window or copy pass.

[docs/dram.md](../dram.md) describes the `drivers/dram/` implementation and host checks, and [dram-controller.md](dram-controller.md) specifies the port derivation, evidence block and board measurement plan. This design records the concurrency, barrier and failure-class rationale under [performance architecture](../performance-architecture.md) and documents the register gap blocking a register-only DRAM decode check.

## Board observations and remaining NSI unknowns

Non-secure EL1 reads the nine `boot0` NSI target-agent words, all 21 initiator ports' mode/priority/select/limit words, `NSI_CLK_REG` (`0xc3000000`), `NSI_BGR_REG` (`0x10001`) and `MBUS_CLK_REG` without aborting, and the nine target-agent words accept writes that read back. All initiator ports read priority 0 in the boot path, differing from the vendor table.

Board tests still need to confirm writes to ports 2, 14 and 15, whether `MBUS_DFS_EN` (bit 28 of `+0x588`) is clear, whether the counter clear bit self-clears and whether counters stop at period end (handled by the free-running fallback). Because the comparison takes the ratio of latency sum to read requests at the same memory-bus (MBUS) rate across both load images, the latency unit cancels.

## Concurrency, duty cycle and barriers

- **Single writers and cross-core ordering.** The `gpu-display` output task is the sole writer of ports 2, 14 and 15, window state and the atomic phase word (stored with release semantics). Each of the eight copy tasks loads the phase word and application state with acquire semantics once per 2 MiB pass, updates its own 64-byte-aligned pass counter and suspends when the phase ends. No lock is added beyond the framebuffer's register lock.
- **Polling and duty cycle.** NSI interrupt SPI 43 has no qualified delivery, so the window steps inside the existing 1 ms loop (permitted by performance architecture section 1.3). Separating collect and the next start into consecutive 1 ms steps leaves about 2% of each phase uncounted, keeping collect within its 300-instruction budget (combining them would run ~306 instructions) without biasing the per-request mean.
- **Barriers today.** `drivers/dram/` emits zero `DSB` or `DMB` instructions. The framebuffer's raw register path wraps each access in a `DSB SY` pair (up to 58 for the hook's 29 accesses, 12–14 per start or collect), ordering the final NSI access before the closing `ISB` and `MRS CNTPCT_EL0` counter read.
- **Barriers after moving to plain accessors.** Once the framebuffer drops its per-access `AT` translation and `DSB SY` pairs (after barrier qualification in `docs/shared-helpers.md`), Device-nGnRnE ordering alone suffices for the hook (which runs before masters start and reads back every write). Start and collect will each add one `a733_mmio_dsb_sy()` before their closing `ISB` and counter read.

## Failure classes

After any failed access, device state is unknown and the component issues zero further accesses.

| Failure | Class (section 1.8) | Retained | Later accesses |
| --- | --- | --- | --- |
| NSI reset asserted or gate closed | Refused before NSI access (framebuffer stage 4 still retains resources) | Framebuffer lease and clock tokens | 0 |
| Failed hook access (CCU read sets stopping field 10) or readback mismatch | Unknown | Register lock (if held), clock tokens, framebuffer lease | 0 |
| Failed window access or `enter` failure | Unknown | Same through load accessor | 0 (failure latch) |
| `MBUS_DFS_EN` set on first start | Refused after one CCU read | None | 0 (phases end early) |
| Synchronous external abort or SError | Unknown (exception capture ends image) | All | 0 |
| Window refused or abandoned | Refused | None | 0 on abandon |
| Decode check refusal | Refused before any access | None | None |

## Register gap in the DRAM decode check

`drivers/dram/a733_dram_decode.c` defines `int a733_dram_decode_check(const struct a733_dram_range *ranges, unsigned count, uint64_t *scratch, unsigned scratch_words)` ([include/a733_dram.h](../../include/a733_dram.h)) with a budget of at most 64 controller and firewall register reads, 2,000 instructions and zero DRAM accesses. A733 User Manual V1.00 names the DRAM controller (`DRAMC`) and `SMC0`/`SMC1` firewall bases (`0x0A000000`, `0x0A010000`) without documenting their registers, and appendix A of [memory-qualification.md](memory-qualification.md) finds no `SMC` setup call in `boot0`. `a733_dram_decode.c` therefore returns `0` until a host trace of `boot0` (`0x48fad`, `0x49bdd`) identifies those registers and EL3 board reads on both boards match the trace. Meanwhile, the OS image links the two-word address probe in `drivers/dram/a733_dram_decode_probe.c` ([12 GiB EL1 map](memory-map-12g.md)).

## Open work

1. Run the no-table (`SUNSTONE_DRAM_PRIORITY=1`) and table (`SUNSTONE_DRAM_PRIORITY=2`) load images in order on hardware to obtain the scan-out latency comparison and `phase_ticks_max` ([dram-controller.md](dram-controller.md)).
2. Trace `boot0`'s DRAM controller and firewall writes and verify EL3 reads on both boards so `drivers/dram/a733_dram_decode.c` can replace the address probe.
