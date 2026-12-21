# Security, entropy and identity

The integrated OS implements the Crypto Engine (CE) owner, a bring-up entropy
reservoir and a read-only chip identity. Application CE calls have host
fixtures and a board test image. Physical known answers and entropy
qualification remain open.

## A733 builds trust one application per image

The owner builds and trusts the application. The integrated OS runs
application and kernel tasks at EL1 in one address space. They share kernel
data and can call the OS and FreeRTOS directly. CPU page tables enforce
read-only text, execute-never read-only data and guard pages for OS-allocated
stacks. Device address maps constrain the devices that use them. The application
and kernel form one trust domain. Running untrusted code requires a separately
designed isolation boundary. [EL1 memory protection](../memory-protection.md),
[application task startup](../../apps/os/start.c)

The cached eight-core path requires Arm's Speculative Store Bypass Safe
feature (FEAT_SSBS) on each core because task frames can migrate. It enables
store-to-load forwarding on Cortex-A76 and sets SSBS in the initial EL1 state,
exception entries and task frames. Cores share the EL1 vector table, which
has no branch-history clearing loop. The image assumes trusted application
code for speculative execution too.
[EL1 entry](../../apps/os/continue.S),
[CPU coherence setup](../../platform/a733/cpu_coherence.c)

## Capabilities

| Capability | Implementation and evidence |
| --- | --- |
| CE digests, HMAC and AES ECB, CBC and CTR | The current owner and descriptor builders have checks with modeled MMIO and DMA. Application known answers on hardware remain open. [Engine inventory](../security-engines.md) |
| CE TRNG reservoir | The 256-byte reservoir supplies bring-up entropy to Wi-Fi association, network setup and SSH. A returning radio run on port 3-1 recorded 13 refills and 13 INTID 200 interrupts using the earlier owner. Current-owner execution and entropy qualification remain open. [Radio run](../evidence/radio.jsonl), [entropy interface](../radio-entropy.md) |
| Chip identity | The EL3 startup hook reads four SID words before CPU translation and data caching are enabled. It publishes the copy for radio address derivation and default host naming. An instruction-level host check exercises the hook with modeled SID reads. The chip ID is an identifier. [Identity hook](../../apps/os/identity.c), [host check](../../checks/os-image-identity.py) |
| SSH identity and authorization | Card mode stores the Ed25519 host seed and authorized login keys on the confined FAT32 volume. Returning runs on port 3-1 demonstrated a provisioned host key surviving restart and a login-key replacement taking effect. This is file-based provisioning and the service still depends on bring-up entropy. [SSH design](../designs/ssh.md#5-randomness-and-the-host-key), [board evidence](../evidence/ssh.jsonl) |
| eFuse provisioning and secure storage | The OS has no eFuse write, hardware key-ladder or mutable secure-storage service. [Engine inventory](../security-engines.md) |

## Open work

1. Establish ownership from the boot chain through CE admission, including
   predecessor DMA and private memory. Qualify application known answers,
   interrupt completion and return to the runner with the existing vector
   image. [Engine qualification](../security-engines.md#physical-qualification-is-open)
2. Establish a supported path for raw entropy assessment and startup health
   testing. Keep the Wi-Fi and SSH reservoir limited to bring-up until the
   source is qualified. [Entropy reference gap](../security-engines.md#raw-entropy-access-remains-a-reference-gap)
3. Walk the GPU and NPU page tables produced from actual image inputs to
   check that device mappings exclude physical pages of text and read-only
   data. The existing kernel check walks CPU tables. Device queues obtain
   application buffers through the allocator and GPU leases, and the NPU
   also checks CPU writability of its output buffers. For physical-address
   DMA without an MMU, check the ranges accepted into descriptors.
   [CPU table check](../../checks/kernel-xn.py),
   [GPU queue](../../platform/a733/gpu_queue.c),
   [NPU owner](../../apps/os/npu.c)

## CE board probe

A read-only FEL snapshot observed CE clocks enabled and resets released.
The snapshot did not cover CE task registers. The OS owner checks its
mappings and IRQ route, leases the clock, cycles reset and gates, and
allocates a private DMA page before submitting tasks. The reset sequence
still needs proof of coverage of inherited DMA.
[Engine qualification](../security-engines.md#physical-qualification-is-open)

## Evidence

Record security results in `docs/evidence/security.jsonl` with `tools/evidence.py add`.

<!-- evidence-table:begin -->
1 records in `docs/evidence/security.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `security-host-checks` | 2026-11-01 |  | `` | not-run | passed | sid_id_words 4 words |
<!-- evidence-table:end -->
