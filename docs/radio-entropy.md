# Radio and SSH entropy from the Crypto Engine reservoir

The Crypto Engine (CE) device owner ([apps/os/ce.c](../apps/os/ce.c)) runs on core 0, drives the A733 non-secure CE bank (`0x04603000`) at 400 MHz (`PLL_PERI0_400M`) using GIC INTID 200, and maintains a 256-byte TRNG (True Random Number Generator) reservoir refilled in 32-byte blocks (about 4 ms per block on hardware). It never touches the secure bank (`0x04603800`) or INTID 201. Its consumers are the Wi-Fi supplicant (`os_ce_entropy_bytes` supplies the supplicant callback), the network task's 16-word secret ring in [apps/os/board-radio.c](../apps/os/board-radio.c), and the SSH service.

The interface is declared in [apps/os/os.h](../apps/os/os.h).

| Call | Behavior |
| --- | --- |
| `os_ce_entropy_want(task)` | Registers a consumer task (up to two slots, idempotent per task). The first call starts CE bring-up. The owner notifies every registered task after each refill and on failure |
| `os_ce_entropy_ready()` | Returns `1` when CE is up, has not failed, and the reservoir holds at least 128 bytes |
| `os_ce_entropy_failed()` | Returns `1` when CE faulted or its owner could not be served |
| `os_ce_entropy_bytes(ctx, out, n)` | Atomic draw callable from any task. Copies `n` bytes, shifts remaining bytes down, wipes vacated storage, and wakes the owner to refill. Returns `0` with `out` unchanged on refusal |
| `os_ce_entropy_stats(...)` | Reads completed block, interrupt, and wait-wake counters |

Draws run inside a short kernel critical section without touching CE hardware. On fault, the owner resets and gates CE, wipes and cleans the reservoir to DRAM, closes admission, and wakes all waiters. Sustainable draw rate depends on consumer demand and hardware block time.

In builds with WPA3 SAE, OpenSSL's random generator calls the supplicant's byte callback strictly during an entered supplicant call for its initial seed, nonces, and periodic reseeds ([radio-security.md](radio-security.md#openssl-supplies-the-elliptic-curve-arithmetic)).

## Unqualified bring-up scope

This entropy source is for bring-up only and is unqualified for production security. CE runs with `CE_LPC` bit 1 (double-entropy source) and hardware-default health tests, exposes neither raw noise samples nor a startup-completion counter, and lacks raw-source characterization. Production qualification requires the assessment in [security engines](security-engines.md). No PRNG or deterministic fallback exists. When the reservoir is empty, draws fail cleanly so callers wait for refill or abort.
