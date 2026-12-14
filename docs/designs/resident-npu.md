# Resident OS NPU application and card assets

Status: **host-tested**; the resident NPU runs from FEL (resident soak, 1797184389530580263-b2e185c4); a card boot of an NPU session has no board run yet (open).

The resident recorded-audio OS can run its existing finite NPU catalogue
application alongside CPU recognition. Every image links the NPU service and admits
the resident lifetime; grant the NPU in the session (`--npu`) and launch a resident contract. The resident profile also accepts
a CPU clock grant in the session. The NPU application runs one selected catalogue
entry for one to eight jobs, publishes its existing result, completes local stop
and suspends. Mimus recognition continues on the CPU. This application does not
accelerate Mimus operations.

The implementation uses the existing NPU startup, interrupt, service and runtime
providers in [npu.c](../../apps/os/npu.c). It adds no resident restart loop or
second asset loader. [The startup contract](../npu-startup.md) describes normal
local stop, retained power ownership and the separate restart consumer.

## Lifetime and thermal ownership

The NPU work deadline is the board deadline minus 10 ms. A resident board
deadline is UINT64_MAX/24 microseconds, so a resident NPU has no end of its own. The board lifetime continues
after that finite application completes. The NPU service has a five-second
health window, which covers the existing request's two-second send and
two-second collection limits. The application reports health before requests
and during OPEN and local-stop waits. Each report checks the absolute work
deadline independently of bootstrap progress. Expiry calls `board_fail`,
retains resources and stops watchdog renewal.

The application publishes completion once. The supervisor exempts its suspended
client only when the published report has `finished=1`, `stopped=1` and
`retained=0`. A retained failure or an unpublished stopped flag cannot provide
that exemption. Existing atomic fault, pending-IRQ and IRQ-stop state must
also continue to prove the NPU stopped. A late IRQ revokes the exemption, and
the unchanged five-second health window then stops watchdog renewal. The
published result remains immutable. After normal CLOSE, the runtime worker can continue its
counter reads and CPU bookkeeping; those operations do not access NPU MMIO
through the closed startup window.

The existing OS thermal owner grants work only while all five channels have
fresh NORMAL readings. Hot or stale readings cause the existing terminal STOP
with at most five seconds to drain; CRITICAL fails the board lifetime. There is
no independent NPU thermal policy or voltage owner. Startup selects the vendor
852 MHz point at 800 mV for supported SID codes `0x12`, `0x04` and `0x05`.
Unsupported bins cannot use this fixed-voltage top-point policy.

Each request keeps its existing deadline sample and adds one resident heartbeat
counter read and atomic store. Each 25 ms OPEN or stopped wait adds one
deadline sample and one heartbeat, at most 40 reports per second while waiting.
The health table adds one eight-byte timestamp and one 16-byte service
descriptor; each supervisor pass checks the published result and existing
atomic stopped, fault and IRQ state, with up to six acquire loads in the
stopped predicate.
This integration adds
no per-inference model hashes, address translations or allocations.

## Card layout and admission

A card slot carries the typed session that a FEL run of the same image would
take. `apps/os/card.py cold-session` makes its cold form (zero epochs, the
target's SID binding) and, for a radio-owner session, the radio asset; the
session's inputs (the graph pack and its vectors) become slot assets at the
addresses the session places them, as `tools/boot-slots.py plan` loads them,
all below the loader's `0x47000000` limit. The NPU pool is not a slot extent:
the OS takes it from the unified memory ledger when it admits the application
([npu.h](../../apps/os/npu.h) `os_npu_pool_prepare`), which holds the session's
inputs on a card entry as on a FEL entry. The session's pool request stays
`0:0`; `card.py` refuses an explicit request below the load limit.

`card.py cold_profile` admits the NPU record beside every other record the
session decode accepts. It refuses the NPU with the Wi-Fi station (the
`NPU|STATION` row of [grants.c](../../apps/os/grants.c)), an NPU owner that is
zero or aliases another provider, and an NPU clock client equal to the board's.
The image's own admission checks the rest on entry, as on a FEL entry.

The record no longer names a command-admission or supervisor identity, or five
digests (admission, clock, power, supervision, DDR); its bytes are reserved and
ignored ([npu-session.h](../../apps/os/npu-session.h)). The identities came from
the standalone NPU composition, where EL3 admitted commands for a separate
supervisor; in the OS the EL1 service and the OS supervisor, both fixed by the
image, play those parts. The digests were copied from a reviewed session, and
admission only tested that they were nonzero; the bundle path bound them to
evidence files whose contents nothing read. The NPU's clock, power and DDR state
are what its startup reads and the owners it takes, below.

The NPU's cold entry is its FEL entry. Nothing on the card path is specific to
the NPU:

- The OS's NPU startup refuses unless the SRAM route, the NPU resets and
  PLL_NPU are as a reset or a local stop left them
  ([a733_npu_startup.c](../../drivers/npu/a733_npu_startup.c)), at every
  entry.
- Stage 2 samples every DMA-capable master, the NPU among them, before it
  reads the card ([admission.c](../../boot/a733/stage2/admission.c)
  `a733_stage2_remote_writers_excluded`; [remote writers](../remote-writers.md)).
  This is the exclusion of remote writers at a cold entry.
- PLL_NPU next to the raised CPU and DRAM PLLs is the same OS code on both
  paths. FEL runs cover it: NPU 852 MHz at 800 mV with CPU-L 1794 MHz,
  CPU-B 2002 MHz and DRAM 2040 MHz (`docs/evidence/npu.jsonl`,
  1794505489803680032-17215a28), and the 150 s resident NPU soak
  (1797184389530580263-b2e185c4).
- A watchdog reset during a card boot returns to FEL through the gate's warm
  path, and the next cold entry is a power-up or a boot-once request, which
  both checks above re-examine. Whether a watchdog reset with NPU jobs in
  flight leaves the SRAM route or the NPU in a state those checks refuse is a
  FEL recovery question ([npu-sram-route.md](npu-sram-route.md)); it is not
  answered here.

## Evidence and limits

Host checks: `checks/card-boot.py` builds cold sessions of the returning NPU
image and of the Bluetooth radio-owner image and checks that `cold_profile`
admits them and refuses each NPU and Bluetooth term above. The 2026-10-26 build
records in [resident-npu.jsonl](../evidence/resident-npu.jsonl) describe an
earlier design that linked the model into the image (`.data.os_npu_assets`)
with a fixed pool; the NPU applications now take the graph pack as session
inputs.

Open work: a card boot of an NPU session on the board (the composition
measurement's step 4 on port 3-3 is the first), and the watchdog-reset question
above.
