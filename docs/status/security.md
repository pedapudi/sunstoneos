# Security, entropy and identity

The integrated OS implements the Crypto Engine (CE) device owner, a 256-byte
bring-up entropy reservoir, and a read-only chip identity hook. Application CE
calls have host fixtures and a board known-answer image (`ce-vectors`).
Physical known answers and production entropy qualification remain open.

## A733 builds trust one application per image

Each SunstoneOS image runs one trusted application compiled by the board owner.
Application tasks and OS tasks execute together at AArch64 Exception Level 1
(EL1) in a single virtual address space, sharing kernel data and calling
FreeRTOS directly. Hardware page tables still enforce bug-catching memory
rules. Code pages are read-only and executable, read-only data is read-only and
execute-never (XN), and every OS-allocated task stack has an unmapped guard
page below it. Device address maps constrain Direct Memory Access (DMA) masters
that translate through a Memory Management Unit (MMU). Because the application
and kernel share one trust domain, running untrusted code would require a
separate isolation boundary
([EL1 memory protection](../memory-protection.md),
[application task startup](../../apps/os/start.c)).

The cached eight-core boot path requires Arm's Speculative Store Bypass Safe
extension (`FEAT_SSBS`) on every core because task frames can migrate across
cores. Startup enables store-to-load forwarding on the Cortex-A76 cores
(clearing `A76_DISABLE_LOAD_PASS_STORE` in `CPUACTLR2_EL1`) and sets `SSBS` in
the initial EL1 state, exception entries (`SCTLR_EL1.DSSBS`), and task frames.
All cores share the EL1 vector table without a branch-history clearing loop, so
speculative-execution isolation also relies on the single-trust-domain model
([EL1 entry](../../apps/os/continue.S),
[CPU coherence setup](../../platform/a733/cpu_coherence.c)).

## Capabilities

| Capability | Implementation and evidence |
| --- | --- |
| CE digests, HMAC, and AES (ECB, CBC, CTR) | The current CE owner and descriptor builders pass host checks with modeled Memory-Mapped I/O (MMIO), DMA, and asynchronous interrupts. Physical known answers on hardware remain open ([engine inventory](../security-engines.md)). |
| CE TRNG reservoir | The 256-byte True Random Number Generator (TRNG) reservoir supplies bring-up entropy to Wi-Fi association, network setup, and Secure Shell (SSH). A returning radio run on port 3-1 recorded 13 refills and 13 interrupt ID (INTID) 200 completions using an earlier owner. Current-owner execution and production entropy qualification remain open ([radio run](../evidence/radio.jsonl), [entropy interface](../radio-entropy.md)). |
| Chip identity | The Exception Level 3 (EL3) startup hook (`board_identity_prepare`) reads four 32-bit Security ID (SID) words from `0x03006200` before CPU translation and data caching turn on, then publishes the 24-byte copy for radio hardware-address derivation and default host naming. An instruction-level host check exercises the hook with modeled SID reads. The chip ID serves as an identifier rather than a secret key ([identity hook](../../apps/os/identity.c), [host check](../../checks/os-image-identity.py)). |
| SSH identity and authorization | Card mode stores the Ed25519 host seed and authorized login keys on the confined FAT32 volume. Returning runs on port 3-1 proved that a provisioned host key survives restart and that replacing a login key takes effect. This provides file-based provisioning, and the service still relies on the bring-up entropy reservoir ([SSH design](../designs/ssh.md#5-randomness-and-the-host-key), [board evidence](../evidence/ssh.jsonl)). |
| eFuse provisioning and secure storage | The OS implements no eFuse write path, hardware key-ladder access, or mutable secure-storage service ([engine inventory](../security-engines.md)). |

## Open work

1. Establish ownership from the boot chain through CE admission, verifying
   predecessor DMA exclusion and private DMA memory reachability. Qualify
   application known answers, interrupt completion, and clean return to the
   runner using `ce-vectors`
   ([engine qualification](../security-engines.md#physical-qualification-is-open)).
2. Establish a documented path for raw entropy assessment and startup health
   testing. Keep the Wi-Fi and SSH reservoir restricted to bring-up until the
   source is qualified
   ([entropy reference gap](../security-engines.md#raw-entropy-access-remains-a-reference-gap)).
3. Walk the GPU and NPU page tables built from actual image inputs to verify
   that device mappings exclude physical pages of kernel text and read-only
   data. The existing kernel check walks CPU tables only. Device queues obtain
   application buffers through the memory ledger and GPU leases, and the NPU
   also verifies CPU writability of output buffers. For physical-address DMA
   without an MMU, audit the address ranges accepted into descriptors
   ([CPU table check](../../checks/kernel-xn.py),
   [GPU queue](../../platform/a733/gpu_queue.c),
   [NPU owner](../../apps/os/npu.c)).

## CE board probe

A read-only FEL snapshot observed CE clocks enabled and resets released after
boot, without inspecting CE task registers. Before submitting tasks, the OS
owner verifies MMIO mappings and the GIC route, leases the CE clock, cycles
resets and clock gates, and allocates one private 4 KiB DMA page. Physical
evidence that this reset sequence clears inherited boot-ROM DMA remains open
([engine qualification](../security-engines.md#physical-qualification-is-open)).

## Evidence

Record security results in [security.jsonl](../evidence/security.jsonl) with `tools/evidence.py add`.
