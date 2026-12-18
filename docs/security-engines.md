# A733 security-engine implementation and qualification

The OS CE owner (`apps/os/ce.c`, interface [include/sunstone_ce.h](../include/sunstone_ce.h))
is the only user of the engine. It keeps a 256-byte bring-up TRNG reservoir for the
radio station and the SSH service ([radio entropy](radio-entropy.md)) and runs
applications' MD5, SHA-1, SHA-224, SHA-256, SHA-384, SHA-512 and SM3 digests, their
HMACs (keys to 1024 bytes) and AES ECB, CBC and CTR calls (`ss_ce_hash`,
`ss_ce_cipher`) between the reservoir's refills. Every compression and block
transform runs on the engine; software adds only the padding, the HMAC key
blocks and the CTR counter. No CE operation is physically qualified: no known
answer, completion or physical output has been recorded from the board. Host
results of the earlier layered driver stay in
[the evidence file](evidence/security-engines.jsonl).

## The silicon inventory includes unfinished hardware functions

The [source manifest](../drivers/crypto/security-sources.json) pins URLs, revisions,
SHA-256 hashes and licenses. Cache paths are relative to
`~/.cache/sunstoneos/sources/`. The A733 datasheet section 3.11 establishes
applicability; user-manual section 19 specifies CE descriptors and controls.
Linux's `CONFIG_ARCH_SUN60IW2` selects CE v5. Linux executes none of the native
code. Adapted CE definitions retain their original license notices.

| Hardware function | Native support and remaining evidence |
| --- | --- |
| MD5, SHA-1/224/256/384/512, SM3 | Implemented in `apps/os/ce.c` with software padding and engine compression. All require physical known answers, visibility and completion evidence. The pinned Linux caller implements MD5 and SHA; SM3 has a selector but no registered caller in that source. |
| HMAC | `ss_ce_hash` composes HMAC over each supported engine hash. Hardware HMAC selector support is documented for SHA-1 and SHA-256 but is not used by this service. |
| AES | ECB, CBC and CTR use native CE modes at 128/192/256 bits. GCM is not offered; native CE GCM remains missing. CTS, OFB, CFB, CBC-MAC, OCB, XTS and the other CTR widths remain missing. |
| DES, 3DES, SM4, RC4 | The datasheet lists these blocks. Native operations remain missing. Their presence is independent of an application's algorithm choices. |
| Public-key engine | RSA to 4096 bits, ECC to 521 bits and SM2 are applicable. User-manual sections 19.1.4.16–17 describe microcode operations and operand ordering. Native operations remain missing. |
| Conditioned TRNG | The reservoir reads the non-secure bank at the hardware's default health settings. Raw-source assessment, startup completion, physical output and recovery remain unqualified. |
| PRNG and DRBG | The manual describes PRNG and deterministic-generator state operations. Native coverage remains missing; neither substitutes for entropy-source assessment. |
| Hardware keys and key ladders | HUK, SSK, RSSK and internal-key selectors exist; the secure bank has key-ladder controls. Native access and applicable operations remain missing. Existing tasks select caller-supplied keys only. |
| SID and one-time storage | The datasheet describes 4 Kbits of eFuse with protection and SRAM shadows. The board identity path reads four chip-ID words. It establishes no key access, provisioning or mutable secure-storage service. |

No populated eMMC, UFS or designated scratch NVMe exists. Secure storage over
such media cannot be qualified here. A microSD-backed service would require
the storage owner's partition confinement, backup and write authorization.
Reading identity does not authorize eFuse programming or changing protection.

## Raw entropy access remains a reference gap

The CE TRNG descriptor exports SHA-256-conditioned output. The documented
health registers expose cutoffs and enables, with no raw-sample export or
startup-completion counter. The inspected CE v5 path does not supply either
mechanism. These are limits of the inspected references, rather than proof
that no undocumented mechanism exists.

The cached Linux tree also contains a separate `sunxi-trng` driver with jitter
configuration and counter registers. It matches `allwinner,sunxi-trng`;
the selected A733 DTS node instead matches `allwinner,sunxi-ce` and supplies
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
400 MHz on first use and takes completion on INTID 200; the secure interrupt and
the secure bank stay untouched. The change adds no operating point or voltage
transition.

The reference stop helper is unsupported. Neither task success nor zero status
proves that predecessor DMA has drained, so the owner resets and gates the block
after a fault and refuses later calls until the next boot. Before a board run
qualifies an operation, the coordinator must establish prior CE writers,
exclusion of future secure/nonsecure clients, secure-bank access, reachable
private memory and stable clock ownership.
The [remote-writer audit](remote-writers.md) retains this separate CE requirement.
