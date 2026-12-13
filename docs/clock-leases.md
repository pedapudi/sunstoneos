# Shared clock and power ownership

The common clock registry prevents participating drivers from changing clocks
that another driver holds stable. It records shared and exclusive leases in
private platform storage. A lease authorizes its owner to use or change a
resource; it does not establish the hardware's clock rate or power state.

Focused host checks pass dependency conflicts, concurrent acquisition, atomic
audio-profile publication, and composition with the actual I2S and GPU resource
managers. The registry and both bindings compile for freestanding AArch64.
Production startup wiring and physical coexistence remain unqualified.

## One registry protects shared parents

Initialize one zeroed registry before concurrent use. Each caller supplies a
trusted owner identity and receives a token containing its identity and scopes.
Token identities never repeat; exhaustion refuses further acquisition.
Release requires the complete current token and verified hardware quiescence.

The registry covers the oscillator, reference clock, peripheral PLL0, audio
PLL1, its DIV2 and DIV5 outputs, local audio controllers, DMA0, PLL_NPU, the
NPU controller and interconnect configuration. Local audio scopes cover I2S0 through I2S4, ASRC, OWA transmit
and DMIC. Media scopes cover video PLLs, CSI/ISP, display engines, display
outputs, both system IOMMUs and separate video decoder and encoder scopes. Thermal scopes cover its
controller and the shared GPADC24M source word. DCDC2 has separate rail
ownership without clock ancestry. Other hardware needs additional scopes
before it can share this authority. UART0–6 and both always-on UARTs have
independent local scopes, with shared APB_UART or APBS1 parent ownership. Each
SPI controller also has its own local scope. The security engine reserves its
complete shared queues and control words; its RC16M source has independent
ownership without reference-clock ancestry. USB0 and USB1 have independent
exclusive controller/PHY scopes. Both reserve the shared USB01 reference and
its reference-clock/oscillator ancestry. Upstream MSI-LITE2 and USB_SYS gates
remain under FABRIC ownership; local port tokens do not authorize their changes.
SDC0–3, the radio module and S_TWI0 also have independent exclusive scopes.
Either eMMC route reserves SDC2 and SDC3 together before hardware access because
both controllers connect to the same card. The token grants no access to the
unselected controller. Storage-controller tokens do not select their module
clock parents; platform admission reserves and verifies those parents separately.
SDC3 uses bit 58. Its focused storage check covers both corrected routes and
ownership conflicts in the recorded build.
S_TWI0 includes its autonomous engines and reserves shared APBS1 ancestry.
PCIe controller and COMB1 PHY scopes are exclusive. Global SERDES configuration
and the shared USB/PCIe power domain allow stable shared ownership and require
exclusive ownership for transitions. Selected clock parents, physical power
and other consumers remain separate prerequisites. These additions allocate
bits 59–62. VO1 uses bit 63 for both TV paths, HDMI/eDP and their shared
TOP, PLL, clock, reset and power-domain controls. TWI11 uses bit 64 for its
controller and CCU+0xeac gate0/reset16. Its exclusive token holds FABRIC shared
to prevent APB1 retuning. Native admission must separately establish the selected
APB1 source and rate, pin ownership and exclusion of remote writers.
S_TWI1 uses bit 65 for the Type-C controller bus and reserves the same APBS1
ancestry as S_TWI0. USB2 uses bit 66 for its independent DWC3/xHCI port,
USB2 PHY, PCK8 and local clock/reset fields. The native provider must separately
reserve its selected parents and shared FABRIC, SERDES and USB/PCIe domain.
The initial high-speed path adopts existing stable power domains; its token
does not authorize COMB0/COMB1 analog or common-reset changes. Source power,
pins and current Type-C attachment remain separate authority.
PWM0 uses bit 67 for its complete controller, including shared channel-pair
controls, gate, reset and interrupt. Its exclusive lease holds FABRIC, REF and
OSC stable. GPADC uses bit 68 for its controller, gate, reset and interrupt 70.
Its exclusive lease holds FABRIC and GPADC24M stable, including the latter's
REF and OSC ancestors. GPADC and the thermal sensor may share that stable
source; either consumer prevents another owner from retuning it.
APBS0 uses bit 69 for the always-on GPIO bus source/divider at R_CCU offset
0x0c. Shared users prevent retuning; an exclusive reservation permits an admitted
change. Its supported source0/source4 profiles retain REF and OSC conservatively.
The PMIC reserves APBS0 alongside APBS1 because its PL0/PL1 pins use that bus.
COMB0 uses bit 70 for its analog, lane, orientation and PIPE routing controls.
VE_ENC uses bit 71 for the encoder clock, reset, routes and power domain 3.
The encoder owns this scope exclusively and separately reserves its selected
parent, fabric and rail. IOMMU preparation excludes encoder ownership before
register access, including the private JPEG, H.264 and HDMI preparation paths.
A scope reservation does not establish encoder initialization
or completed DMA. LRADC uses bit 72 for the complete LRADC0 controller, its CCU
gate and reset, and interrupt 69. Its exclusive lease also holds FABRIC and
RTC32K stable as shared parents. RTC32K uses bit 73 for the RTC 32 kHz source,
mux, divider and gates. Legacy RTC writers also require explicit exclusion,
because they do not use this registry. CPU_L, CPU_B and CPU_DSU use bits
74–76. Each covers one CPU PLL with its update and lock fields, and the
matching cluster mux and P divider in the CPU PLL block at `0x08870000`. Each
reserves OSC, because the PLL runs from the DCXO and a rate change parks the
mux on it. A shared lease holds the rate stable; an exclusive lease admits a
change. The [CPU clock driver](cpu-clock.md) holds its cluster exclusively and,
for CPU-L, the DSU shared. Rail voltage remains a separate ledger lease.
TWI9 uses bit 77 for the CAM2 sensor bus controller at `0x02519000` and its
CCU+0xea4 gate0/reset16. Like TWI11, it is exclusive-only and holds FABRIC
shared to prevent APB1 retuning. Bits 78 to 82 are TWI0 to TWI3 and S_TWI2, each a controller scope with its gate and reset word (exclusive only, under FABRIC for the main controllers and APBS1 for S_TWI2). Bits 83–127 remain invalid.
Encoder/decoder coexistence, parent conflicts and IOMMU exclusion in both
directions are refused before register access; no host check covers this. The
two affected clock units compile for freestanding AArch64 with their existing
ABI assertions (evidence: `encoder-clock-scope-20261020/` in the local evidence
cache). No encoder operation or physical behavior is qualified.
The three affected application units also compile with their existing feature
configurations. Earlier frozen images retain their recorded scope policy; they
do not establish coexistence with the new encoder.
The registry fault indicator uses a lock-free 32-bit atomic.
Permanent-token owners can observe failure without reentering the registry lock.
The native DMA composition covers late fault observation; PCIe controller
validation and integration remain separate.
The [rail ledger](rail-leases.md) is the only rail authority; clock ownership,
including the legacy `A733_POWER_DCDC2` scope, grants none. The ledger binds
the registry to its power-authority state word at initialization, and a
registry fault then also sets `A733_POWER_CLOCK_FAULT` there.

