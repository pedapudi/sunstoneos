---
name: sunstone-a733-device
description: Integrate A733 peripherals into native SunstoneOS applications and prepare meaningful software evidence and queued physical tests. Use for driver adaptation, power and DMA integration, application launch/capture, and focused fixture maintenance.
---

# Deliver a complete native device path

SunstoneOS provides device services through the application kit. Applications
live in their own repositories. Follow [the application ABI](../../../docs/designs/app-abi.md)
and keep application-specific code out of the OS.

Start with the assigned row in the [hardware matrix](../../../docs/hardware.md),
its linked component document, and the accepted artifact named in the handoff.
Find missing initialization, ownership, application access, interrupt, completion
or recovery steps. Prefer closing those gaps over adding another isolated API.
Workers can submit approved jobs through the queue. The coordinator controls
physical runs. Follow the [board operations skill](../sunstone-a733-board/SKILL.md).

## Reuse the right source and preserve its execution boundary

Confirm A733 register maps, clock parents, supply rails, pin functions and routing from the pinned
A733 inputs. A device-tree node alone does not establish fitted-board wiring,
peripheral presence or electrical state. Use the
[wiring guide](../../../docs/board-wiring.md) for board routes and accessories.

Resolve device applicability before treating a family diagram or generated
register map as an implemented processor. The A733 manual explicitly defers
module availability to the device datasheet. Its OR100 labels do not add a
second A733 control processor. Preserve contrary family references and the
separate CE ownership requirement in the [remote-writer audit](../../../docs/remote-writers.md#device-applicability-excludes-or100-ce-requires-predecessor-accounting).

Reuse suitable open-source implementations through FreeRTOS adapters. Pin new
references in the existing component manifest or `sources.lock.json`, preserve
licenses, and state whether code runs on the host, CPU, accelerator or other
firmware processor. A source used for instruction comparison is not necessarily
a runtime dependency. Document opaque dependencies. Defer their replacement
until functionality and performance tuning are complete.

Trace initialization, completion and stop through the selected build options,
source-local definitions, weak overrides, interrupt handler and waiter.
For example, the [GPU reference audit](../../../docs/gpu-power.md#audit-of-the-nonreturning-identity-probe)
identifies a local definition that enables core-domain control. A build recipe
alone cannot identify the installed image or prove which instructions ran.

Compare firmware commands and payloads with the native build's pinned headers.
Command numbers can vary between driver releases. Trace normal completion
separately from timeout recovery. A reset before waking a caller can still
be necessary when that caller keeps the output buffer.

## Carry ownership through the native application

Use the existing [clock leases](../../../docs/clock-leases.md),
[power providers](../../../docs/power.md),
[memory ledger](../../../docs/designs/application-memory-layout.md) and
[DMA owner](../../../docs/dma.md) for the resources the device uses.
A local enable bit cannot establish a stable parent, settled voltage,
exclusive register access or completed device writes. Protect shared parents
while any consumer uses them.

Trace each mutex-entry callback's error contract before changing ownership
handling. Media-clock and thermal callbacks can fail before acquisition or
return a negative result after acquiring. Their retention adapters must check
actual task/mutex ownership, independently of failed health checks. Preserve
known-held uncertainty, and establish normal task context before querying a
FreeRTOS mutex holder. Unowned denial must not reach an asserting native retain.

Decode clock rates from the selected parent and its documented divider fields.
Distinguish the raw oscillator, PLL reference output and architectural counter.
One declared frequency does not establish the others. A valid reference output
need not use equal multiplier and divider fields when the oscillator differs.
Check the pinned A733 manual in `sources.lock.json` and the effective clock driver
before rejecting an observed configuration or expanding admission. Carry the
derived rates into dependent bus timing and timeout calculations.
Reuse [`a733_clock_reference.h`](../../../include/a733_clock_reference.h) for
the shared raw-oscillator and normalized-reference decoding. Check which source
the consumer actually selects before applying a frequency restriction. Reserved
bits are not source selectors. Decoded register settings establish a configured
rate. They do not measure frequency or establish clock ownership.

The OS boots [all eight cores](../../../docs/a733-smp-cached.md) even for
a single-task application. OS and application tasks share one
[EL1 translation table](../../../docs/memory-protection.md) and trust domain.
Selecting `SP_EL0` as the stack at EL1t does not lower privilege. For other
images, trace the linked stack constructor, exit handler and exception vectors.

For DMA, distinguish CPU addresses, device addresses, mapped extents, cache
visibility and lifetime. A buffer reservation alone does not prove translation
or engine confinement. Verify command streams, descriptors, tensors and outputs
against their actual address paths, including internal SRAM or bypass routes.
Exact register readback can reject unsupported state without proving the engine
uses the intended mapping.
Use the allocator's returned physical address when constructing device mappings.
If a fixed profile instead uses CPU addresses as physical addresses, explicitly
require equality before transferring ownership to the device.
Check each driver's mapping and cache rules before choosing a pool.
For example, [DMA0](../../../apps/os/dma.c) checks the copy buffers and
descriptors for writable, inner-shareable write-back mappings on first use.
For non-cacheable memory, verify the allocation and its role, every page's
translation, descriptor permissions and ordering in the consuming driver.

Cache publication must target the writer's physical address space. EL3 with its
MMU disabled uses Secure addresses, even when `SCR_EL3.NS=1`. Maintenance by
virtual address there does not publish dirty Nonsecure EL1 lines. Publish through
the existing EL1 mapping before entering the monitor, or use an explicitly
reviewed Nonsecure maintenance mapping. See the [publication audit](../../../docs/a733-multicore-reference-audit.md#publication-must-cover-the-executable-physical-address-space).
A shared byte array in an instruction model cannot verify security-tagged cache
visibility. Keep monitor writes away from unpublished dirty application lines.

Startup must retain and validate its boot inputs before provider initialization.
The [bench launch](../../../docs/board-runner.md#launch-an-os-image-on-the-bench) binds identities and
geometry. Synthetic inputs alone cannot verify launch admission.
Trace the contract (`platform/a733-smp-cached/boot.h`) through EL3 admission
(`apps/os/admission.c`) and the boot record (`os_boot()`). Build with the feature
flags that select those actual branches. Use the current runner's offline check.
An isolated callback cannot establish that the complete native entry accepts its
contract.
When adapting startup, trace where validated inputs live across exception-level
transitions and BSS clearing. Preserve those inputs until their consumers finish.
Matching structure layouts alone do not establish their lifetime.
Separate physical prerequisites from assumptions and explain the concrete failure
each prerequisite prevents. Do not demand hostile-task isolation merely to run a
trusted initial workload, or claim whole-board RAM ownership protects MMIO and
recovery code from unconstrained device addressing.

Publish output only after completion and transfer of buffer ownership. Cancellation or a
software timeout does not prove hardware stopped. Resource release requires the
device's demonstrated drain or recovery condition. Generation and client identity
must remain bound through result copy and completion acknowledgment.

The [USB0 platform driver](../../../docs/usb-platform.md) resets the block
before initialization on both card and FEL boots. Preserve shared clocks and
other controllers during reset.

Cancellation can clear the DMA start bit while writes are still in flight.
A USB disconnect delay lets the host observe disconnection but does not
prove DMA completion. Establish completion or source-backed absence of DMA for
the relevant powered lifetime before releasing its memory or resetting resources.

Check completion for every native client claimed by the application. Successful
USB transfers do not establish another task's completion when its summary fields
remain pending. Match host success to the native producer's required status and
count fields, and preserve partial results when those conditions disagree.

For [OS bench capture](../../../docs/designs/failure-return.md), read the
result and telemetry over USB0 while halted, before `reboot usb` loses DRAM.
Keep cleanup independent of telemetry decoding and reference comparisons.
For probes that save RAM, preserve their restoration and rail checks.

On a constructor failure, establish whether the device could have started.
Once it could issue work, require proof of drain or recovery before reuse.

Trace each new register access through the complete native access policy.
A controller adapter may allow an offset that the lower MMIO provider rejects.
Check the complete address and peripheral base, then exercise the real provider
in the affected case. A fixture that substitutes its read callback cannot prove
that the native access policy admits the register.

## Validate device behavior

Follow the [validation policy](../../../docs/validation.md). Exercise the
conditions that could invalidate the result, including delayed completion
and concurrent access where relevant. Check the image, configuration and
fixture against the claim before citing an earlier result.

To check reopen, run a real operation after the second open. Trace both
the OS owner's DMA attachment and any mapping state cached by the driver.
A repeated device address can hide a detached master. In the same host
fixture, refuse reattachment and confirm the hardware cannot start.
[VE0 and G2D](../../../docs/g2d-os.md#reusing-both-surfaces-across-a-decoder-restart)
exercise this with another master still using the directory.

### Match fixtures to the running image

- Follow the [host build rules](../../../AGENTS.md#host-builds-and-ssd-writes).
  Derive sources and definitions from the selected target. Rebuild dependent
  objects after shared layout changes. Verify symbols, calling conventions,
  inlined calls and MMIO widths against the linked ELF.
- Build provider inputs with their real producers. Check record lengths,
  hashes, clock parents, rails and deadlines against the actual input.
  Stage 2 on a card and `apps/os/bench-launch.c` on the bench arm the timing
  and watchdog words. A fixture that starts later must consume that armed
  contract or model arming once and pass the result to all consumers.
- Allow for cleanup work spread across scheduler ticks. Keep production
  deadlines intact when correcting a model's timing budget.
- Keep emulator stacks, scratch and return trampolines outside entire
  [allocator ranges](../../../docs/designs/application-memory-layout.md).
  Even unallocated pages can overlap a pool that excludes output arguments.
- Preserve CPU, RAM, task and scheduler state at a stop. Snapshot mutable
  model state by value so each fault case starts from the same checkpoint.
  Verify fault injection and submission counts and the native terminal state.
- Publish readiness once so polling cannot overwrite completion. Capture
  the native result before detaching a debugger. Use the captured data to
  repair reporting without replaying completed work.

If setup fails, preserve completed cases and check which results the repair
affects. Label injected GPU outputs, simulated NPU results and emulated
interrupts as model evidence. Only board records establish physical operation.
Host capture must match the frozen native producer's mode and result layout.
Derive report magic, field widths and status meanings from the frozen native
writer. A fixture assembled from the parser's own constants cannot establish
that the native writer and host parser agree.
Before freezing inputs, exercise one complete nominal producer, host capture
and cleanup path with the real entry policy. Then run the changed refusal cases.
Use the existing runner and evidence format. Keep generated logs and results outside frozen inputs.

Hand off the changed behavior, frozen artifacts, checks and their limits,
physical prerequisites and remaining qualification work. Use the existing
evidence tools and component records. Measure design budgets during
development. The [project goal](../../../docs/goal.md) sets the schedule
for end-to-end recognition benchmarks.

## Early boot0 storage reads and parameter slots

Before DRAM training, use the pinned boot0 single-sector PIO interface. Larger
reads enter a DMA path whose descriptors are in untrained DRAM. Keep the first
word of each unused DRAM parameter slot zero. The selector treats a nonzero word
as a populated timing set. Use the source audit and bounded-read contract in
[the DRAM restore design](../../../docs/designs/dram-training-restore.md#restore-reads-have-one-full-width-deadline)
before changing either early boot hook.
