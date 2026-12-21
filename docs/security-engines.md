# A733 security-engine implementation and qualification

The integrated OS links the Crypto Engine (CE) owner and descriptor builders
in its core image. The owner runs on the service core, CPU0, and serializes
application digest, HMAC and AES calls with refills of the 256-byte entropy
reservoir. The Wi-Fi station, network setup and SSH use reservoir bytes for
bring-up. SSH and Wi-Fi protocol cryptography run in their own software
paths. [OS build](../cmake/sunstone-os-core.cmake),
[CE owner](../apps/os/ce.c), [radio and SSH entropy](radio-entropy.md)

Applications call `ss_ce_hash` and `ss_ce_cipher` from task context. The
caller sleeps until the owner completes or refuses the request. Keep the
buffers valid for the call and use the outputs only on success. In-place
cipher operation is supported. AES accepts input in whole blocks and updates
the caller's CBC IV or CTR counter on success. These AES modes supply
block cipher primitives. Protocols that require authenticated encryption
should use an established authenticated-encryption interface.
[Public CE API](../include/sunstone_ce.h)

The owner stages requests and results in one private 4 KiB DMA page and
checks the mapping before use. The engine runs the hash compression and AES
transforms. The CPU handles hash padding, HMAC composition and cipher
continuation. The IRQ handler wakes the owner, which checks completion and
hardware status before reading the results. An engine fault closes admission,
attempts to contain the engine and erases the reservoir. A later call refuses
until reboot. Normal quiesce retires the IRQ, gates the engine and releases
its resources. [CE owner](../apps/os/ce.c)

The [application service check](../checks/ce-app-service.c) runs the current
owner with a modeled engine. The [IRQ check](../checks/ce-irq.c) runs the owner
under host FreeRTOS with modeled MMIO and completion interrupts. These
fixtures cover call behavior and scheduling. Engine output and DMA visibility
still require the board. The [security engine records](evidence/security-engines.jsonl)
describe host checks of earlier driver code. A returning [radio run on
port 3-1](evidence/radio.jsonl) records 13 TRNG refill completions on INTID 200
with the earlier owner. Physical known answers for the application API and
returning execution of the current owner remain open.

## The silicon inventory includes unfinished hardware functions

The [source manifest](../drivers/crypto/security-sources.json) pins URLs, revisions,
SHA-256 hashes and licenses. Cache paths are relative to
`~/.cache/sunstoneos/sources/`. The A733 datasheet section 3.11 establishes
applicability. User-manual section 19 specifies CE descriptors and controls.
Linux's `CONFIG_ARCH_SUN60IW2` selects CE v5. Linux executes none of the native
code. Adapted CE definitions retain their original license notices.

| Hardware function | Native support and remaining evidence |
| --- | --- |
| MD5, SHA-1/224/256/384/512, SM3 | Implemented in `apps/os/ce.c` with software padding and engine compression. All require physical known answers, visibility and completion evidence. The pinned Linux caller implements MD5 and SHA. SM3 has a selector and lacks a registered caller in that source. |
| HMAC | `ss_ce_hash` composes HMAC over each supported engine hash. The manual documents separate hardware HMAC selectors for SHA-1 and SHA-256. |
| AES | ECB, CBC and CTR use native CE modes at 128/192/256 bits. Native CE GCM remains missing. CTS, OFB, CFB, CBC-MAC, OCB, XTS and the other CTR widths remain missing. |
| DES, 3DES, SM4, RC4 | The datasheet lists these blocks. Native operations remain missing. Their presence is independent of an application's algorithm choices. |
| Public-key engine | RSA to 4096 bits, ECC to 521 bits and SM2 are applicable. User-manual sections 19.1.4.16–17 describe microcode operations and operand ordering. Native operations remain missing. |
| Conditioned TRNG | The reservoir reads conditioned output from the non-secure bank using the hardware health defaults. The current owner enables the double-entropy source. Raw-source assessment, startup health and current-owner physical execution remain unqualified. |
| PRNG and DRBG | The manual describes PRNG and deterministic-generator state operations. The CE owner does not expose these operations. |
| Hardware keys and key ladders | HUK, SSK, RSSK and internal-key selectors exist. The secure bank has key-ladder controls. Native access and applicable operations remain missing. Existing tasks select caller-supplied keys only. |
| SID and one-time storage | The datasheet describes 4 Kbits of eFuse with protection and SRAM shadows. The board identity path reads four chip-ID words. Key access, eFuse writes and mutable secure storage remain open. |

No populated eMMC, UFS or designated scratch NVMe exists. Secure storage over
such media cannot be qualified here. A microSD-backed service would require
the storage owner's partition confinement, backup and write authorization.
Reading identity does not authorize eFuse programming or changing protection.

## Raw entropy access remains a reference gap

The CE TRNG descriptor exports SHA-256-conditioned output. The documented
health registers expose cutoffs and enables, with no raw-sample export or
startup-completion counter. The inspected CE v5 path does not supply either
mechanism. The limits apply to the inspected references.

The cached Linux tree also contains a separate `sunxi-trng` driver with jitter
configuration and counter registers. It matches `allwinner,sunxi-trng`.
The selected A733 DTS node matches `allwinner,sunxi-ce` and supplies
the two CE apertures. Those layouts cannot be interchanged. No A733 route
from that separate driver to raw CE samples was established, so no register
probe or sampling image follows from it.

The vendor secure-key adapter calls trusted-firmware functions and supplies
weak stubs that fail when the service is absent. That source does not establish
an installed secure-key or entropy SMC service. Enabling an entropy consumer
still requires a documented raw path, source assessment and successful startup
tests for the current enable epoch. Conditioned-output statistics or discarded
request counts establish none of those requirements.

## Physical qualification is open

The reference CE node requests 400 MHz from PERI0-400 and routes nonsecure
and secure interrupts to INTIDs 200 and 201. The OS owner enables the engine at
400 MHz on first use and takes completion on INTID 200. Secure INTID 201
remains masked.
The reference stop helper is unsupported. An idle-looking status alone gives
insufficient evidence that inherited DMA has drained. The owner cycles reset
and gates at bring-up and attempts reset and gating on a fault. Physical
qualification requires evidence that the boot chain excludes competing
secure and non-secure clients, that reset covers inherited work, and that
the engine has stable clock ownership and reaches its private DMA page.
The native image uses the non-secure aperture and leaves the secure bank
untouched. [Remote-writer audit](remote-writers.md)

Once ownership and memory are established, run the existing `ce-vectors`
application through the board runner. Its report carries per-case call status
and match results for digest, HMAC and AES vectors, including operations that
span multiple engine tasks. Check INTID 200 completion, output visibility
and return through normal quiesce before extending the scope to contention
with entropy consumers or recovery after a failed operation.
[Vector application](../apps/ce-vectors/main.c)

The owner checks the application queue before each refill and finishes each
application call before taking another operation. A long call or a sustained
queue can delay entropy consumers. Before relying on CE for bulk integrity
checks or storage alongside SSH and Wi-Fi, measure refill wait under that
load. Use the existing contention fixture to check a bounded refill policy
at request boundaries, and qualify it on the board if the workload needs
that bound. [CE owner loop](../apps/os/ce.c), [IRQ fixture](../checks/ce-irq.c)
