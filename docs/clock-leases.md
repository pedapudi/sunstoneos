# Shared clock ownership

The clock registry in [a733_clock_leases.h](../include/a733_clock_leases.h) and
[a733_clock_leases.c](../drivers/clock/a733_clock_leases.c) tracks shared and
exclusive leases over 84 clock and controller scopes so one driver cannot retune
a Phase-Locked Loop (PLL) or bus clock while another depends on it. A lease is
software authority in private platform memory. It grants no hardware clock rate,
pin route, supply voltage, Direct Memory Access (DMA) channel, or power-domain
state.

Host models and compilation checks verify parent conflicts, atomic publication,
indexed token lookup, and freestanding AArch64 builds. Physical clock stability
and multi-device coexistence are qualified per subsystem in `docs/evidence/`.

## Scopes and parent expansion

Each lease uses a 128-bit mask (`a733_clock_mask_t`), with bits 0 through 83
assigned and bits 84 through 127 refused as `A733_CLOCK_INVALID`. Acquiring a
scope expands its parent dependencies into the token's shared mask so an
exclusive child holds its ancestors stable. Local controller scopes are
exclusive-only, and callers lease selectable clock parents explicitly.

| Scope group | Bits | Shared parents expanded on acquire | Notes |
| --- | --- | --- | --- |
| `OSC`, `REF`, `PERI0` | 0–2 | `PERI0` expands `REF`, `OSC` | Base crystal, 24 MHz reference, and peripheral PLL |
| Audio (`AUDIO1`, `AUDIO2`, `AUDIO5`, `I2S0`–`I2S4`, `ASRC`, `OWA_TX`, `DMIC`, `AUDIO0`) | 3–13, 83 | `AUDIO2` and `AUDIO5` expand `AUDIO1`. Audio PLLs expand `REF`, `OSC` | Local audio scopes are exclusive |
| `FABRIC`, `DMA0` | 14–15 | None automatic (lease selected PLLs explicitly) | `FABRIC` covers AHB, NSI, MBUS, and APB1 selectors and global gates |
| `PLL_NPU`, `NPU`, legacy `POWER_DCDC2` | 16–18 | `PLL_NPU` expands `REF`, `OSC` | `POWER_DCDC2` grants no rail authority. Use the [rail ledger](rail-leases.md) |
| Media (`PLL_VIDEO0`, `PLL_DE`, `VI`, `DE_SYS`, `VO0`, `IOMMU_SYS`, `PLL_VE0`, `PLL_VE1`, `VE_DEC`, `DISPLL1`, `VO1`, `VE_ENC`) | 19–28, 63, 71 | Media PLLs expand `REF`, `OSC`. `VO0` expands `DISPLL1`, `OSC` | Exclusive `VO1` owns its CCU `+0x5c0` bit 4 leaf gate while holding `FABRIC` shared |
| Thermal and ADC (`THS`, `GPADC24M`, `GPADC`, `LRADC`, `RTC32K`) | 29–30, 68, 72–73 | `THS` expands `GPADC24M`. `GPADC` expands `GPADC24M`, `FABRIC`. `LRADC` expands `FABRIC`, `RTC32K`. `GPADC24M` expands `REF`, `OSC` | `THS` and `GPADC` share `GPADC24M` once published stable |
| UART, SPI, I²C (`APB_UART`, `APBS1`, `UART0`–`6`, `S_UART0`–`1`, `SPI0`–`4`, `S_SPI`, `S_TWI0`, `TWI11`, `S_TWI1`, `APBS0`, `TWI9`, `TWI0`–`3`, `S_TWI2`) | 31–47, 55, 64–65, 69, 77–82 | Main UARTs expand `APB_UART`. `S_UART` and `S_TWI0`–`2` expand `APBS1`. `TWI0`–`3`, `TWI9`, `TWI11` expand `FABRIC`. `APB_UART`, `APBS0`, `APBS1` expand `REF`, `OSC` | PMIC also leases `APBS0` shared for PL0 and PL1 |
| Security (`CE`, `RC16M`) | 48–49 | None automatic | `RC16M` is an independent internal oscillator |
| USB, storage, PCIe, PWM (`USB01_REF`, `USB0`–`1`, `SDC0`–`3`, `RADIO_MODULE`, `PCIE0`, `SERDES_COMMON`, `COMB1`, `USB_PCIE_DOMAIN`, `USB2`, `PWM0`, `COMB0`) | 50–54, 56–62, 66–67, 70 | `USB0`/`1` expand `USB01_REF`, `REF`, `OSC`. `PWM0` expands `FABRIC`, `REF`, `OSC` | eMMC bindings lease `SDC2` and `SDC3` together. `USB2` and `PCIE0` lease parents and fabric explicitly |
| CPU (`CPU_L`, `CPU_B`, `CPU_DSU`) | 74–76 | Each expands `OSC` | Covers the CPU PLL and cluster mux/divider at `0x08870000` |