Shared dependencies expand from either audio output to audio PLL1, then to
the reference clock and oscillator. Peripheral PLL0 and PLL_NPU also depend on the
reference clock and oscillator. Exclusive child ownership keeps its ancestors
shared and stable. Local controller scopes are exclusive; the caller separately
leases the selected parent.

All clock writers must participate in this registry. A common register mutex
also protects register updates. The registry does not replace pin, regulator,
DMA-channel or memory ownership. Its local audio scopes include module clocks,
bus gates, reset and controller/FIFO routing.

Media-clock and thermal entry callbacks return 1 for acquisition, 0 for busy,
and another value for terminal uncertainty. That uncertainty can occur before
or after acquisition. A retention adapter must establish actual task and mutex
ownership before forwarding retention. It must retain known ownership even
when the health check that admitted the operation has since failed. The camera
adapter uses the shared provider's ownership check; the monitoring adapter
checks its native task binding and register-mutex holder. Both drivers retain
their clock authority and stop healthy register access after either fault.

Each image declares one holder record for every simultaneous reservation it
supports. The registry takes a record from a free list and scans the holder
table for conflicts. The token identifier encodes the record index and a
generation. Status, release and retention compare one record. Publication
keeps the record and issues a new generation in the same operation.

The registry occupies 80 bytes, and each holder occupies one 64-byte cache
line. The registry lock serializes the 128-bit scope comparisons. A call holds
it for one section with the caller's interrupts masked, so the holder is never
preempted and a call on another core waits only for the sections ahead of it.
A section compares one record, or passes once over the records for an
acquisition, and samples the time at most once. The lock is therefore never a
result: `BUSY` means that another holder's lease conflicts or that every record
is in use, and only acquisition and the audio parent's reclaim return it.
Callers run at EL1. Status takes 52 AArch64 instructions with either 42 or 129
active holders in the lease cost model (`checks/rail-leases-cost.py`). Successful metadata changes
require a monotonic clock sample before the caller's deadline. Callbacks must
be bounded and non-reentrant.

