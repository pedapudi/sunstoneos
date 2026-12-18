# Security, entropy and identity

**Status: implemented.**

CE hashing, SHA and HMAC, MD5 and SM3, AES ECB, CBC and CTR, GCM through CE AES plus CPU GHASH, conditioned TRNG requests, authenticated inputs and CPU-staging erasure have software evidence. SID reads four ID words.

**Board-qualified scope:** None.

CE cryptographic and entropy operations have no physical qualification; read-only clock and identity observations do not qualify engine execution.

## A733 builds trust one application per image

Each SunstoneOS image runs one application that the owner builds and trusts,
including the code that runs at EL0. The operating system enforces
architectural memory permissions through CPU page tables and device MMUs, and
carries no Spectre or speculative-execution mitigations by design. If untrusted
code ever shares a CPU with protected state, mitigations must be added as a
deliberate design for that boundary.

Cached eight-core A733 images clear inherited `CPUACTLR2_EL1` bit 16 on
Cortex-A76 during CPU coherence setup so store-to-load forwarding stays
enabled. Boot requires Arm's Speculative Store Bypass Safe (`FEAT_SSBS`)
feature on every core because task frames can migrate across cores. EL1 entry
sets `SCTLR_EL1.DSSBS` so exceptions enter EL1 with `SSBS=1`, and sets `SSBS`
in the initial EL1 state and in task frames. Every core shares the single EL1
vector table with no branch-history clearing loop. The A733 Cortex-A55 r2p0 and
Cortex-A76 r4p1 cores report `FEAT_SSBS`.
[CPU coherence setup](../../platform/a733/cpu_coherence.c),
[A733 hardware facts](../hardware/a733-facts.json)

Board measurements in the unpaced four-stream fixture at equal load showed no
Cortex-A76 wake or throughput gain from the removed mitigations. Relative to
the mitigated periodic-CPU0 build, unmitigated one-shot CPU6 and CPU7 maximum
wakes moved from 12.833 and 12.333 µs to 13.000 and 13.708 µs, while stream
rates stayed close (2.301 and 2.652 GB/s versus 2.320 and 2.600 GB/s). CPU4 and
CPU5 maxima rose by 1.958 and 3.375 µs.
[Scheduler board records](../evidence/scheduler.jsonl)

## Capabilities

| Capability | Status | Key figure | Evidence and design |
| --- | --- | --- | --- |
| CE digests, HMAC, AES ECB, CBC, CTR and GCM, conditioned TRNG requests | host-tested | software evidence only | `security-host-checks` in [security.jsonl](../evidence/security.jsonl) |
| SID read | implemented | four ID words | [identity](../../apps/os/identity.c) |
| Application hash, HMAC and cipher requests | not offered | the OS CE owner serves entropy only; the standalone image that ran these operations was deleted on 2026-12-13 without having run on the board | [engine inventory](../security-engines.md) |
| Entropy assessment of the TRNG | open | no raw-source export known | [entropy](../entropy.md) |

## Open work

1. Hash, HMAC and cipher requests for applications: requests to the OS CE owner (`apps/os/ce.c`), only once an application needs them. The drivers and their host evidence remain ([engine inventory](../security-engines.md)).
2. Establish entropy: no A733 raw-source export or startup completion counter is known, and other `sunxi-trng` layouts do not establish the selected CE node. Entropy assessment, raw-source checks and current-enable startup tests are missing.
3. Add native CE GCM and further AES modes, DES, 3DES, SM4, RC4, RSA, ECC, SM2, PRNG and DRBG, key-ladder operations, eFuse provisioning and mutable secure storage. Internal key erasure is unproven.
4. Check the device page tables against the image's read-only blocks. The OS link script (`apps/os/link.patch`) places the text from 0x41000000 and then read-only data with the boot record (`os_boot`) in a read-only block of their own ([memory protection](../memory-protection.md)), and its page-table check covers only the EL1 regime. The GPU and NPU page tables are built at run time from the application's opens, the registered graphs and device-memory leases, so no host check walks the tables an image builds. Their inputs exclude CODE by construction:
   - **NPU:** every buffer lies in the pool that `apps/os/npu.c` takes from the unified allocator, whose ranges start at `APP_REGION_FLOOR` (0x48000000, `include/app_region.h`). `a733_npu_memory_init` also requires a write translation at EL1 for every buffer the NPU writes.
   - **GPU:** leased memory must be disjoint from 0x41000000 to `__device_pool_end` (`platform/a733/gpu_queue.c`). Firmware, payload and table pages are device-pool leases, and the link script places the device pool in the RAM region after `.bss`.

   The missing check walks the GPU and NPU tables that the builders produce from an image's actual inputs and requires no entry to map a page of the text or read-only blocks. A mutation that adds such an entry must fail it. Device masters without an MMU (the DMA engine, USB and the SD controllers) take physical addresses from the same device-pool and allocator sources and are not covered either.
5. Map `.rodata` read-only and execute-never in its own 2 MiB block after CODE (0x41200000 to 0x41400000, AP = 0b11, UXN and PXN), so no constant is executable at EL1. Image RAM moves up 2 MiB. In the measured images the device pool still ends below the uncached pool at 0x41c00000 (`ret-npu-load`: 0x41703000 becomes 0x41903000); every image's layout and `tools/memory_layout.py` must be rechecked first. Splitting the CODE block at 4 KiB instead would cost TLB reach on the text.

## CE board probe

1. **State at entry (read-only), done.** At FEL entry the CE reads `CE_CLK_REG` `0x81000000` and `CE_BGR_REG` `0x00030003` (the live-state capture of a 2026-11-03 scan run): enabled, out of reset, so the boot ROM or an earlier stage left it running. The CE's own registers are not read in FEL, so DMA activity is not excluded; the reset-and-gate cycle at bring-up in `apps/os/ce.c` is the exclusion.
2. **Secure bank, dropped.** The vendor's non-secure Linux driver gets TRNG bytes from the non-secure bank alone and programs no health register ([crypto-engine.md](../crypto-engine.md)), so the OS neither maps nor reads the secure bank and no SPC layout is needed.
3. **CE owner (`apps/os/ce.c`).** One straight-line device owner on core 0, with INTID 200 routed there, serves both the bring-up TRNG reservoir (for the radio station and SSH service) and the application crypto API (`ss_ce_hash`, `ss_ce_cipher`). On first use it verifies static MMIO and DMA-page mappings and the GIC route once, leases `A733_CLOCK_CE` and its parents through `os_owner_clock`, cycles reset and gates if boot left CE running, enables CE at 400 MHz (`PLL_PERI0_400M`), allocates one 4 KiB DMA page from `umem` (`UMEM_DEV_CRYPTO`), and drives tasks via INTID 200 without taking the global register lock on private CE registers. On fault it resets and gates the block, releases the clock lease, wipes DMA and reservoir memory, wakes waiters, and fails later calls while the board runs on. In its quiesce step it retires INTID 200, gates clocks, releases its lease and frees its DMA page. Health tests stay at hardware defaults; the reservoir is unqualified and for bring-up only ([entropy](../entropy.md)).

See [engine inventory](../security-engines.md), [entropy](../entropy.md), [identity](../../apps/os/identity.c) and [source provenance](../../drivers/crypto/security-sources.json).

## Evidence

Board results are records in `docs/evidence/security.jsonl`; add one with `tools/evidence.py add`.

<!-- evidence-table:begin -->
1 records in `docs/evidence/security.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `security-host-checks` | 2026-11-01 |  | `` | not-run | passed | sid_id_words 4 words |
<!-- evidence-table:end -->
