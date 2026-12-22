# G2D in the OS image

The OS image links one G2D owner task for the 2D engine at 0x05440000.
Applications call [sunstone_g2d.h](../include/sunstone_g2d.h). Open, run and
close queue to [the owner](../apps/os/g2d.c) and return 1 on completion or
-1 on refusal or failure. The owner handles register access and its interrupt
handler acknowledges completion. The shared power-domain owner supplies
DE_SYS (domain 1). See [current qualification](status/display-g2d.md#g2d).

Applications can pass an absolute system-counter deadline in microseconds to
`ss_g2d_open_until` and `ss_g2d_run_until`. Zero selects no caller deadline.
The stop request wakes the owner during its open and operation waits. When
a job is still in flight, the owner attempts to stop the engine before
detaching its mappings.

## Vendor sequence and the native diff

The reference is the vendor driver in linux-orangepi 2ac08e8c (bsp/drivers/g2d/g2d_rcq, hashes in the source-identities.json beside the copy), the clock tree in ccu-sun60iw2.c and the device tree node g2d@5440000 in sun60iw2p1.dtsi.

| Vendor step | Reference | OS image |
| --- | --- | --- |
| Attach to PCK600 domain 1 before any clock or reset changes | genpd attach at probe; pck600_domains.c 104-155 | The start entry registers a domain-1 row before the scheduler starts. Open first waits for the owner's DCDC2 verification until `a733_power_supply_deadline`, then requests ON and blocks on the row's wake until `a733_power_row_deadline`: the PCK600 bound plus two ticks, 12,000 µs at the 1,000 Hz tick. Both are clipped to the open's deadline (include/a733_power_domains.h). The owner adopts an ON domain with no write. The sequence is `os_owner_domain_hold` and `os_owner_domain_on` of apps/os/device-owner.c; the G2D reads the domain's state between them, before it asks for the domain, and both waits also end when the stop is requested. |
| Deassert the G2D reset (0xa44 bit 16) | `g2d_clock_enable`, g2d.c 580-586 | Same, under the shared CCU register lock, with readback. |
| Deassert the shared DE_SYS reset (0xa74 bit 16) | g2d.c 587-593; optional shared reset, g2d.c 1534 | Same. |
| Enable the DESYS MBUS and DE AHB gates (0x5e0 bit 11, 0x5c0 bit 5) | g2d.c 599-602; both `CLK_IS_CRITICAL` (ccu-sun60iw2.c 597-600, 673-676) | Not written. The power-domain owner requires both open before it admits the row. |
| Set the module rate to 300 MHz from PERI0_300M | `assigned-clock-rates` in sun60iw2p1.dtsi, applied at probe with the gate off | With the gate off, the open writes the CCU 0xa40 word 0x0 (mux 0, divide by 1). PLL_PERI0 is never programmed; the open refuses unless CCU 0xa0 reads it enabled and locked at 1,200 MHz with the 300M output gated on. |
| Enable the bus gate (0xa44 bit 0), then the module gate (0xa40 bit 31) | g2d.c 607-610 | Same; 0xa40 must then read 0x80000000. |
| Open the engine's own gates and resets | `g2d_bsp_open`, g2d_top.c 62-72 | 0x00 \|= 3, 0x04 \|= 3, 0x08 \|= 3, 0x18 \|= 1, each read back. |
| Close: module gate, bus gate, G2D reset, DE_SYS reset | `g2d_clock_disable`, g2d.c 642-669 | Same order. The DE_SYS reset is asserted by the last DE_SYS user's return of its use ([os-device-services.md](os-device-services.md#sharing-de_sys)), so only when the display and the deinterlacer hold none; the close record still names the DE and DI gates that read open. The critical gates stay open. Domain 1 stays ON. |
| Clear the engine's own gates at close | `g2d_bsp_close`, g2d_top.c 74-84 | Not written. It follows the bus gate in the vendor order, and the asserted G2D reset clears those registers. The close clears the RCQ interrupt enables (0x20 bits 4 and 6) before the gates. |

The open adds checks that the vendor driver does not make, each read before the first write:

- CCU 0xa44 & 0x10001 reads 0: the bus gate is closed and the G2D reset asserted.
- INTID 83 is neither pending nor active (GICD_ISPENDR2 and GICD_ISACTIVER2 bit 19).
- A module clock found gated on already reads 0x80000000.
- The power-domain owner's read-only domain-1 check passes: both critical gates and the PPU bus clock (R_CCU 0x1ac bit 0) open, and policy and status agreeing at 0 or 8.

A failed entry check leaves the engine closed. A failure after an engine
write records the step and value for `ss_g2d_fault`, marks the service faulted
and starts the close sequence below. During an OS stop a job failure is
reported to quiesce only if close also fails. This lets an interrupted job
return with a completed stop when close restores the engine to idle.
[Fault-return check](../checks/os-g2d-fault-return.py)

## The open record

`ss_g2d_open` returns a `struct ss_g2d_info`: the 23 platform words before the first write and after the open (PLL and PERI0 control and gates, the G2D, DE_SYS, DE and DI clock words, the critical gates, the PPU clock, the domain-1 policy, status and delay words, the IOMMU gates, and the INTID 83 enable, pending and active words), the 11 engine-local words including the version register at 0x10, and the timing of the open. The timing covers the row request and the row's ON answer in the power owner's microsecond clock. The record also carries the domain-1 transition record that the owner published with the row's answer (`struct ss_g2d_transition`, the layout of `struct a733_power_transition`): the policy and status words before the request, the policy written, the first, last pending and target status words, the read and command counts, and the command and read times. `commands` is 0 when the owner adopted the domain. A refused row leaves the transition record zero. The record's magic is `G2DT`; images before the transition record wrote `G2DI`, which the decoder refuses. Bit 8 of the policy and status words is recorded separately and refuses nothing. apps/g2d-check/host.py decodes the record of the g2d-check application.

The open also records the supply verification. `verify_at_us` is the power owner's time at which verification may start, and `verified_seen_us` is the time the open first found DCDC2 verified. The power owner records no verification time of its own, so `verified_seen_us` is an upper bound on it. `settled_supply` is 1 when the start entry marked the supply settled.

## The supply verification wait

The power-domain owner verifies DCDC2 and DCDC4 once per boot. It starts A733_POWER_SUPPLY_SETTLE_US (5,160 µs) after its first step, which covers a 1,000 µs enable delay and a 1,040 mV ramp, unless a consumer calls `a733_power_domains_settled_supply()` before the service first runs. The G2D start entry makes that call, as the NPU startup does. The settle is not needed in the OS image for three reasons:

- **DCDC2 has no writer.** Every OS-image user of DCDC2 (G2D, the NPU, PCIe, the USB 2 platform) holds a shared rail lease and reads it.
- **DCDC4 has two writers, and each covers its own settle.** The GPU platform raises DCDC4 from 800 mV to 960 mV (drivers/gpu/a733_gpu_platform.c, RAISE_SUBMIT). It writes under an exclusive DCDC4 lease, releases the lease (RAISE_RELEASE), and then waits its own settle (RAISE_SETTLE) before the GPU's first ON. The verifier can therefore read DCDC4 during that settle. It then reads the new selector, which it accepts, and the only power domain on DCDC4 is the GPU's (domain 5), whose first ON waits for the raise's settle. The GPU performance service changes DCDC4 between operating points (drivers/gpu/a733_gpu_performance.c) only after A733_POWER_SUPPLY_DONE, when verification has finished.
- **Earlier writers finish before the image starts.** The vendor boot0 writes DCDC2 and DCDC4 at power-up, and an earlier GPU image of the same power lifetime can leave DCDC4 raised. Both finish before the runner uploads this image, which takes seconds.

The verifier reads each rail's enable bit and voltage selector, and passes only a rail enabled at an accepted selector: 800 mV for DCDC2, and 800 mV or 960 mV for DCDC4. It reads no output voltage, so it cannot detect a rail still ramping to its selector. The settle covers that case, and the three facts above show that no rail of the image ramps at the first step. G2D's power domain depends on DCDC2 only.

## Operations

`ss_g2d_run` runs one operation on the open engine. The application names its surfaces by the memory it took with `ss_memory_acquire` (the surface's `base`), offset, width, height, stride and format; the owner maps the memory an operation names for IOMMU master 10. Four operations are implemented:

- **Fill** writes a color into a rectangle of an ARGB8888 output.
- **Blit** copies a rectangle of a source surface into the output, converting from the source's format to the output's. The source and the output have the same width, height and stride, as the native builder (drivers/g2d/a733_g2d.c) requires; they may be the same region. A source pixel whose alpha byte is 0 is written as 0x00000000, and every other pixel is copied exactly (run `445859c1`). The vendor's `g2d_bsp_bitblt` programs the same alpha path:
  - pipe 0's fill colour is enabled, blender 0x00 bit 0, which every `bld_in_set` call sets (g2d_bld.c 97);
  - the fill colour at blender 0x10 is 0, in zeroed memory in both drivers;
  - alpha stays straight throughout: layer premultiply 0, `premulti_ctrl` 0, output `premul_en` 0.

  The blend function is the only difference: the vendor's SRCOVER (0x03010301) against the native COPY (0x00010001). With per-pixel alpha (layer alpha mode 0, as both drivers program it), pipe 1 is off in both, so neither blends with the destination. What a conversion writes to an X byte (formats 4 to 7) is not established on the board yet.

  The blit therefore treats alpha as coverage: a fully transparent pixel loses its colour. It suits composition and display, not data in which the alpha byte is a channel, such as camera frames or packed sensor words. No blender configuration tried copies such data exactly ([Copy paths](#copy-paths)). The rotate operation at 0 degrees does (run `1794743298175050163-4ed14c80`, [First rotate stage](#first-rotate-stage)).
- **Rotate** (`SS_G2D_ROTATE`) copies a rectangle through the [rotate module](#rotate-module).
  It turns clockwise by 0, 90, 180 or 270 degrees, then applies any
  [flips in output coordinates](#flips-after-a-clockwise-quarter-turn)
  (`SS_G2D_FLIP_H`, `SS_G2D_FLIP_V`). The module preserves every byte,
  including the colour of transparent pixels. The surfaces share a format
  and can have separate sizes and strides. The rotated rectangle must fit
  the output, with width and height exchanged for 90 and 270 degrees.
  Before mapping, the owner rejects any rotation or flip on a fill or blit.
  It rejects a rotate with a colour, format change, unsupported angle or
  flip mask above 3.
  [Rotation evidence](#first-rotate-stage)
- **Convert** (`SS_G2D_CONVERT`) converts a rectangle of a YU12, NV16 or packed 4:2:2 frame to RGB, scaling it to the output rectangle's size, through the mixer's video layer and scaler ([Camera-frame conversion](#camera-frame-conversion)). The job names one of four YUV-to-RGB tables in `csc`. The output uses one of the eight 32-bit RGB orders. Use ARGB8888 for an opaque alpha byte. X bytes remain unqualified.

Choose the copy by what the alpha byte means:
- **Exact copy.** Use a rotate at 0 degrees for data whose alpha byte is a channel, such as camera frames or packed sensor words. It copies every byte. No separate copy operation exists. The rotate module adds three rules: the output stride is a multiple of 8 bytes, both rectangles start 4-byte aligned (every surface offset and stride is), and the output has the source's format. A job that breaks the stride rule is refused at step 50 with value 3, before any engine register write.
- **Blit.** Use a blit where alpha is coverage, as in composition and display. It writes an alpha-0 pixel as 0x00000000, and it converts between the RGB formats.

Before launch the owner cleans and invalidates the lines intersecting the output rectangle and cleans the lines intersecting each source plane's rectangle. The output is maintained again after completion. Each plane uses one barrier pair across all rows. Cleaning the output before launch preserves bytes that share a line with the rectangle. The application leaves those lines unwritten until completion or fault drain.
Keep both allocations live throughout the call. The owner pins both in the allocation ledger through completion and
cache maintenance. If the engine faults, the owner retains the holds until
close can stop DMA and finish cache maintenance. [The linked operation check](../checks/os-g2d-operation.py) compares the executed cache instructions with the exact line addresses for fill, blit, rotate and conversion, including offset surfaces and partial edge lines.

| Vendor step | Reference | OS image |
| --- | --- | --- |
| Build the RCQ command blocks | `g2d_fillrectangle`, g2d_mixer.c 83-135; `g2d_vlayer_set`, `g2d_ovl_v_fc_set` | `a733_g2d_commands_at` (drivers/g2d/a733_g2d.c), the reviewed native builder with the caller's device addresses, into one non-cacheable 4 KiB command page. |
| Map the buffers | the IOMMU domain of the g2d node, `iommus = <&mmu_aw 10 1>` | `os_iommu_attach` (apps/os/iommu.h) at the first operation after an open: the output's memory read-write, a blit's source memory read-only (read-write when it is also the output's), and the command page read-only, at device addresses from `os_iommu_iova` in that order. A later operation that names other memory, or the same memory in another role, unmaps the mappings it does not use and maps the missing ones. The first attach of the lifetime installs the one directory (docs/iommu.md), and the record keeps both banks' prefetch words after it. |
| Update and task-end interrupt off, RCQ header address and length, interrupt on, update on | `g2d_mixer_apply`, g2d_mixer.c 996-1030 | 0x28 = 0, then the owner requires 0x28 bit 0 and 0x100 bit 31 to read clear; 0x20 = 0, 0x24 = 1 (clear task end) with bit 0 reading clear, 0x2c = command page address, 0x30 = 0, 0x34 = 128, 0x20 = 0x10, 0x28 = 1. The vendor writes the update bit to 0 before every job and never relies on the engine clearing it, so a second operation in one open does not depend on that; on run `2b77c3eb` the bit read 0 after the job. cfg_finish (0x24 bit 2) stays set after a job, and a write of one does not clear it (run `2b77c3eb`). The vendor never clears or reads it (`g2d_top_rcq_cfg_irq_query`, g2d_top.c 142-149, has no caller), and its interrupt enable, 0x20 bit 6, is never set: `g2d_top_rcq_irq_en` sets only bit 4 (g2d_top.c 122-126), and the owner writes 0x20 = 0x10. The record keeps the 0x24 word read before the launch, and 0x28 and 0x100 as the owner reads them after the interrupt. |
| Wait for task end, 100 ms per frame | `g2d_wait_cmd_finish`, g2d.c 778-800; `WAIT_CMD_TIME_MS` | The owner blocks until the interrupt, the stop's request or the job's absolute deadline; the interrupt, the power row and the stop wake the owner's notification ([notifications.md](notifications.md)). A timeout disarms the handler and is a fault. The vendor's reset recovery (`g2d_bsp_reset`, g2d_top.c 86-93) runs in the close that follows the fault. |
| Interrupt: acknowledge task end, pulse the mixer AHB reset, wake | `g2d_handle_irq`, g2d.c 802-812; g2d_top.c 95-100, 133-140 | `os_g2d_irq`, built with -mgeneral-regs-only: 0x24 = 1, 0x08 bit 0 cleared then set, then the owner is notified. An interrupt with no operation armed masks INTID 83 and increments the stray count. The next operation verifies the mask, retires both device sources and clears stale distributor pending state before rearming. |

An operation that fails with the engine idle and the IOMMU consistent is refused: the command build and the CPU cache maintenance before the launch and after the interrupt. The service stays open, the failing step and word are in the fault record, and the application's close detaches master 10 and gates the engine, so the run ends with a normal return. A run on a service that is not open is refused with nothing recorded, so a fault that has been reported keeps its step and word. Any other failure is a fault: a busy engine before the launch, a launch register that does not read back, no interrupt by the job's deadline, an interrupt without task end, an IOMMU fault, or an IOMMU attach or map that faulted. Then the engine may still write memory, or a register is in an unknown state.

The owner attempts to close a faulted engine before returning the job result.
An explicit close or OS stop can retry a failed close. With the engine's bus
clock and reset open, fault close first stops the engine while master 10 is
still isolated by the IOMMU. It checks the following sequence.

1. 0x20 bits 4 and 6 cleared (the interrupt enables), and INTID 83 disabled and observed disabled, as in every close.
2. 0x28 bit 0 cleared, the RCQ update off, as `g2d_mixer_apply` does before a job (g2d_mixer.c 1003).
3. 0x08 bits 0 and 1 cleared and then set, each read back: the mixer and rotator AHB resets pulsed, the vendor's recovery after a timeout (`g2d_wait_cmd_finish`, g2d.c 786; `g2d_bsp_reset`, g2d_top.c 86-93).
4. The engine reads idle: 0x28 bit 0 and 0x100 bit 31 (the mixer's start) clear.
5. Master 10 detached when the IOMMU owner records it attached. A first attach that faulted after its clock lease records the master attached before any of its writes, so the close detaches it although the service never saw the attach complete. The vendor's timeout path resets the IOMMU master only on other SoCs (g2d.c 789-792).
6. The module and bus gates and the resets, as in every close.

The shared parent-clock lease and the domain-1 row stay held across local
close. If a close step fails, it can also leave local resources held.
A failed job return alone does not establish that DMA has drained.
`ss_g2d_fault` carries the first failure, and a failed stop-close reports
the close failure at site 0x931. The linked operation check exercises close
after timeout, failed launch and faulted attach. The packed Lanczos run
demonstrates timeout and return for that mixer job. Faults that prevent
drain and mixed mixer/rotator recovery still need physical qualification.
[Linked operation check](../checks/os-g2d-operation.py)

INTID 83 is enabled at the end of the open and disabled, and observed disabled, at the start of the close. The close then detaches master 10 before it gates the engine; the last detach disables both IOMMU banks and returns the IOMMU clock lease. The CPU caches are cleaned and invalidated over the 64-byte lines that the output surface touches before the operation, and again after it, so the application reads the engine's writes through its own mapping.

`ss_g2d_run` returns a `struct ss_g2d_done`: the 0x24 word the handler read before its acknowledgment, the 0x08 word it read before the reset pulse, the 0x24 word after, the 0x24 word the owner read before the launch, the IOMMU entry words of the first attach (also when it refused), master 10's fault words after the operation, the IOMMU owner's failure step, register offset and read-back value, the count of interrupts taken with no operation armed, the surface's and directory's physical addresses, and the system-counter times of the submission, the update bit, the interrupt and the end. A rotate adds the rotate module's words: ROT_CTL after the register writes and after the finish, the ROT_INT word the handler read, ROT_INT after its write-back, and ROT_TIMEOUT. Every operation records the stray finishes its handler masked ([Rotate module](#rotate-module)) and the first stray's status word.

## Copy paths

The blit applies alpha coverage and writes 0x00000000 for an alpha-zero
source pixel. None of the alternative blender settings tested preserved
that colour. Use a zero-degree rotate for an exact copy of disjoint
rectangles when the data is carried in supported 32-bit pixels.
[Blit and rotator evidence](evidence/display-g2d.jsonl)

## Rotate module

The G2D's rotate module copies a rectangle with a rotation of 0, 90, 180 or 270 degrees and optional horizontal and vertical flips, without the blender. The service runs it as the rotate operation ([Operations](#operations)). The reference is `g2d_rotate_set_para` in g2d_rotate.c (linux-orangepi 2ac08e8c, bsp/drivers/g2d/g2d_rcq; the board kernel builds it, CONFIG_G2D_ROTATE=y). The vendor reaches it from a blit whose flag sets any of bits 8-15 (`g2d_blit_h`, g2d.c 717-728), under the same mutex as the mixer.

The vendor programs the module by direct register writes at G2D + 0x28000 (0x05468000), not through the mixer's RCQ command page. The image maps that address as Device-nGnRnE: the first gigabyte is one device block in the kernel's level-1 table (platform/a733/platform.c), and every task's table copies it. [a733_g2d_rotate_words](../drivers/g2d/a733_g2d_rotate.c) gives a job's 24 words in the vendor's order:
- the control word: mode 1, the degree field in bits 4-5 (0 to 3 for 0 to 270), the vertical flip in bit 6 and the horizontal flip in bit 7;
- the input format, the input size ((h - 1) << 16 | (w - 1), 13 bits each), three pitches and three plane addresses with their high bytes;
- the output size, with w and h swapped for 90 and 270, three pitches and three addresses;
- ROT_INT 0x10000, the finish-interrupt enable;
- the control word again with the start bit, bit 31.

The rotator preserves the input format. The vendor writes the second and third plane addresses for a single-plane format from the buffer layout on its dma-buf path, and from the caller on its physical-address path; the builder writes 0, as for a caller that gives none. The vendor refuses an input or output origin that is not 4-byte aligned and an output pitch that is not 8-byte aligned, but only after writing every register before the check. The builder refuses those jobs before any write, and also every job whose fields would overflow: w or h of 0 or above 8192, a rectangle wider than its stride, or an origin at or above 2^40. [g2d-rotate-words.py](../checks/g2d-rotate-words.py) compares the builder with a transcription of the vendor function, word for word, over 240 jobs: four degrees, four flip settings, three formats and five geometries, including a 40-bit address. The transcription was compared once with the vendor function itself, compiled on the host with its register writes recorded, over the same jobs and the three vendor refusals.

The rotator shares everything else with the mixer:
- **Gates and resets.** `g2d_bsp_open` sets the rotator's sclk and hclk gates and its AHB reset (bit 1 of 0x00, 0x04 and 0x08) with the mixer's, as the service's open does. The module clock, bus gate, DE_SYS reset and the PCK600 domain belong to the whole G2D.
- **IOMMU.** The device tree gives the G2D one IOMMU master, `iommus = <&mmu_aw 10 1>`.
- **Interrupt and timeout.** `g2d_handle_irq` (g2d.c 802-832) serves INTID 83 for both blocks: the mixer's task end first, then ROT_INT bit 0, which it clears by writing the read word back, with no reset pulse. The vendor uses 100 ms for both blocks, after which `g2d_bsp_reset` pulses both AHB resets.

The service runs one operation at a time, so its handler dispatches by the kind the owner armed ([a733_g2d_irq.h](../include/a733_g2d_irq.h)). Only the armed kind's finish completes the operation. A finish of the other kind is a stray. The line is level-triggered, so a stray left raising it would re-enter the handler until the armed operation ended. The handler therefore masks the stray at its block: it clears 0x20 bit 4 for the mixer, or ROT_INT bit 16 for the rotator, writing 0 to the status bit so that the status stays set for the close to read. It counts the stray, records its word and leaves the operation armed. A finish counts only while its enable is set, so a masked stray is not counted again. The next launch of that kind writes its enable again.

[g2d-irq-dispatch.py](../checks/g2d-irq-dispatch.py) checks the dispatch in two ways:
- for every armed kind, both finish bits, both enables and the status words' other bits;
- in a level-triggered model of the line that counts handler entries, with a stray before, at and after the armed finish. A stray costs one entry. With the stray's enable left on, the model re-enters the handler at every step until the finish, and the check fails.

A rotate runs as follows. The owner refuses a rectangle that leaves its surface, maps the memory as for a blit (the source read-only), builds the 24 words and does the cache maintenance of a blit. It then writes ROT_INT = 1, which clears the finish status and leaves the enable off, and requires bit 0 to read clear. It writes the first 22 words and requires ROT_CTL to read back the control word. Then it arms the handler for a rotate, writes the enable and the start word, and waits until the finish or the job's absolute deadline. The handler writes the finish word back. The owner then requires ROT_INT bit 0 to read clear, and records ROT_CTL, ROT_TIMEOUT and 0x24. It touches no mixer register, so the mixer's reset is not pulsed.

[os-g2d-operation.py](../checks/os-g2d-operation.py) runs the image's own rotate path and handler against a register model of the rotate module and the shared line. It checks:
- the four degrees into disjoint rectangles, as the first board stage draws them, and each flip setting: each must write the status clear, then exactly the vendor's words at the service's device addresses, then the handler's write-back, and no mixer register;
- a fill, a rotate, a blit and a rotate in one run;
- a mixer stray during a rotate and a rotator stray during a fill: each is masked, counted once with its word, and costs one handler entry;
- a rotate that never finishes, which faults at step 62 with the ROT_INT word and then closes;
- each refusal, which must touch no register, mapping or cache line.

Images with the stray's enable left on, with no write-back of the finish, or with a rotate armed as a mixer operation fail it.

### First rotate stage

The [rotation fixture](../apps/g2d-rotate/main.c) uses a 96 by 40 ARGB8888
rectangle with alpha-zero pixels and compares all four rotations. The returning
board record establishes exact copies for those rectangles, with a clockwise
90-degree rotation.
[Rotation record `1794743298175050163-4ed14c80`](evidence/display-g2d.jsonl)

Stage 14 also checks horizontal, vertical and combined flips at zero degrees.
A blit between flips switches INTID 83 from the rotator to the mixer
and back. Only the blit clears the colour of
fully transparent pixels. The application checks every pixel and releases
both allocations after close. The [decoder](../apps/g2d-rotate/host.py)
checks the padded output, source, interrupt order and mapping reuse.
[Mixed operation record `1797953051433210161-f7230e9b`](evidence/display-g2d.jsonl)

### Flips after a clockwise quarter turn

Apply flips in the rotated rectangle. For a source pixel `(x, y)` in a
`w` by `h` crop, a clockwise 90-degree turn gives `(h − 1 − y, x)`.
Coordinates start at zero in each rectangle. A horizontal flip reverses
the output columns, giving `(y, x)`. A vertical flip instead reverses
the output rows, giving `(h − 1 − y, w − 1 − x)`.

On port 3-3 both 40 by 96 ARGB8888 outputs matched every pixel.
The horizontal flip gave CRC-32 `616454fd` and the vertical flip gave
`df75d94e`. Applying the flips to the input would exchange the two
results. The [decoder](../apps/g2d-rotate/host.py) requires output axes
for both jobs. Flips at 180 and 270 degrees and a two-axis flip at
90 degrees remain unqualified.
[Quarter-turn record `1797956143671677583-b61356af`](evidence/display-g2d.jsonl)

## Camera-frame conversion

The mixer can scale a decoded JPEG or a camera frame and convert it to RGB
in one job. The result contains four bytes per pixel. For example, output
format 1 (ABGR8888) puts R, G, B and alpha in that byte order in memory.
A consumer that needs three bytes per pixel or normalized samples still
needs to prepare those values.

### Source format and the job

A planar 4:2:0 surface (`SS_G2D_FORMAT_YU12`, also called I420) stores
Y, Cb and Cr in one allocation. The surface width and height must be even.
Y starts at `offset`. Cb starts at `chroma_offset` after all the Y rows.
Cr starts `chroma_stride * (height / 2)` bytes after Cb. Each chroma plane
has one byte per two-by-two group of pixels. For padded frames, set
`height` to the stored row count and `h` to the active height.

After [JPEG decode](../include/sunstone_video_decode.h) succeeds, use the
returned width and height and the job's output base and offset. The decoder
exports active rows in Y, Cb, Cr order. Its padded device buffers are private.
For a 1920 by 1080 picture, set `stride` to 1920, `chroma_offset` to
`offset + 1920 * 1080` and `chroma_stride` to 960. G2D reads this allocation
directly. The pitch alignment requires a multiple of eight pixels per row
for this tightly packed layout. Select `SS_G2D_CSC_BT601_FULL` for full-range
BT.601 input. Plane layout alone does not identify the colour space.

An NV16 surface (`SS_G2D_FORMAT_NV16`) has two planes in the same memory:
- the luma plane at `offset`, one byte a pixel, `stride` bytes a row (at least `width`);
- the chroma plane at `chroma_offset`, one U and V pair for every two pixels of each row, `chroma_stride` bytes a row (at least `width` rounded up to even).

A packed surface (`SS_G2D_FORMAT_YUYV`, `SS_G2D_FORMAT_UYVY`, `SS_G2D_FORMAT_YVYU` or `SS_G2D_FORMAT_VYUY`, codes 0x20 to 0x23) has one plane at `offset`, 2 bytes a pixel, `stride` bytes a row (at least twice `width`): each 4 bytes hold two pixels' luma and their chroma pair, in the order the name gives.

All plane offsets and strides are multiples of four bytes. An RGB or packed surface leaves `chroma_offset` and `chroma_stride` 0. The convert reads the `w` by `h` rectangle at (`sx`, `sy`) and writes the `ow` by `oh` rectangle at (`dx`, `dy`); `sx` is even, so no chroma pair is split. The size fields encode 1 to 8192 pixels. The mixer limits below also apply to YU12.

The service checks these conditions before mapping.
- **Step 48** checks the source format, the colour table (1 through 4)
  and the even crop origin (`sx` for every format and `sy` for YU12).
  A packed crop must have even width at most 2048. Conversion requires
  zero degrees, flip and colour. Other operations leave `ow`, `oh` and
  `csc` zero. The production image requires a zero `reserved` word.
- **Step 49** requires an RGB output and validates every plane against
  the allocation and row size. It rejects odd YU12 surface dimensions,
  Cb overlapping Y and chroma fields on an RGB or packed surface.
- **Step 50** checks that each rectangle fits its surface and the output
  does not overlap the YU12 source span.

The vendor's format code 0x24, G2D_FORMAT_YUV422UVC_V1U1V0U0, names the bytes of a chroma word from the most significant, as its NV24 code 0x31 (V1U1V0U0) does. In memory the pairs are then U0 V0 U1 V1, which is NV16; code 0x25 is NV61. The first conversion stage measured that order. Read the same way, the packed codes 0x20 to 0x23 (G2D_FORMAT_IYUV422_V0Y1U0Y0, \_Y1V0Y0U0, \_U0Y1V0Y0 and \_Y1U0Y0V0, sunxi-g2d.h) hold Y0 U0 Y1 V0 (YUYV), U0 Y0 V0 Y1 (UYVY), Y0 V0 Y1 U0 (YVYU) and V0 Y0 U0 Y1 (VYUY) in memory. Mainline Linux numbers the display engine's video-layer formats in the same order (sun8i_mixer.h: YUYV 0, UYVY 1, YVYU 2, VYUY 3, NV16 4, NV61 5). The vendor's newer display BSP names code 0 VYUY (de_channel.h, de_ovl.c 315-331), which agrees if its names also read from the most significant byte. The [packed conversion stage](#packed-conversion-stage) measures the order.

The four tables (`SS_G2D_CSC_*`) name the source's colour space, and the RGB output is full range:

| Table | Source | Y coefficient |
| --- | --- | --- |
| `SS_G2D_CSC_BT601_LIMITED` | BT.601, Y 16 to 235, chroma 16 to 240 | 255/219, 1.164 (1192) |
| `SS_G2D_CSC_BT601_FULL` | BT.601, Y and chroma 0 to 255 | 1.0 (1024) |
| `SS_G2D_CSC_BT709_LIMITED` | BT.709, Y 16 to 235, chroma 16 to 240 | 255/219, 1.164 (1192) |
| `SS_G2D_CSC_BT709_FULL` | BT.709, Y and chroma 0 to 255 | 1.0 (1024) |

The converter computes each channel as (cy Y + cu U + cv V + k) >> 10, clamped to 0 to 255, with signed 13-bit coefficients and a signed 20-bit constant. [g2d-csc-tables.py](../tools/g2d-csc-tables.py) derives the four tables from the BT.601 and BT.709 matrices (ITU-R BT.601-7 section 2.5, ITU-R BT.709-6 items 3.2, 3.3 and 4.6, and ITU-T H.273 for full range) into [a733_g2d_csc_tables.h](../include/a733_g2d_csc_tables.h). Each coefficient is the real one times 1024, rounded to nearest. Each constant cancels the luma offset and both chroma offsets, and adds 512 so that the converter's truncating shift rounds to nearest.

### Vendor conversion path and the native diff

The reference is `g2d_bsp_bitblt` with flag G2D_BLT_NONE (g2d_mixer.c 304-371 in linux-orangepi 2ac08e8c, bsp/drivers/g2d/g2d_rcq) for a YUV source and an RGB output. [a733_g2d_convert_commands](../drivers/g2d/a733_g2d_convert.c) writes the same register images into the mixer's command page, with the block headers and their order of `a733_g2d_commands_at`:
- **Video layer V0** (`g2d_vlayer_set`, g2d_ovl_v.c 244-335): the format code, each plane address and pitch, and the rectangle.
- **Coarse decimation** (`g2d_ovl_v_calc_coarse`): applied when `w` is at least 8 times `ow` or `h` at least 4 times `oh`, with the scaler's input width capped at 2048. The packed case (g2d_ovl_v.c 88-95) decimates nothing, so a packed rectangle is at most 2048 pixels wide.
- **Video scaler** (`g2d_vsu_para_set`, g2d_scal.c), enabled for every YUV source, also unscaled: NV16 uses control word 0x10101, luma steps at full rate, a chroma horizontal step half the luma's and the same vertical step as luma. The filter banks come from `lan2coefftab32_full` through `fir_coef` (g2d_scal.c 248-268) for the luma horizontal, chroma horizontal and luma vertical steps, and every NV16 phase starts at 0.
- **Blender**: source-over (0x03010301), ROP 0xf0, `ch3_index0` 0x41000, pipe 0 on (0x101). The colour conversion follows the vendor's other path, `g2d_bsp_bld` (g2d_mixer.c 216-220 and 287): `bld_csc_reg_set(0, ...)` loads the pipe-0 input converter csc0 (control 1, fill colours 0x00108080, the table's 12 words at blender + 0x110), and `bld_cs_set` with an RGB format sets `out_color` 0, so the blender works in RGB. When the blender works in YUV and csc2 converts its output, as `g2d_bsp_bitblt` sets it, luma below 16 reaches the table as 16 ([second conversion stage](#second-conversion-stage)).
- **Write-back** (`g2d_wb_set`): the output's format, address, pitch and size.

For YU12, the A733 User Manual section 14.5 limits each input axis to
7680 pixels, each output axis to 2048 and the resize ratio to 1/16 through
32. The vendor driver selects format 0x2a (`G2D_FORMAT_YUV420_PLANAR`).
The video layer takes explicit addresses in Y, Cb, Cr order
(`g2d_ovl_v.c` lines 317–324). The offset swap in `g2d.c` lines 334–337
belongs to the single-buffer adapter. The direct address path bypasses it
(`g2d_mixer.c` lines 471–499). Both chroma planes use half the horizontal and
vertical crop offsets. The scaler also halves the vertical chroma step
and sets both chroma phases to 0xfffc0000 (`g2d_scal.c` lines 384–404
and 453–463). The host checks cover the programmed order and phases.
The [returning check](../apps/g2d-check/main.c) selects stage 11 when
the bench volume contains `/input/yu12`. Two flat patches with opposite
chroma offsets check the two channels and the write extent. Use varying
chroma to check sampling positions separately.

A packed source differs from NV16 in five words or groups: one plane, with pitch 1 and address 1 zero (`g2d_byte_cal` gives 2 bytes a pixel, g2d.c 368-370); no coarse decimation; control word 0x101, since `filter_type` is 1 only for codes above 0x23 (g2d_scal.c 287-290); and the vertical luma bank, `linearcoefftab32` (g2d_scal.c 19-26, phase p with taps 64 - 2p and 2p) instead of the Lanczos bank (g2d_scal.c 339-360). The chroma steps, sizes and horizontal bank are NV16's.

The [scaler registers](../drivers/g2d/g2d_mixer_type.h) provide coefficients
for horizontal luma and chroma and vertical luma. There is no separate
vertical chroma bank. The host models vertical chroma as linear interpolation
for packed 4:2:2 and for the [YU12 replay](#jpeg-replay). The packed path
uses the luma step and phase for chroma vertically. The replay uses half
the luma step and a chroma phase of −1/4 sample. At output row `j`,
the source coordinate is `2j − 1/4`, or phase 24 of 32 after row `2j − 1`.
The linear weights are 16 and 48 divided by 64. Repeat the first row at
the top edge. This prediction leaves other YU12 phases untested.

In the vendor driver the csc0 path never runs for a real frame: g2d_mixer.c 202 reads `if (src->resize.w == 0 || src->resize.h)`, which refuses every job with a nonzero height. The builder takes only its conversion order; the scaler words come from g2d_scal.c, which the vendor's bitblt path reaches.

The vendor's YUV-to-RGB blocks (`Ycbcr2rgb_601` and `Ycbcr2rgb_709`, g2d_bld.c 37-50 and 66-79) differ from the derived tables, and their labels do not match their contents. [g2d-csc-tables.py](../checks/g2d-csc-tables.py) compares each derived table with the block that gives full-range RGB from the same source range, at neutral chroma (U = V = 128):

| Table | Vendor block | Vendor's grey for Y 0, 16, 128, 235, 255 | Derived table's grey |
| --- | --- | --- | --- |
| BT.601 limited | `Ycbcr2rgb_601` words 0 to 11 | 0, 0, 130, 254, 255 | 0, 0, 130, 255, 255 |
| BT.601 full | `Ycbcr2rgb_601` words 24 to 35 | 0, 15, 127, 234, 254 | 0, 16, 128, 235, 255 |
| BT.709 limited | `Ycbcr2rgb_709` words 0 to 11 | 0, 0, 130, 254, 255 | 0, 0, 130, 255, 255 |
| BT.709 full | `Ycbcr2rgb_709` words 24 to 35 | 0, 0, 112, 219, 239 | 0, 16, 128, 235, 255 |

The vendor's BT.709 full block subtracts 16 from luma: its constants are 16 times 1024 lower than its chroma coefficients cancel, so full-range BT.709 frames lose luma 0 to 16 and every value above 239. Its other blocks have no rounding term, so the truncating shift lowers most outputs by up to 1; the BT.601 full block's constant is also 1 lower than its chroma coefficients cancel, so grey Y becomes Y - 1. The derived and vendor tables differ in the constants of all four tables and in the BT.601 full table's G coefficients (-352 and -731 against the vendor's -353 and -732).

The builder writes nothing for a job that the vendor refuses or that the registers cannot hold:
- a source format other than 0x20 through 0x25 or 0x2a, an output format above 7, or an unknown table;
- a size of 0 or above 8192, or an odd `sx`;
- a packed source with an odd `w`, a `w` above 2048, or a chroma address or stride;
- a stride narrower than its rectangle, or an address that is not 4-byte aligned;
- a scaler step of 16 or more after any coarse decimation. Packed input lacks coarse decimation, so this limits its raw downscale ratio;
- a rectangle whose first byte is at or above 2^32.

[The command check](../checks/g2d-convert-words.py) compares the command
page with a transcription of the vendor functions and the derived tables.
It includes 1920 by 1080 YU12 scaled to 224 by 224, an odd-sized crop,
coarse decimation, the ratio limits and invalid plane addresses.

[The linked operation check](../checks/os-g2d-operation.py) checks launch,
mapping reuse and cache maintenance for each source format. For YU12 it
checks the decoder's active layout and a cropped padded frame, including
the last cache lines in both chroma planes. A job that extends Cr past
the allocation must fail before mapping or cache maintenance.

### JPEG replay

Give the returning `g2d-check` image `--input jpeg=FRAME.jpg` and
`--decoder apps/g2d-check/host.py`. Use one 1920 by 1080 horizontal 4:2:2
frame from [webcam capture](status/usb.md). Stage 12 waits for
[VE0 completion](video-decode-os.md#jpeg-frames-share-one-open-and-reuse-dma-mappings)
and close. G2D then reads the same active YU12 allocation and writes
480 by 270 ARGB8888 pixels. This size divides both axes by four,
so each filter uses a single phase and the coarse stage drops no rows.
The diagnostic returns the JPEG, decoded planes and framed output.
Compare `jpeg_sha256` with the submitted file.

The host uses FFmpeg to decode the original samples. It checks each Y
sample and the range of each vertically adjacent chroma pair. A tolerance
of two levels allows one level of inverse transform rounding in each
decoder. This is a test prediction. The vendor specifies no vertical
reduction kernel. The host reports differences from the rounded pair
mean separately. It predicts every G2D word from the returned planes
using the [vendor coefficients](#vendor-conversion-path-and-the-native-diff)
and vertical filtering first. Require exact agreement, intact guards,
unchanged inputs, ordered completion times and successful closes.

Run `checks/g2d-check-host.py --output DIR --jpeg FRAME.jpg` for a
software check with simulated device owners. The decoder model averages
the chroma pairs. The reported handoff time on the board includes decoder
close, a source checksum and G2D open. It measures a single replay.

### Reusing both surfaces across a decoder restart

Stage 13 takes two files from the same 1080p webcam capture. Use
`--input jpeg=seq1.jpg --input jpeg2=seq32.jpg` in that order with the
stage 12 image target and decoder. The [host check](../checks/g2d-check-host.py)
pins the two JPEG hashes. Pass `--jpeg FIRST/output.bin --jpeg SECOND/output.bin`
to that check to verify the [reference captures](../apps/g2d-check/host.py)
and their guarded CRCs before testing the sequence.

The application alternates the inputs for two sessions of 30 frames each.
Each session represents one second of work at the camera's nominal rate.
After the first frame, the application offers the second JPEG once
without its final byte. The parser must report step 11, detail 1 within
250 ms. The answer and both guarded surfaces must remain intact, and the
next full frame must clear the refusal. The decoder closes after each
session. G2D stays open across the restart.
The [IOMMU owner](iommu.md) removes the decoder mappings after drain and
retains the G2D mappings. Each conversion completes before the decoder
reuses the YU12 allocation. The application checksums the compressed input,
the YU12 planes with both guards and the uncached RGB surface with its border.

Require stage 13, all 60 frames, matching CRCs, one G2D attach, unchanged
disjoint device addresses, ordered completions and successful opens and
closes. The pipeline interval runs from decoder submission through the
return of the G2D call. The elapsed rate includes checksums and device opens
and closes. This is serial, unpaced replay from memory. It excludes input
file reads and camera capture.

### First conversion stage

The source byte order for hardware code 0x24 is NV16. The board comparison
used the luma plane and U/V chroma pairs from a 640 by 480 frame.
[Conversion records](evidence/display-g2d.jsonl)

### Second conversion stage

The vendor's YUV-blend path floors luma at 16 before csc2. Converting at
pipe 0's input and blending in RGB preserves luma 0 through 15. Both the
fill-colour changes and the writeback rounding bit left the vendor result
unchanged in the comparison. The production path puts the rounding bias
in the csc0 tables. [Conversion record `1794752244516494656-bd8feb22`](evidence/display-g2d.jsonl)

### Third conversion stage

The four derived tables preserve the input luma and round the converted
channels to nearest before saturating. Over all possible 8-bit YUV triples
the host arithmetic check finds at most one level of channel error against
the real-valued matrix rounded to nearest. [CSC table check](../checks/g2d-csc-tables.py)

The returning board record establishes exact ARGB8888 output against the fixture
model for all four tables on 640 by 480 NV16. The same run matches the 320 by
240 and 224 by 224 downscale models on identical input rows with a horizontal
ramp. The scaler model rounds each sample position to the nearest of 32 phases.
These frames exercise horizontal filtering and phase selection.
NV16 enlargement and coarse decimation remain unqualified.
[NV16 record `1794754244027087094-2256ed85`](evidence/display-g2d.jsonl)

### Packed conversion stage

The [packed diagnostic](../apps/g2d-convert/main.c) uses the production
two-tap vertical filter without coarse decimation. Four unscaled jobs
read the same 640 by 480 image stored in YUYV and UYVY order. Selecting
YVYU and VYUY for those buffers exchanges U and V while preserving luma.
The two jobs in each pair must agree, and the two pairs must give different
colours. For each job, only the selected byte order may match every
even-numbered pixel. The [host check](../checks/g2d-convert-host.py)
covers all four orders. On [port 3-1](evidence/display-g2d.jsonl) in run
`1797927718463229219-f34fc304`, both original orders produced CRC
`cf470249` and both U/V swaps produced `eefdaea0`. The board identified
each order uniquely. Source and row padding stayed intact through all six
jobs. YVYU took 1,048.125 µs and VYUY took 1,048.667 µs on the engine.

Four YUYV jobs test scaling. One scales a row ramp to 224 by 250.
Three read the same generated bytes as 640 by 480, 1920 by 1080 and
160 by 120 frames. They share the same source and output addresses
with input strides of 1,280, 3,840 and 320 bytes respectively. All three
produce 224 by 224 ARGB8888 with limited-range BT.601 conversion.
Each job has a 100 ms deadline. On failure the application closes
the engine without reading either surface.

The [decoder](../apps/g2d-convert/host.py) reconstructs the input from its
seed, applies the linear vertical filter, rounds and clamps to one byte,
then applies the horizontal filter. Intermediate rounding makes the two
filter orders distinguishable. Both downscaled 224 by 224 outputs matched every word.
The internal pipeline order remains undocumented.
[640 by 480 record `1797919171817707322-e774e994`](evidence/display-g2d.jsonl) ·
[Both sizes `1797953276779642505-2f8538c8`](evidence/display-g2d.jsonl)

On port 3-3, [enlargement from 160 by 120 to 224 by 224](evidence/display-g2d.jsonl)
matched all 50,176 words in run `1797957580594210160-3e6f74bb`.
The model clamps the sample position to the final input sample before
filtering. Clamping only the filter tap indices would change 441 words
in the last two columns. The generated frame took 224.708 µs from
submission to completion.

Actual UVC conversion also needs a contiguous input surface and colour metadata
from the camera. NV12 is unsupported.

### NV16 scaling with varying rows

The [conversion diagnostic](../apps/g2d-convert/main.c) reads the first
614,400 bytes of the random YUYV source again as 640 by 480 NV16.
This matches the [OV5640 capture layout](../apps/os/camera.c) at VGA.
Both planes have 640 bytes per row. Interleaved U and V start 307,200
bytes after the first luma sample. The diagnostic uses generated data
and does not exercise camera DMA.

For 224 by 224 output, both input dimensions fall below the coarse
decimation thresholds in `g2d_ovl_v.c` lines 97–125. The
[command builder](../drivers/g2d/a733_g2d_convert.c) follows
`g2d_scal.c` lines 361–383 and 453–475. It selects a Lanczos vertical
luma bank and starts both planes at phase zero. The scaler has no
separate vertical chroma coefficient registers. The
[host model](../apps/g2d-convert/host.py) uses linear vertical chroma
interpolation as in the YU12 replay. The [host check](../checks/g2d-convert-host.py)
also tests whether the comparison rejects chroma filtered with the luma
bank. It compares every ARGB8888 word after limited-range BT.601 conversion.

On port 3-3, all 50,176 output words from one generated VGA frame
matched Lanczos vertical filtering for luma and linear vertical filtering
for chroma. Submission through completion took 1,124.917 µs.
[NV16 record `1797967795111727318-09538317`](evidence/display-g2d.jsonl)