Images adopting the 128-bit mask ABI must rebuild their producers and consumers
together because it changes token size, alignment, containing structures and
mask-valued function arguments. Adding PWM0 and GPADC scopes preserves that ABI.
Tokens remain private runtime metadata and have no wire or persistent format.
Historical evidence remains valid for its recorded sources and ABI; it does not
establish execution of a rebuilt image.

No host check covers the wide-mask scopes: independent TWI11, TWI9 and VO1
ownership, FABRIC conflicts, upper-half token authentication, stable
publication, retained faults, refusal of every unassigned high bit, the PWM0 and
GPADC scopes with their parent dependencies and thermal/ADC coexistence. No host check covers the two USB-path scopes with PMIC, camera and USB0 ownership. These assignments
preserve the mask and token layout. The Type-C and USB host providers retain
their own pending integration and physical qualification requirements. Recorded
results are in [clock-leases.jsonl](evidence/clock-leases.jsonl).

An expired release keeps its reservation. Clock failure or regression prevents
further registry mutations and preserves existing tokens. An owner can also
retain its token after an uncertain hardware operation, disabling later
registry mutations. A busy retention call must be retried before the owner
relinquishes its existing exclusive authority.

## Audio publication preserves ownership through PLL startup

The [audio binding](../include/a733_audio_leases.h) supplies resource callbacks
to the existing [I2S platform controller](i2s-platform.md). It forwards register,
time and mutex callbacks with their original context. The binding, parent and
local controller have one serialized owner; the registry supports independent
callers concurrently.

Cold audio startup requires exclusive ownership of audio PLL1, both outputs
and all covered local audio consumers. The existing parent controller verifies
that those consumers are inactive before programming the PLL. It validates
the selected profile, lock, output gates, modulation and automatic gating.

After validation, publication atomically replaces the change token with a
fresh shared DIV5 token and records profile availability. No other consumer can
acquire the clock between those operations. Publication itself performs no
hardware validation. Active-profile adoption still requires the existing
parent controller's register checks.

Local I2S0 close restores its clock/reset state and pins before releasing local
ownership. Reference and audio-parent tokens remain held for platform lifetime.
Partial failures retain tokens. There is no automatic rollback or parent
teardown.

## GPU startup binds the existing resource manager

The [GPU parent binding](../include/a733_gpu_clock_parent.h) connects the common
registry to the existing GPU resource manager without changing that manager's
interface. Initialize both managers and reserve a private GPU client identity
before admitting any GPU, audio or other clock clients.

Poll the binding to readiness. It first acquires shared peripheral PLL0,
reference and oscillator ownership in the common registry. It then acquires
the corresponding parent lease in the GPU manager, which verifies the inherited
24 MHz reference and 400 MHz parent. Each poll performs at most one acquisition.
The binding does not program clocks, gates, regulators or GPU power.

Both tokens remain held until reboot. They prevent parent changes through
either manager while ordinary GPU local leases can open, close and reopen.
Future retuning requires coordinated, verified release. Deleting either token
would violate the other manager's ownership contract.

Startup must stop admission if the binding fails. A timeout or invalid inherited
profile retains any acquired tokens. Terminal polls perform no callbacks.
The registry and GPU manager must use the same monotonic microsecond clock.

## DMA preparation requires controller and interconnect authority

The DMA0 scope is exclusive and requires a platform handoff covering the entire
controller, its channels, dedicated bus/MBUS gates, reset and CPU/MCU routing.
Idle channel registers cannot establish that remote firmware has relinquished
ownership. The [startup binding](dma-startup.md) retains this scope throughout use.

The fabric scope protects AHB, NSI, MBUS and APB1 interconnect selectors, dividers
and global source gates. Shared fabric ownership does not stabilize the
selected PLLs: callers must also lease those parents. Dedicated peripheral
leaf gates belong to their controller scopes; unrelated gate fields must stay
unchanged without separate authority.

The registry can acquire fabric and selected-parent stability together with
exclusive DMA0 ownership. Hardware selector/rate verification, remote-MCU
handoff, clock/reset setup and production composition remain platform work.

## NPU startup holds exclusive PLL_NPU and local NPU ownership