Every participating driver also takes the common platform register mutex before
updating shared Clock Control Unit (CCU) words so adjacent fields stay intact.
Normalized 24 MHz reference decoding (`a733_clock_ref24_valid` and
`a733_clock_gpadc24m_valid`) is documented in
[provider-clock-reference.md](provider-clock-reference.md).

## Storage, locking, and token lifecycle

Each image allocates one 64-byte `struct a733_clock_holder` cache line per
simultaneous lease and passes that array to `a733_clock_leases_init` before
concurrency begins. The registry maintains a free list and embeds the holder
slot index in the low bits of `token.id` with a never-reused generation in the
upper bits. Status, release, publication, and retention authenticate that one
slot directly in constant time without scanning the table.

Every registry call runs at Exception Level 1 (EL1) and takes the 32-bit table
lock with local IRQs masked (`DAIF` bit 1) for one short critical section
covering at most one holder scan and one monotonic microsecond `now` callback.
A concurrent core waits for that section to end, so `A733_CLOCK_BUSY` always
means a lease conflict or a full holder table and occurs only on acquisition or
audio reclamation. In `checks/rail-leases-cost.py`, `a733_clock_token_status`
runs in 52 AArch64 instructions (within its 54-instruction budget) regardless of
holder count.

```c
struct a733_clock_token tok;
enum a733_clock_result r = a733_clock_acquire(
    clocks, OWNER_ID, A733_CLOCK_PERI0, A733_CLOCK_I2S0, deadline_us, &tok);
if (r == A733_CLOCK_OK) {
    /* Verify hardware and use I2S0; check status before sensitive writes. */
    (void)a733_clock_token_status(clocks, &tok);
    /* Release only after hardware quiescence is verified. */
    (void)a733_clock_release(clocks, &tok, release_deadline_us);
}
```

## Atomic publication without a release window

Two transitions downgrade an exclusive reservation to shared ownership in one
atomic generation bump so no competing caller can claim the parent in between.

- **Audio PLLs.** `a733_clock_publish_audio` converts an exclusive
  `A733_CLOCK_AUDIO_CHANGE` lease into shared `A733_CLOCK_AUDIO0` or
  `A733_CLOCK_AUDIO5` ownership after the [I2S0 owner](../apps/os/audio.c)
  verifies PLL lock and gates. `a733_clock_reclaim_audio` reclaims
  `A733_CLOCK_AUDIO_CHANGE` once all other audio consumers have released.
- **Stable shared parents.** `a733_clock_publish_stable` converts exclusive
  `A733_CLOCK_PLL_NPU`, `A733_CLOCK_DISPLL1`, `A733_CLOCK_USB01_REF`, or
  `A733_CLOCK_GPADC24M` bits to shared ownership while preserving every other
  scope in the token. For example, the [thermal service](../apps/os/thermal.c)
  configures a cold `GPADC0_24M` clock exclusively and publishes it shared so
  `GPADC` can open concurrently.

Publication changes only software metadata. The caller proves the physical
profile before publishing and replaces borrowed token copies immediately.

## Fault isolation and the thermal clock-rise rule

An expired `a733_clock_release` keeps the reservation in place. When a device
owner encounters an uncertain hardware fault, it calls `a733_clock_retain` (or
its alias `a733_clock_retain_token`). That call frees only that token's slot
with no deadline and leaves the registry and every other device working. The
faulted owner must reset its own hardware block before acquiring a fresh token.

One device fault has a registry-wide effect. When a retained token holds
`A733_CLOCK_THS`, the registry sets `no_temperature`. Every clock-rise path
queries `a733_clock_rise()`, which then returns
`A733_CLOCK_REFUSE_NO_TEMPERATURE` for the rest of the boot because higher
clocks increase heat without temperature supervision. Clock lowerings remain
allowed, and [apps/os/cpu.c](../apps/os/cpu.c) returns raised CPU domains to
boot rates.

A failed or backward `now` callback is a global registry fault. It sets
`failed` atomically and sets `A733_POWER_CLOCK_FAULT` in the bound
[power-authority state word](power.md#one-state-word-carries-power-readiness-and-revocation).
Every later registry call then returns `A733_CLOCK_FAULT`.

## Evidence

Historical sanitizer and composition records live in
[docs/evidence/clock-leases.jsonl](evidence/clock-leases.jsonl). Inspect them
with `tools/evidence.py table clock-leases`. Current instruction and cache-line
budgets are enforced by `checks/rail-leases-cost.py --limits`.
