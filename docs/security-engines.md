# A733 security-engine implementation and qualification

The A733 System on Chip (SoC) includes a hardware Crypto Engine (CE) v5 with
separate non-secure (`0x04603000`) and secure (`0x04603800`) register banks.
Every integrated SunstoneOS image links the CE device owner
([apps/os/ce.c](../apps/os/ce.c)) and pure descriptor builders
([drivers/crypto/a733_ce.c](../drivers/crypto/a733_ce.c)) into its core
([OS build](../cmake/sunstone-os-core.cmake)). The owner runs as a single
FreeRTOS task (`os-ce`) pinned to the service core, CPU0, and drives the
non-secure bank one hardware task at a time on channel 2.

The owner serves two workloads. First, it runs application digest, Hash-based
Message Authentication Code (HMAC), and Advanced Encryption Standard (AES)
requests. Second, it refills a 256-byte True Random Number Generator (TRNG)
entropy reservoir used during bring-up by the Wi-Fi station, network setup, and
the Secure Shell (SSH) service ([radio and SSH entropy](radio-entropy.md)). SSH
and Wi-Fi protocol cryptography still execute in their own software libraries
rather than offloading to CE.

## Application API and usage

Applications call `ss_ce_hash` and `ss_ce_cipher` from task context using
[include/sunstone_ce.h](../include/sunstone_ce.h). Each call queues a request
to the CE owner and puts the calling task to sleep until the owner completes or
refuses it. Both functions return `1` on success and `-1` when arguments are
invalid, the service is stopping, or the engine has failed.

- **Hashes and HMAC (`ss_ce_hash`).** Accepts `SS_CE_MD5` (16 bytes),
  `SS_CE_SHA1` (20 bytes), `SS_CE_SHA224` (28 bytes), `SS_CE_SHA256` (32
  bytes), `SS_CE_SHA384` (48 bytes), `SS_CE_SHA512` (64 bytes), and `SS_CE_SM3`
  (32 bytes). Passing `key_bytes > 0` computes RFC 2104 HMAC with a key up to
  `SS_CE_HMAC_KEY_MAX` (1,024 bytes). The caller must pass the exact digest
  length in `digest_bytes`.
- **AES block modes (`ss_ce_cipher`).** Supports Electronic Codebook
  (`SS_CE_ECB`), Cipher Block Chaining (`SS_CE_CBC`), and Counter (`SS_CE_CTR`)
  with 16-, 24-, or 32-byte keys (AES-128, AES-192, or AES-256). Input length
  `bytes` must be a nonzero multiple of 16. In-place operation (`input ==
  output`) is allowed. For CBC and CTR, `iv` holds the 16-byte initialization
  vector or initial 128-bit big-endian counter and is updated on success with
  the continuation value (the last ciphertext block for CBC, or the next
  counter block for CTR). ECB takes no IV (`NULL` is accepted), and CTR ignores
  the `decrypt` argument.

These AES modes are raw block-cipher primitives and provide no integrity check.
Protocols requiring authenticated encryption must use an authenticated
encryption interface. Caller buffers must stay valid and unmodified (other than
`output`, `digest`, and `iv`) until the call returns, and callers must read
outputs only when the return value is `1`.

```c
#include "sunstone_ce.h"
#include <stdint.h>

int hash_and_encrypt(const uint8_t key[16], uint8_t iv[16],
                     const uint8_t *plain, uint8_t *cipher, size_t bytes,
                     uint8_t digest[32])
{
    if (ss_ce_cipher(SS_CE_CBC, 0, key, 16, iv, plain, cipher, bytes) != 1)
        return -1;
    return ss_ce_hash(SS_CE_SHA256, NULL, 0, cipher, bytes, digest, 32);
}
```

## Ownership, DMA staging, and fault containment

The engine stays untouched until the first entropy consumer or application call
uses it. On first use, the owner checks static Memory-Mapped I/O (MMIO)
mappings and the Generic Interrupt Controller (GIC) route for interrupt ID
(INTID) 200, leases the shared parent clocks and exclusive CE clock, validates
parent clocks (including RC16M for the TRNG), cycles CE resets and clock gates,
enables CE at 400 MHz from `PLL_PERI0_400M`, and enables the TRNG
double-entropy source (`CE_REG_LPC` bit 1).