The [NPU startup sequencer](npu-startup.md) acquires one token with exclusive
PLL_NPU and NPU scopes and shared reference, oscillator and fabric scopes,
plus PERI0 when a fabric clock selects it. The NPU scope covers the local
clock and resets; domain 4 belongs to the [power-domain owner](power-domains.md).
The sequencer holds the token for the session and never publishes it as
shared. Separate PCK-clock and DCDC2 rail leases come from the GPU/PCK manager
and the rail ledger.
The registry's DCDC2 scope is a legacy scope that grants no rail authority; the
[rail ledger](rail-leases.md) owns DCDC2, and nothing writes it. DCDC2 has no
clock ancestors and does not alter audio-profile publication. Physical supply and clock qualification
remain prerequisites for production startup.

PLL_NPU can also supply memory, fabric and video clocks. Enabling it requires
exclusion of every consumer; an idle NPU does not establish that exclusion.
The NPU's shared SRAM also requires its power domain to remain on. Memory
reservations must preserve the domain lifetime for every CPU and DMA user.

`checks/npu-startup-host.c` and `checks/npu-startup.c` run the sequencer
against the actual registry. Existing registry clients retain their earlier
evidence.

## Clock publication transfers ownership without a release window

After a trusted coordinator validates the physical profile, atomic publication
converts its exclusive PLL_NPU, display PLL1, USB01 reference or GPADC24M scope
to shared ownership. A fresh
token replaces the old identity while preserving the owner and all other scopes.
Validation and time checks precede the metadata change. Refusal leaves the old
reservation and output unchanged; publication itself proves no hardware state.

The USB extension passes a focused host check for reference
publication and concurrent independent port reservations. Its physical source
proof and consumer adoption belong to the USB platform controller. The [display handoff](display-clock-handoff.md) adopts the completed PLL and
media producers into actual scanout ownership. It refreshes every borrowed live
token before the next callback and retains the reachable token after late faults.
Its focused host composition and native compilation pass.

The thermal controller reserves GPADC24M and its conservative reference and
oscillator ancestry. Changing that shared source requires exclusion of every
ADC and thermal consumer. After source setup and verification, the coordinator
may atomically publish GPADC24M as stable while retaining all other scopes.
Publication does not itself initialize the clock or authorize a new consumer.
Local THS ownership is exclusive. Native thermal
admission also verifies APB1 and the selected source under the register mutex.

## Ownership composition has no host check

No host check combines the registry with the I2S platform fixture, the GPU
resource manager's paired parent acquisition or the DMA clock extension. Board
startup still needs to create the shared registry, complete GPU parent
admission and supply the audio binding to its parent controller. Physical
clocks, reset recovery and concurrent workloads require separate
qualification. Recorded software results are in
[clock-leases.jsonl](evidence/clock-leases.jsonl).

## Detected oscillator and normalized reference

The SD, PMIC and USB0 platform providers share the pure decoder in
`include/a733_clock_reference.h`. The pinned A733 manual §9.1.7.16 defines
XO_CTRL0 bits15:14 as 0/3=24 MHz, 1=19.2 MHz and 2=26 MHz. Bits28 and1 must
show stable and enabled. PLL_REF uses N=(bits15:8)+1 and M=(bits22:16)+1;
validation requires N80–116 and the exact equation `DCXO_Hz × N = 24 MHz × M`.
Thus observed 26 MHz with N96/M104 is supported without retuning. Table4-3
lists this configuration. The pinned kernel `ccu-sun60iw2.c` confirms the fields
and the fixed PLL_REF parent of PERI0. PERI0 bits24:23 are reserved in manual
§4.1.6.6; bit24 is not a parent selector. Other PERI0 output, divisor, gate and
modulation requirements remain enforced.

Manual §11.3.3 defines SMHC SYS_CLK24M as fixed24 MHz from the DCXO/PLL_REF
mux. USB01_REF differs: §4.1.6.198 defines selector0 as SYS_CLK24M and selector1
as raw DCXO. PMIC APBS source0 also uses raw DCXO, while source4 uses the
normalized reference. A shared clock lease does not make these rates equal.
The manual text is pinned at SHA-256
`219d3c21e5377d18a096765f429555d0693f7fa9b2ae2eb5bb3f225d8b6a09c2`.


Four focused host cases compile the actual camera and monitoring adapters with
the existing media-clock and thermal fixture setup. Each adapter refuses an
unowned entry without forwarding retention and retains an acquired mutex once
after health fails. Later polls make no register access or repeated retention.
The cases also cover invalid binding and context guards. The held-fault cases
return 1 from entry before health fails; other adapters' negative returns after
acquisition keep their existing behavior because the driver algorithms are
unchanged. RTOS, mutex and liveness boundaries are modeled. Sources, host
executables and results are frozen under
`~/.cache/sunstoneos/evidence/mutex-enter-20261020/frozen/`. No native image,
USB path, startup or physical device was executed for this correction.
