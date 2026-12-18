# Video decoder in the OS image

The OS image has a JPEG service for the VE decoder at `0x01c0e000`.
It is an optional service: the first `ss_video_decode_open` powers the decoder. Applications call
[the decoder API](../include/sunstone_video_decode.h). The priority-3
device owner ([`apps/os/device-owner.h`](../apps/os/device-owner.h)) on CPU 4 uses the shared platform binding for decoder registers. What the decoder and the encoder service have in common (the fault and the phase, the leases of the rail, clocks and PCK600 bus, the wait for the domain's row during the open, the binding's close) is [`apps/os/video-unit.c`](../apps/os/video-unit.c); the decoder keeps its domain, its interrupt, its decode and its measurement record. Every
call blocks until the owner has run it and returns 1 or -1; calls from several tasks queue.
The power-domain owner controls PCK600 domain 2.
An image links the service when its application lists
`sunstone-a733-os-video-decode` in `LIBRARIES`.

One open can decode a sequence of baseline JPEG frames. Each frame completes
on INTID 81 and drains before the owner returns its packed YU12 pixels.
After CLOSE the service opens again; a service that closed after a fault stays closed until the next board power lifetime.
Port 3-1 has decoded and verified 64 repetitions of the 48-by-32 fixture.
The H.264 and HEVC executors have standalone applications.
See the [video evidence](evidence/video.jsonl).

Applications can set an absolute job deadline with `ss_video_decode_jpeg_until`.
Open accepts an absolute deadline through `ss_video_decode_open_until`.
A call without a deadline (`ss_video_decode_open`, `ss_video_decode_jpeg`)
waits for the engine's completion interrupt, and a stop ends that wait
(`apps/os/media-deadline.h`). The stop's request wakes the owner
even during an interrupt wait. An unfinished job enters the retained failure
path so the owner can close the device before detaching its mappings.

## Vendor sequence and the native diff

The reference is the vendor VE driver `cedar_ve.c` and the clock framework (`ccu_gate.c`, `ccu_common.c`, `ccu-sun60iw2.c`) in linux-orangepi 2ac08e8c, the PCK600 domain driver `pck600_domains.c`, the device tree `sun60iw2p1.dtsi` and the operating-point table `sun60iw2p1-cpu-vf.dtsi`. The [PLL design](designs/video-pll.md) and the [platform binding](video-platform.md) derive each step; this table gives the order and the difference.

