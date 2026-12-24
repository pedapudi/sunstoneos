# TYPEC24 host power and DisplayPort negotiation

The FUSB302 and SY6280 on the Orange Pi Zero 3W control attachment and VBUS
for the exposed TYPEC24 connector. The OS is a USB2 data host and supplies
default USB power (500 mA). It can offer 5 V at up to 1.2 A to a USB Power
Delivery (PD) sink on a qualified supply. DisplayPort uses a separate profile.
The physical USB runs used default power. Both PD profiles need hardware tests.
See [USB evidence](status/usb.md#evidence).

The implementation uses the shared byte I2C engine on S_TWI1, the native pin
manager, common clock and rail leases, and read-only PMIC snapshots. It performs
actual controller and GPIO operations. It does not supply successful electrical
observations through application callbacks.

## Board and source constraints

The board schematic revision 1.2, sheet 11, connects FUSB302MPX at seven-bit
address `0x22` to S_TWI1 on PL12/PL13, function 3. PL9 observes its active-low,
open-drain interrupt. PL8 enables the SY6280 switch with a high output. The
switch connects VCC5V to VBUS_TYPEC; its enable has a 100 kΩ pulldown.
TYPEC16 is a separate power-input/USB0 connector.

The [SY6280 data sheet](https://www.silergy.com/zh/download/downloadFile?ftype=note&id=4369&type=product#page=7) revision 1.0E distinguishes two parts. SY6280 discharges
its output when disabled; SY6280A does not. Both block reverse current while
disabled. The 4.7 kΩ current-setting resistor gives a nominal limit near 1.45 A,
which does not establish the board's available power budget. The admitted image
must identify the populated part, qualify discharge and reverse blocking, and
establish a 4.75–5.50 V source capable of at least 500 mA.

The [FUSB302 data sheet](https://www.onsemi.com/download/data-sheet/pdf/fusb302-d.pdf),
revision 2, defines MEASURE register `0x04` with VBUS selection in bit 6 and the
six-bit threshold code in bits 5:0. The pinned Linux header shifts those fields
incorrectly. This implementation follows the primary data sheet. Its code-zero
VBUS threshold is nominally 420 mV; the electrical table gives no minimum or
maximum accuracy. Admission therefore requires a qualified upper threshold no
greater than the USB Type-C vSafe0V limit of 800 mV. VBUSOK alone cannot establish
that limit or an accurately regulated 5 V output.

The same data sheet defines source polling, CC pull-ups, comparator selection,
latched comparator-change status, VBUS status, and interrupt masks. The code uses
the published Linux driver's default-current CC thresholds: code 4 for Ra and
code 38 for the Rd/open boundary, with a 100 µs settling interval after a
measurement change. CC means configuration channel; Rd identifies a sink
termination, and Ra identifies a cable termination. The provider accepts one Rd with the other pin open, or Rd on
both pins for a USB 2.0 debug accessory. The OS also accepts Rd with Ra on
the other pin in either orientation with either USB2 power setting.
The D+/D− path leaves VCONN off (USB Type-C 2.0 tables 4-4 and 4-10).
The Rd/Rd accessory has no unique PD wire and stays at default power.
A device that needs VCONN cannot rely
on this path. Ra on both pins never authorizes VBUS.

The A733 manual section 18.11.7 gives S_TWI1 the TWI0 register map at
`0x07084000`. Its R_CCU word `0x0701019c` uses gate bit 1 and reset bit 17.
S_TWI0's additional PMU registers are absent from the S_TWI1 map and are never
probed. The native adapter accepts APBS1 with divider 1 and either source 0
or source 4. Manual section 4.2.5.3 and the pinned CCU driver identify source 0
as raw DCXO and source 4 as the normalized 24 MHz reference. Under its
OSC/APBS1/REF leases, the provider verifies the selected reference against the
oscillator and clock registers and derives the I2C divider from that rate. It observes both local gate/reset bits clear, releases reset, enables the gate, and programs a source-derived divider
at or below 100 kHz. Legacy, autonomous driver, DMA, FIFO and IRQ conditions
must be inactive before transactions begin.

## Admission and ownership

Construct one `a733_typec_native` before scheduling. Its address, configuration,
provider tasks and shared managers remain private and immutable. The two tasks
must be distinct: one runs `a733_typec_poll`, and the other runs
`a733_typec_native_power_poll`. The PMIC provider uses its own existing task.
All three use the same monotonic counter and shared lock services.

The native path acquires exclusive S_TWI1 ownership and its dedicated controller
mutex, separately from the PMIC's S_TWI0 mutex. Both controllers use the common
register mutex for shared clock/reset words. It holds stable APBS1/REF/OSC,
DCDC1/DC1SW2 rail leases, and PL8/9/12/13 pin leases. The rail ledger also reserves
the aliases of DCDC1's voltage word. Actual PMIC reads must report both supplies
enabled at 3.3 V. Their requests and rail borrows stay held. Pin acquisition
requires an authenticated bank-L output-latch handoff and initially input or
disabled functions. Mapping checks precede native S_TWI1 access.

The privileged image must establish electrical qualification, Device mappings,
EL1 security access, stable pin-bank power, remote-controller exclusion and
independent recovery from a stalled interconnect.

## Attachment and independent shutdown

The provider first confirms the GPIO disable output, verifies the qualified FUSB302 device
identity and initializes source-only toggling with VCONN and PD transmission off.
Every interrupt source stays masked except I_TOGDONE, as in the Linux driver's
`fusb302_init_interrupt()` and `fusb302_set_toggling()`. The provider sleeps
until toggling stops on a result and INT_N falls. It then reads INTERRUPTA,
which clears the interrupt, and the result in STATUS1A. After toggling stops it
reads INTERRUPTA once more, so INT_N is high before VBUS can rise.
For USB2 the provider selects one pull-up at a time while measuring each
pin, as in Linux `fusb302_get_src_cc_status`. Both pull-ups stay on for the
120 ms debounce interval. The active comparator detects an open contact
during that interval. It cannot continuously distinguish Rd from Ra.
A contact that opens before the debounce starts returns the provider to
source toggling. The comparator-change interrupt latches while masked, so one read at the end of
the 120 ms finds a change at any time in the window and restarts attachment.
After debounce the provider confirms the original pair, reading the inactive
pin first. It verifies low VBUS and checks both thresholds on the active pin
before asking the GPIO owner to enable the switch.

VBUS must rise within 275 ms. The provider reads STATUS0 every 5 ms until VBUSOK
rises; each read renews the progress lease. If VBUS does not rise in that time, or the
sink leaves before it does, the provider turns the switch off, waits up to 650 ms
for VBUS to fall, resets the FUSB302 and looks for a sink again. No token names the
attachment before VBUS is up, so the USB host does not see the failed attempt. The
OS logs the first one. The GPIO task's own limit is 10 ms later, and ends the
port for good if the provider has not acted. After VBUSOK the provider clears the interrupt registers
and unmasks only the VBUSOK, comparator-change and overcurrent/temperature
interrupts. Status reads do not clear them, so INT_N on PL9 stays low after any
such change, and a low INT_N ends the attachment: the port turns off and starts again. Each attached poll samples
INT_N. While it stays high, the provider refreshes the attachment every
5 ms and reads STATUS0 and STATUS1 together every 50 ms. The token carries
the provider, owner, generation, polarity, observation time and negotiated
operating current. It expires after 10 ms. A short
atomic publication lock and permanent revocation flag protect concurrent host
snapshot/validation calls; the host never reads mutable service fields.

Each provider poll records when it next needs one (`wait_until`) and whether
INT_N carries the event it waits for (`wait_irq`). Holds that are minimums
(comparator settle, debounce) end at their deadline. Waits on the GPIO task end
on its notification. An I2C transfer in flight is polled again at once, with a
task yield. A late poll does no harm, so the provider has no service-gap limit.
While VBUS is on, the GPIO task drops it when the progress or attachment lease
lapses, whatever the provider does. PL9 is an EINT at level low, on GPIOL's
interrupt (INTID 230). In the OS image both tasks sleep on precise deadlines
and that interrupt ([`typec-wait.h`](../apps/os/typec-wait.h)). In a modeled
100 ms of attached monitoring, each task wakes 20 times, with 20 attachment
refreshes. With an empty port neither task wakes. A restored one-tick loop
wakes the GPIO task 99 times in either case. Physical scheduler latency remains
unqualified.

The GPIO task checks deadlines renewed only by real provider
progress and attachment observations. Host activity never extends them. While
VBUS is on or commanded, it sleeps until the earlier of the two leases expires;
otherwise it waits for a command, GPIO readiness or a stop
request. A revocation while VBUS is on therefore takes effect within one lease,
at most 10 ms, or at the provider's next refresh, at most 5 ms. Expiry or
failure closes host admission permanently. The GPIO task lowers PL8
independently of the I2C task and continues even when that task retains the
S_TWI1 mutex.

Ordinary metadata or pin-lock contention before effects leaves shutdown pending
for at most 5 ms. A return of `-1` revokes host admission but does not terminate
that pending power task. Actual authority loss, uncertain pin writes, clock
failure or an exhausted shutdown deadline requires independent system recovery;
software then cannot claim that VBUS is off. An already-observed low GPIO output
can acknowledge another shutdown request without another hardware write.

After successful GPIO shutdown, the I2C task attempts a bounded low-VBUS
observation if its bus remains usable. A retained bus prevents that observation,
so discharge remains uncertain even if the GPIO task confirmed PL8 low. Every
clock, rail, pin, PMIC request and bus reservation remains held. There is no
resource release after a failure or the stop.

## A sink that leaves frees the port for the next

When the sink leaves, its CC line opens and INT_N falls. The provider reads the
status registers, withdraws its token, has the GPIO task turn VBUS off, waits up
to 650 ms for VBUS to fall, resets the FUSB302 and looks for a sink again. The
same happens when VBUS falls under load. The next attachment starts from the
beginning: its own classification, debounce, orientation and low-VBUS check.
VBUS that stays high with the switch off is driven by something else, and ends
the port for good. An overtemperature or overcurrent report from the FUSB302
does too.

The USB host does not end with the attachment. Its controller needs the first
attachment to start and runs from then on, so a device that leaves is a
disconnect on the root port.

## Bounded PD and DisplayPort profile

The [board device tree](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60i-a733-orangepi-zero3w.dts#L2612-L2623)
lists 500 mA and 1.2 A at 5 V. For the 6 W profile configure
`-DSUNSTONE_USB_PD_6W_QUALIFIED=ON` only on a system where measured VBUS
settles to 4.75–5.25 V within 100 ms of VBUSOK and stays in range at 1.2 A
under simultaneous board load. Include the input supply and cables in that
check. This option asserts those conditions. The FUSB302 cannot measure them.

USB2 offers one fixed 5 V, 1.2 A object. The sink must explicitly request
power. Default Rp stays in effect until the sink acknowledges PS_RDY.
The source then selects the Type-C 1.5 A signal as required during the
contract. The sink is still bound by the contract. The CC token's `pd_ma`
reports the agreed operating current in mA, or zero without a contract.
It cannot measure draw. A change in the agreement wakes the USB2 host
to recheck the [direct hub's total budget](usb2-host.md#bus-powered-hubs-stay-within-the-upstream-current-budget).
USB2 descriptor and downstream socket limits still apply.

The independent DisplayPort profile uses `electrical.displayport=1` with
USB2-only mode off, a fixed 5 V, 500 mA offer and the same 4.75–5.25 V
range. The image must exclude USB3 and hold COMB0 before configuring DP.

The existing Type-C task services the real FUSB302 through the already-owned
S_TWI1 engine. Each FIFO transfer is one bounded I2C transaction, with a
repeated START for reads, ACK for intermediate bytes, a final NACK, and completed
STOP before publication. The maximum copied transfer is 40 bytes. The original
single-byte API remains available. FUSB302 hardware sends GoodCRC acknowledgments;
software verifies received CRC32, SOP framing, message identifiers, roles and
protocol fields before advancing negotiation.

Only the DisplayPort profile proceeds to Discover Identity,
Discover SVIDs, Discover Modes, Enter Mode, DP Status and DP Configure. SVID is
the protocol's alternate-mode identifier; the DP value is `0xff01`. The provider
selects a supported four-lane pin assignment C or E, accounts for partner plug
versus receptacle capability fields, and requires the Configure acknowledgment.
Both CC orientations select their corresponding FUSB302 transmit pin.

Discovery starts after 120 ms. With no acknowledgment, the source waits
120 ms after each hardware retry failure and stops after 50 offers. A
non-PD device keeps default power. After acknowledgment, the exchange has
a one-second deadline and individual response waits have 30 ms limits.
In USB2 mode a sink can request the offer again. A refused increase leaves
a valid contract in force. An initial over-budget request leaves default
power until detach. Protocol faults and timeouts revoke admission and
trigger shutdown. The separate GPIO task still supervises VBUS.

The DisplayPort token binds the permanent provider, owner, attachment generation, CC polarity,
pin assignment, HPD level and HPD event sequence. HPD means Hot Plug Detect;
its state comes from DP Status and Attention messages because the A733 HPD pad
is unconnected. The attachment generation stays fixed. The event sequence increases on a published-mode HPD level change or an HPD
interrupt, including level changes without an interrupt. This detects a low/high
cycle between consumer validations.

Validation requires a current CC/VBUS observation younger than 10 ms. A token's
immutable acquisition timestamp may be older while the provider keeps publishing
fresh observations of the same mode. The timestamp does not represent another
HPD transition.
Consumers validate before AUX, training, enable and continued display progress.
A concurrent HPD change invalidates the old DP token without revoking CC power.
Identity, freshness or underlying provider loss closes admission permanently.
The DP consumer owns the separate exclusive COMB0 lease and retains display
resources when its token becomes invalid.

Neither profile implements role swaps, VCONN sourcing, cable messaging or
PD Hard Reset recovery. A missing DP SVID in
the bounded discovery response is a retained refusal. DP controller/PHY setup,
AUX, link training and visible output belong to the display consumer.

See [USB PD 2.0 v1.3](https://www.hwwiki.net/lib/exe/fetch.php?media=%E6%A0%87%E5%87%86%3Ausb%3Apd%3Ausb_pd_r2_0_v1.3_-_20170112.pdf)
(12 January 2017, §§6.3.4, 6.4.2, 6.5.4, 6.6.4, 6.9.2.1.9, 8.3.3.2 and tables
10-2/3) and [USB Type-C 2.0 §4.6.2.4](https://www.usb.org/sites/default/files/USB%20Type-C%20Spec%20R2.0%20-%20August%202019_0.pdf#page=222).
The PD document is a reference only, SHA-256
`13ec64f288c9fc6607cbb7d8cc02ccc202dceeec475298f5b44de904663745cf`.

The [source manifest](typec-pd-sources.json) pins the board Linux FUSB302, TCPM,
PD definitions and DisplayPort references. The adapted code runs on the native
FreeRTOS CPU; Linux supplies no runtime service. The combined adaptation uses
[GPL version 2](typec-pd-GPL-2.0.txt).

## Evidence and remaining integration

A host composition of the actual native Type-C, TWI, PMIC, pin, rail, clock,
counter, translation and lock implementations completed attachment and detach in
both cable orientations. FreeRTOS task and queue behavior, MMIO responses and
electrical qualification were modeled. Saved checkpoints also covered pre-pin
authority loss, external VBUS refusal, retained I2C failure, stale observation,
invalid tokens and brief registry contention, and the compiled adapter passed
both single-core and SMP configurations. The trace preserved S_TWI0's shared
clock/reset bits, selected 100 kHz I2C, held VCONN off, selected source/data-host
role, and waited more than 120 ms before enabling power. See the
[attachment evidence](evidence/typec.jsonl).

The [native model](../checks/a733-typec-native.py) exercises a 1.2 A contract,
a refused increase after a fresh offer, a 900 mA request after an unanswered
offer, and rejection of a 1.21 A request on initial contact. It models the
FUSB302 and the sink. Physical response timing, load regulation, interoperability
and fault recovery remain open.

The host validates the first attachment before starting its controller. It
retains DMA objects on provider failure. A host fault must leave both Type-C
tasks running.

The PD software evidence is under
`~/.cache/sunstoneos/evidence/typec-pd-20261020/`. The real CC monitor, PD service,
TWI state machine and copied-token APIs execute against modeled hardware.
Both orientations complete a contract and DP configuration, selecting C and E.
Checks cover HPD interrupts, old-token refusal, over-budget requests, negative
VDM responses, CRC corruption, wrong SVIDs, late responses, duplicate traffic
and the original negotiation deadline. Electrical admission and task authority
are modeled; these results do not qualify a cable, power source or display.

The native composition additionally executes the actual pin, PMIC, clock, rail,
TWI and lower MMIO adapter paths. It verifies the byte API and
a three-byte repeated-START read, intermediate ACKs, final NACK and completed
STOP. The affected 26 MHz configuration verifies a source-derived 100 kHz I2C
rate. Frozen inputs, artifacts and checkpoints preserve the exact executable
for each case. The original independent GPIO/I2C-failure evidence remains
applicable to the retained shutdown mechanism; a physical PD fault is untested.

The composed DisplayPort executable also completes one PD-enabled native path
with CC1 selected, pin C configured and HPD high. The actual PMIC, display,
Type-C and power task bodies execute from the admitted constructor checkpoint;
the real token validator accepts the negotiated publication. At the first DP
supply request, the trace records the PMIC holding controller mutex 1 while
Type-C holds controller mutex 2 and advances an S_TWI1 transaction. The DP
controller has not been prepared at this checkpoint. Raw DCXO is 26 MHz and the
native TWI divider is 97, giving 100 kHz.

This composition evidence is frozen under
`~/.cache/sunstoneos/evidence/displayport-native-20261020/typec-negotiated-9164/`.
`negotiated-manifest.json` binds the exact executable, admitted session, runtime
contract, constructor, task contexts, hardware state and check sources. The
selected executable SHA-256 is
`916462470c39d569d6a573cffbf33aa9d1f01117c534877eb46e65333289ddac`.
The affected successor case uses unchanged check sources and preserves the
earlier image's evidence separately. Negotiation and initial token validation
do not establish sustained freshness during later consumer execution.
The scheduler model preserves task priorities and the actual delay and SVC 105
yield boundaries. It is serialized and cooperative; it does not qualify SMP
execution, tick preemption, priority inheritance or physical scheduling latency.
The 200 MHz DP APB value is a qualified model input, not a measurement. Earlier
stopped fixtures remain separate: they do not count as native driver failures
or as completed negotiation. The later DisplayPort consumer continues from this
checkpoint rather than fabricating a token or substituting a validator.

Full hardware support still requires dual-role/device operation, role swaps,
VCONN and applicable cable/accessory support, further PD profiles, and physical
SuperSpeed and DisplayPort qualification.