The owner then allocates one private 4 KiB write-back Direct Memory Access
(DMA) page (`struct a733_ce_memory` in
[include/a733_ce.h](../include/a733_ce.h)) from the memory ledger and verifies
its physical address is 64-byte aligned within the engine's 40-bit DMA address
range. Each field in that page sits on separate 64-byte cache lines so cache
clean and invalidate operations never interfere with neighboring fields. This
single-page layout sets the per-task chunk limits of 2,048 bytes for hashing
and 1,024 bytes for AES. The engine performs hash compression and AES
transforms while CPU0 handles message padding, HMAC key preparation, and
multi-chunk continuation. Each hardware task runs with a 2-second timeout
(`A733_CE_TASK_TIMEOUT_US`), and caller wait bounds scale with chunk count.

When a task completes, the INTID 200 interrupt handler masks the line in the
GIC distributor and wakes `os-ce` without reading CE registers. The owner
checks hardware completion and error registers before invalidating and copying
results, then zeroes and cache-cleans its DMA staging buffers. On any mapping,
clock, cache, timeout, hardware status, or all-zero first TRNG fault, the owner
closes admission permanently until reboot, disarms INTID 200, attempts to reset
and gate the engine, zeroes and cleans the 256-byte entropy reservoir, wakes
waiters, and returns `-1` to all subsequent calls while the rest of the OS
continues running. Normal OS quiesce waits for any active interrupt handler to
finish, retires INTID 200, gates CE clocks, releases the clock lease, and wipes
and frees the DMA page ([apps/os/ce.c](../apps/os/ce.c)).

## Current verification status

Host fixtures validate software behavior without board access. The
[application service check](../checks/ce-app-service.c) exercises the real
owner and descriptor builders against a hardware model of CE, the Clock Control
Unit (CCU), Real-Time Clock (RTC), GIC-600, and cache, checking FIPS 180-4
SHA-256, RFC 4231 HMAC-SHA256, NIST SP 800-38A AES-128/192/256 vectors, fault
containment, and zero steady-state CCU or address-translation overhead. The
[IRQ check](../checks/ce-irq.c) runs the owner under host FreeRTOS with
asynchronous INTID 200 delivery, spurious wakeups, clock-lease arbitration, and
OS quiesce.

Physical hardware verification remains incomplete. The records in
[security-engines.jsonl](evidence/security-engines.jsonl) cover host checks of
an earlier driver, and a returning [radio run on port 3-1](evidence/radio.jsonl)
recorded 13 TRNG refill completions on INTID 200 with that earlier owner.
Physical known-answer results for the current owner and its application API
remain open.

## The silicon inventory includes unfinished hardware functions

The [source manifest](../drivers/crypto/security-sources.json) pins reference
URLs, revisions, SHA-256 hashes, and licenses. Cached reference paths are
relative to `~/.cache/sunstoneos/sources/`. A733 datasheet section 3.11
establishes which cryptographic blocks exist on the SoC, and A733 User Manual
V1.00 section 19 specifies CE descriptors and control registers. Linux's
`CONFIG_ARCH_SUN60IW2` selects CE v5 as a development reference, and Linux
executes none of SunstoneOS's native code. Adapted CE definitions retain their
original license notices.

| Hardware function | Native support and remaining evidence |
| --- | --- |
| MD5, SHA-1/224/256/384/512, SM3 | Implemented in `apps/os/ce.c` with software padding and engine compression. All require physical known answers, DMA visibility, and completion evidence. The pinned Linux caller implements MD5 and SHA, while SM3 has a selector without a registered caller in that source. |
| HMAC | `ss_ce_hash` composes HMAC in software over each supported engine hash. The manual documents separate hardware HMAC selectors for SHA-1 and SHA-256. |
| AES | ECB, CBC, and CTR use native CE modes at 128, 192, and 256 bits. Native CE Galois/Counter Mode (GCM), CTS, OFB, CFB, CBC-MAC, OCB, XTS, and non-128-bit CTR widths remain unimplemented. |
| DES, 3DES, SM4, RC4 | The datasheet lists these ciphers. Native operations remain unimplemented. Their hardware inventory status is independent of application algorithm choices. |
| Public-key engine | RSA up to 4,096 bits, Elliptic Curve Cryptography (ECC) up to 521 bits, and SM2 are present on silicon. User-manual sections 19.1.4.16 and 19.1.4.17 describe microcode operations and operand ordering. Native operations remain unimplemented. |
| Conditioned TRNG | The reservoir reads 32-byte SHA-256-conditioned blocks from the non-secure bank with hardware health defaults and the double-entropy source enabled. Raw-source assessment, startup health verification, and current-owner physical execution remain unqualified. |
| PRNG and DRBG | The manual describes Pseudorandom Number Generator (PRNG) and Deterministic Random Bit Generator (DRBG) state operations. The CE owner does not expose them. |
| Hardware keys and key ladders | Hardware Unique Key (HUK), Secret Symmetric Key (SSK), Root Secret Symmetric Key (RSSK), internal-key selectors, and secure-bank key-ladder controls exist in silicon. Native access remains unimplemented, and current tasks use caller-supplied keys only. |
| SID and one-time storage | The datasheet describes 4 Kbits of Security ID (SID) eFuse with protection bits and Static RAM (SRAM) shadows. The EL3 identity hook reads four chip-ID words. Key access, eFuse programming, and mutable secure storage remain unimplemented. |

