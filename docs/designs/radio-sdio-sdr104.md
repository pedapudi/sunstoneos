# Radio SDIO at SDR104: design for approval

**Status.** Approved and implemented as one decision the platform makes on the
board ([radio-platform.md](../radio-platform.md)): the observation, SDR104 at
200 MHz with tuning and the bus check, and the fallback to 150 MHz, high speed
and 25 MHz. Not yet qualified on a board. Two details differ from the steps
below: the 200 MHz point takes the PERI0 400 MHz branch the radio already
leases, which gives the same rate as PERI1 400 MHz, and the bus check reads
and writes the card's common registers, because no firmware is loaded when the
platform runs. This document records the steps to SDR104, the vendor's
operating point for the AIC8800D80 module.

At 25 MHz the bus carries at most 100 Mbit/s before command overhead, and the
uploads measured on the board reach about 74 Mbit/s
([radio-service-stages.md](radio-service-stages.md)). SDR104 at 200 MHz carries
800 Mbit/s, eight times as much.

## No rail or I/O voltage changes

The module's SDIO lines already run at 1.8 V, and SDR104 needs no regulator
write or pad-voltage change.

- **Supply.** Schematic V1.2 sheet 14 feeds the module's VDDIO pin and the
  pull-ups of the six SDIO lines from the net `VCCIO_1V8_WIFI`
  ([radio-vendor-power-sequence.md](radio-vendor-power-sequence.md)). The board
  device tree powers the radio from BLDO5 (`VCC-PG`, the bank that carries the
  SDC1 pins) and CLDO1 (`VCC-PM`), both at 1.8 V (`wlan_power`,
  `wlan_power_vol`). The schematic does not draw the source of
  `VCCIO_1V8_WIFI`; the device tree names only those two supplies.
- **Vendor switch.** The SDC1 node sets `sunxi-dis-signal-vol-sw`. With it,
  `sunxi_mmc_signal_voltage_switch` (`sunxi-mmc.c`) returns before it touches
  the `vqmmc` regulator or the pin bias, at 3.3 V and at 1.8 V alike. The node
  names no `vqmmc-supply`.
- **Sharing.** CLDO1 also supplies the LPDDR 1.8 V rail, and BLDO5 supplies the
  rest of the PG bank. The platform never writes CLDO1; it only switches BLDO5
  on at 1.8 V when it finds it off ([radio-platform.md](../radio-platform.md)).
  Nothing in this design writes either.
- **Module ratings.** We hold no AIC8800D80 module datasheet, so its VDDIO range
  is unconfirmed. The net name and both vendor supplies give 1.8 V, and the
  module enumerates and runs at 25 MHz on it now.

## The vendor's sequence, and the step a fixed 1.8 V bus skips

The vendor's SDIO core (`drivers/mmc/core/sdio.c`, `mmc_sdio_init_card`) runs
these steps for a host with UHS modes, which the SDC1 node declares
(`sd-uhs-sdr25`, `sd-uhs-sdr50`, `sd-uhs-ddr50`, `sd-uhs-sdr104`):

1. **CMD5 with S18R.** The host sets bit 24 of the operating-condition argument
   to request 1.8 V signalling. A card that is signalling at 3.3 V and can
   switch answers with S18A, bit 24 of its R4 response.
2. **CMD11, only when S18A is set** (`mmc_set_uhs_voltage`, `core.c`). The card
   answers, then drives CMD and DAT[3:0] low. The host waits 1 ms and requires
   DAT0 low (`card_busy`). It switches its own signalling, which this board's
   node makes a no-op, and stops the card clock. After at least 1 ms more it
   restarts the clock and requires DAT[3:0] high. A failure at any point power
   cycles the card and repeats initialisation without S18R.
3. **Four-bit width, then the UHS capabilities.** The core reads CCCR 0x14
   (support for SDR50, SDR104 and DDR50) and CCCR 0x15 (driver strengths), and
   selects a driver type.
4. **Bus speed.** It writes the bus-speed select field of CCCR 0x13 (bits 3:1,
   value 3 for SDR104) and sets the host timing to SDR104.
5. **Clock.** The v5p3x host requests twice the card clock, 416 MHz, from the
   PERI1 400 MHz and 300 MHz parents. 400 MHz is the nearer, so the card clock
   is 200 MHz. The `sunxi-dly-208M` row on this board is all zeros: command and
   data output at 90 degrees, sample phases 0.
6. **Tuning, CMD19.** The host sweeps the sample delay and keeps the middle of
   the widest window in which the card's tuning block reads back correctly
   (`execute_tuning_in_kernel`).

Per SDIO 3.0 section 3.1.2, a card whose I/O already runs at 1.8 V answers
S18A clear, and the core skips step 2 but still runs steps 3 to 6. The vendor's
comment at that check says the same. On this board, with `VCCIO_1V8_WIFI` at
1.8 V from power-up, the module is expected to answer S18A clear, so no CMD11
would be sent. The first board step below confirms this before any mode change.

## Native steps

1. **Read-only observation.** Send CMD5 with S18R and record S18A. Read and
   record CCCR 0x14 and 0x15. Change nothing else; the platform still selects
   high speed at 50 MHz. One board run.
2. **CMD11, only if S18A was set.** Implement step 2 above with the recovery in
   the last section. If S18A was clear, this step is dropped.
3. **SDR104 at 200 MHz.** Write CCCR 0x13 bus-speed select 3 with
   read-after-write, then take a shared lease on the PERI1 400 MHz parent and
   set SMHC1 to that parent divided by one, a 200 MHz card clock (module
   400 MHz, CLKCR divider 0). The lease mechanism is the one the microSD path
   uses; this is a new clock point and needs approval before its run.
4. **Tuning.** Reuse the microSD core's CMD19 sweep (`sunxi_mmc.c`,
   [sd-card.md](../sd-card.md) section 4): 64 sample delays, keep the middle of
   the widest passing window, the old timing mode with the tuned delay for
   reads. The microSD card on port 3-3 is qualified with it at 150 MHz. The
   radio controller is the same v5p3x block; the tuning block comparison is
   the 64-byte four-bit pattern of the SD specification.
5. **Data check.** Before normal traffic, read one CMD53 block from a known
   firmware location at 200 MHz and compare it with the same read at 25 MHz.

If step 4 finds no passing window at 200 MHz, the platform tries SDR50 at
100 MHz, then stays at high speed, as the vendor falls back to 50 MHz after its
retries (`sunxi-mmc-v5p3x.c`, retry give-up).

## Recovery from a failed switch

- **Before CMD11 or with S18A clear.** A failed bus-speed write, tuning or data
  check leaves the card at its previous timing. The platform restores the
  previous clock and CCCR 0x13 value, rereads CCCR at that clock and continues
  at high speed. No power cycle is needed.
- **After CMD11.** The card has committed to 1.8 V signalling and only a power
  cycle returns it to the start. The platform drives PM1 (`WL_REG_ON`) low for
  at least the 10 ms its startup holds it low, raises PM1, waits the startup's
  settling interval, and enumerates again without S18R. BLDO5 and CLDO1 stay on, so
  the recovery writes no rail. A second failure retains the platform with its
  record, as any startup failure does.
- **Board runs.** Every step runs in the returning lifetime with its usual
  watchdog return; a card left in a bad state is reset by the next run's
  power-up, which drives PM1 low first.

## Decisions for the coordinator

- Approve the read-only observation run (step 1).
- Approve the PERI1 400 MHz lease and the 200 MHz card clock (step 3) once
  step 1 shows S18A and CCCR 0x14.