| Vendor step | Reference | OS image |
| --- | --- | --- |
| Power domain 2 on before any decoder clock or reset changes | genpd attach at probe; delay row and ON command, `pck600_domains.c` 126-142 and 547-569 | The start entry registers a domain-2 row before the scheduler starts. Open requests ON once; the owner writes the delay row and the ON command, or adopts a domain already ON with no write. The binding writes no PCK600 word. |
| VDD-VE on DCDC2 at 800 mV | board schematic v1.2, sheets 2 and 6 | The owner task holds the DCDC2 rail token and requires the owner's DCDC2-verified bit. No PMIC write. |
| Critical MBUS clock gates `0x5c0` bit 0, `0x5e0` bit 14, `0x5e4` bit 18 | `CLK_IS_CRITICAL`, `ccu-sun60iw2.c` 622, 663, 688-692; enable `ccu_gate_helper_enable`, `ccu_gate.c` 213-240 | `0x5c0` and `0x5e0` are read and must be set; `0x5e4` is opened once with the key value `0x40302` ([video-platform.md](video-platform.md#cold-startup-identifies-a-fixed-rom-profile-before-power-on), "The MBUS clock gate"). |
| Reset release (`0xa8c` bit 18), bus gate (`0xa8c` bit 2) | `enable_cedar_hw_clk_reset`, `cedar_ve.c` 368-386; `enable_cedar_hw_clk_module`, 416-472 | Same order, each with readback, after the three critical gates read set. |
| Module parent PLL_VE0 (mux 1), divider 1, gate closed | `clk_set_parent` at probe, `cedar_ve.c` 1789; parent list `ccu-sun60iw2.c` 965-981 | `0xa88` selector and divider `0x01000000`, gate closed. |
| PLL_VE0 at 624 MHz: LDO, factors, enable, lock enable, LOCK wait, output gate | `setup_ve_freq`, `cedar_ve.c` 351-366; `ccu_gate.c` 157-211; lock wait `ccu_common.c` 47-64 | Factors `0x00204d00` (N=78, P0=3) written before the enable, as the manual's enable method 2 orders them; one lock wait with the kernel's bounds (three reads in a row with LOCK, at most 100 reads, 3 µs apart, then 20 µs); output gate; readback `0xf9204d00`. |
| Module gate (`0xa88` bit 31) last | `enable_cedar_hw_clk_module`, `cedar_ve.c` 416-472 | Same; `0xa88` then reads `0x81000000`. |
| Cold VCU pulse at `0x01c0e804`, bits 0 and 4 set then cleared | `set_vcu_en_regmode_to1_to0`, `cedar_ve.c` 388-405 (`CONFIG_ARCH_SUN60IW2`): read, write with the bits set, read, write with them clear; no readback check | Same, with no readback check: no source documents how the pulse bits read back (the manual has no VE register section). The two words read are recorded. Then the identity words at `+0xf0`, `+0xe0` and `+0xe4`. |
| Close: module gate, bus gate, reset, then PLL_VE0 output gate, lock enable, enable and LDO | `disable_cedar_hw_clk_module`, `disable_cedar_hw_clk_reset`; `ccu_pll_gate_helper_disable`, `ccu_gate.c` 40-69 | Same order in one register-lock hold ([video-platform.md, Close](video-platform.md#close)). |

The open adds checks that the vendor driver does not make, each read before the first write: reset asserted and bus and module gates closed, `0x1b10 & 0x30001 == 0x20000` (CM_VE_DEC_CFG with its module mode disabled and its status field at POWER_ON), the fabric and parent clocks, the 15 boot ROM words, and INTID 81 neither enabled, pending nor active. A refusal at any of these writes nothing. The service waits for the row's answer on the row's wake, under two bounds: until supply verification ends, the owner's supply budget (`A733_POWER_SUPPLY_SETTLE_US` plus `A733_POWER_SUPPLY_BUDGET_US` plus one tick, anchored at the PMIC startup deadline or the first wait, whichever is later), and once DCDC2 is verified, the 10,000 µs PCK600 bound plus two ticks; the open's own deadline caps both. A row that the owner has not answered by its bound writes nothing either: the decoder requests the row only after the entry hold and writes only after the ON answer, so the service records step `VD_STEP_ROW_TIMEOUT` and ends CLOSED with no close. It records the same step when the open's deadline passes first and the binding refuses the open with the row still pending. The binding then drops the refused open's deadline (`a733_video_decoder_cancel`), and an open refused only at its own deadline is not left failed, so a later open resumes at the outstanding row request. A failure after the first write is handled as the next section describes.

## JPEG frames share one open and reuse DMA mappings

Input is a baseline 8-bit YCbCr 4:2:0 JPEG with one interleaved scan, up to
1920 by 1080 pixels. The application supplies its source and destination as
leased large-region extents. The owner snapshots and parses the input once
in private cached memory.

Masters 6 and 7 share the IOMMU directory. The input span is read-only
and the padded luma and chroma spans are write-only. Each span has its own
guarded device-address aperture. The owner allocates cached pages as needed.
When a larger frame needs more space, it removes the old translation after
the preceding frame drains, returns those pages to the ledger and installs
the new pages at the same device address. Growth is bounded by the JPEG
input limit and the padded geometry of the largest supported frame.

The owner cleans the input pages before programming the decoder. It cleans
and invalidates the padded output spans before launch, then enables INTID 81
for the trigger. The handler masks the line and wakes the owner. The owner
acknowledges completion, checks idle status and both IOMMU masters, and
invalidates the output lines. It copies active rows into the application's
packed YU12 extent, which has no DMA padding.

Wrong input, insufficient destination capacity and other job validation
refusals leave the decoder open for later requests. An uncertain mapping
change or a failure once programming starts puts the service in FAULT.
Close checks that INTID 81 is masked. It detaches the masters before stopping
a drained decoder and after reset when a fault may have left it running.

The diagnostic image also checks poisoned guards and hashes every frame.
Ordinary images skip those checks and rely on the IOMMU, device status and
cache ownership for completion. The result's digest field is zero in those
images.

## Faults after the first write

The service follows the rule in [the failure-return audit](designs/failure-return-audit.md#a-faulted-device-service-closes-before-it-reports): a faulted device service closes before it reports.

1. A failure after the first write puts the service in FAULT. The open returns -1, and `ss_video_decode_fault` gives the step and value. The service keeps its tokens and gates and starts nothing new. Outside a stop the failure is recorded with the OS at once (site `0x941`), which makes the service unavailable, and the owner closes the device before it answers the call that failed.
2. The application's close, or the stop's close if it comes first, runs the binding's close once with `faulted` set ([video-platform.md, Close](video-platform.md#close)).
3. When every step reads back, the service is CLOSED and, after a fault, stays closed for the power lifetime. The close answers -1, the fault stays in `ss_video_decode_fault`, and the quiesce reports DONE. The run therefore ends with a normal return and its result record.
4. Two cases make the service stay FAULT, and the quiesce then reports fault site `0x941`, with the failing step in bits 31:24 and its value in bits 23:0:
   - a close step whose readback differs;
   - a binding failure whose effect is unknown, which the close does not touch.

The record names the word a refused comparison judged and why the unit failed ([video-platform.md](video-platform.md#cold-startup-identifies-a-fixed-rom-profile-before-power-on), "Failures").

[checks/os-vdec-fault-return.py](../checks/os-vdec-fault-return.py) executes the image's own quiesce registry, device owner and binding, with the application's calls queued as `os_owner_call`s, starting from the state that the stage-1 run `1794712072331160946-bd447f26` left when hold B refused:
- the quiesce or an application close closes the decoder, and the registry reaches DONE within the 3 s bound with no fault note;
- a close step that does not hold, or an uncertain failure, stays FAULT at site `0x941`.

The image of that run fails the first two cases.

## The programming as batches

The executor writes word 0, then words 2 to 657 in chunks of 64.
Each batch validates its offsets before issuing stores under one hold of
the register mutex. The native writer uses a DSB SY before and after the
batch. The byte write at `0x11b` and trigger at `0x118` use separate writes.
The [cold-start model](../checks/video-cold.py) checks programming values,
chunk boundaries and mutex ownership.

## The board record

The measurement image fills a 6,120-byte
[`vdec_check_record`](../apps/vdec-check/record.h). The first 560 bytes
describe open and close.

- 20 platform words read under the register lock at open before any write, after the cold start, and after the close: the PLL reference, the RTC oscillator word, the AHB, NSI and MBUS clocks, PLL_VE0 and its pattern words, the PLL gate configuration and status, `0x1b10`, the module word, the reset and bus gate word, the three critical gates, the PCK600 bus clock (R_CCU `0x1ac`) and the GIC enable, pending and active words for INTID 81;
- the binding's cold record (`struct a733_video_cold_record`): the critical gates at entry and before the reset release, the `0x5e4` word written and read back, the phase times and the close's hold ([video-platform.md](video-platform.md#register-lock-holds-bound-band-2-waits)), the number of PLL lock reads, and the two `0x804` words the VCU pulse read before its set and clear writes;
- after a fault: the step and value, the unit's failed, mutex-held, uncertain and late flags, the address and word of the binding's latest access before the close, and whether the fault close completed (the closed words are then the words after it);
- the identity words and the admitted compound version;
- the domain-2 row's answer, the power authority word at that answer, and whether the owner measured transitions back to back;
- the decoder task's row request and answer times, the power-domain owner's first step and the step that published DCDC2 verified, all on the owner's clock, and the system counter at the open request, the started decoder and the close;
- domain 2's transition record as the power-domain owner published it with the row's latest answer (`transition` in `struct a733_power_domain_row`).

The rest is the decode record (`struct vdec_check_decode`):

- the executor's final state and index, the status word at completion, the format word it read before programming, the status word the drain read, and the number of decoder writes;
- the parsed picture, its padded geometry, the input bytes and the active output bytes;
- each buffer's device address and mapped bytes;
- the INTID 81 interrupts taken, those taken stray, the guard result, both masters' IOMMU scan results and fault words, and the GIC enable, pending and active words after the decode;
- system counter stamps of the request, the line enabled, the trigger, the interrupt, the drain and the written output;
- the SHA-256 of the output, and each of the 661 decoder writes (offset, width and value): 659 programming writes, the enable clear and the acknowledgment.

The result also carries the reported CPU operating points, the first
frame's decode answer and pixels, and the per-frame timings.
[The host decoder](../apps/vdec-check/host.py) checks the output and resource
records. It can compare every register write with the cold model once it
binds the recorded addresses, format and completion status.

## Board stages

The `vdec-check` returning image opens the decoder, verifies a 64-frame
stream of the 520-byte fixture and closes it. The host verifies the first
frame's 2,304 output bytes against the independent reference. The application
overwrites its output between requests and compares each later frame to the
first copy. The report carries the first frame's register record and
request and trigger-to-IRQ times for every frame.

On port 3-1, the owner completed the first request in 642.0 µs from its
receipt of the request through pixel publication. The same fixture took
4,341 µs with uncached staging and batched programming. The remaining
requests took a median of 343.8 µs and a maximum of 369.6 µs from application
submission through pixel publication. Their median trigger-to-IRQ time was
12.8 µs. These timings include diagnostic guards and hashing.
Host verification, CPU clock setup, cold open and close are outside the
per-frame measurement. See [entries 6a3ca539 and 6a6ec6ed](evidence/video.jsonl).