Neither A733 board has populated eMMC, UFS, or designated scratch NVMe storage,
so secure storage over those media cannot be qualified here. A microSD-backed
service would require the storage owner's partition confinement, verified
backup, and write authorization. Reading chip identity never authorizes eFuse
programming or modifying protection bits.

## Raw entropy access remains a reference gap

The CE TRNG descriptor returns SHA-256-conditioned output. The documented
health registers expose cutoffs and enable bits, with no raw-sample export and
no startup-completion counter. The inspected CE v5 vendor driver supplies
neither mechanism. These limitations apply to all inspected references.

The cached Linux tree also contains a separate `sunxi-trng` driver with jitter
configuration and counter registers matching `allwinner,sunxi-trng`. The A733
Device Tree Source (DTS) node instead matches `allwinner,sunxi-ce` and supplies
only the two CE register banks. Those register layouts are incompatible, and no
A733 path from `sunxi-trng` to raw CE samples exists, so no register probe or
sampling image uses it.

The vendor secure-key adapter invokes Secure Monitor Call (SMC) functions in
trusted firmware and provides weak stubs that fail when no firmware service is
installed. That source establishes no installed secure-key or entropy SMC
service on the A733. Qualifying an entropy consumer for production still
requires a documented raw-sample path, statistical and physical source
assessment, and verified startup health tests for the current enable epoch.
Statistical tests on conditioned output or discarded block counts satisfy none
of those requirements.

## Physical qualification is open

The reference CE device-tree node requests 400 MHz from `PLL_PERI0_400M` and
routes non-secure and secure interrupts to INTIDs 200 and 201. The OS owner
enables CE at 400 MHz on first use, takes completion on INTID 200, and leaves
secure INTID 201 masked. Because the reference stop helper is unsupported and
an idle-looking status register alone does not prove inherited DMA has drained,
the owner cycles resets and gates at bring-up and attempts reset and gating on
a fault. Physical qualification requires evidence that the boot chain excludes
competing secure and non-secure clients, that reset clears inherited work, and
that the engine holds stable clock ownership and reaches its private DMA page.
The native image uses only the non-secure bank and never touches the secure
bank ([remote-writer audit](remote-writers.md)).

Once ownership and DMA reachability are verified on the board, run the existing
`ce-vectors` application ([apps/ce-vectors/main.c](../apps/ce-vectors/main.c))
through the board runner. Its 16-case report records per-case status, output
matches, and tick counts for MD5, SHA-1 through SHA-512, SM3, HMAC-SHA256
(including a 131-byte key longer than the hash block size), AES ECB/CBC/CTR,
and a 4,096-byte multi-task AES-256-CBC encrypt, hash, and in-place decrypt
round-trip. Verify INTID 200 completion, output visibility, and clean return
through normal quiesce before testing contention with entropy consumers or
fault recovery.

The owner checks the application call queue before each reservoir refill and
finishes an entire application call before taking another operation. A long
application call or sustained request stream can delay entropy refills. Before
using CE for bulk integrity checks or storage alongside SSH and Wi-Fi, measure
refill latency under that workload. Use the [IRQ check](../checks/ce-irq.c) to
validate a bounded refill policy at chunk boundaries and qualify that bound on
the board if the workload requires it.
