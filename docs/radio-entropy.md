# Radio and SSH entropy draw from the CE owner reservoir

The CE device owner ([apps/os/ce.c](../apps/os/ce.c)) keeps a 256-byte TRNG
reservoir and refills it from the engine. Its consumers are the Wi-Fi supplicant
(`os_ce_entropy_bytes` is the supplicant's byte callback), the network task's
secret and TCP words, which [apps/os/board-radio.c](../apps/os/board-radio.c)
draws four bytes at a time into a 16-word queue, and the SSH service. The
interface is declared in [apps/os/os.h](../apps/os/os.h):

| Call | Meaning |
| --- | --- |
| `os_ce_entropy_want(task)` | Registers a consumer task, once per task (two slots). The first call starts the CE owner; the owner notifies each registered task after every refill and on a failure. |
| `os_ce_entropy_ready()` | The engine is up, has not failed and the reservoir holds at least 128 bytes. |
| `os_ce_entropy_failed()` | The engine failed, or its owner could not be served. |
| `os_ce_entropy_bytes(ctx, out, n)` | All or nothing, from any task: copies `n` bytes, shifts the rest down, erases the vacated positions and wakes the owner for a refill. A refusal leaves `out` unchanged. |
| `os_ce_entropy_stats(...)` | The owner's block, interrupt and wake counters. |

A draw runs in a short critical section and never touches the engine. A fault
erases the reservoir and closes admission; later calls refuse. Reservoir capacity does not establish a sustainable
network rate; that depends on the consumers and on the engine's service time.

In images built with SAE, OpenSSL's random generator requests bytes through
the supplicant byte callback only while a supplicant is entered: for its seed
and nonces when it first runs, and again after a fixed number of requests
([details](radio-security.md#openssl-supplies-the-elliptic-curve-arithmetic)).

## Bring-up source scope

The source is for bring-up only, never for production. The engine's health
tests run at the hardware defaults, the TRNG exposes no raw samples and no
startup-completion counter, and no raw-source characterization has been done.
The consumers cannot make the board's entropy physically qualified; a production
source needs the assessment described in [security engines](security-engines.md).
No PRNG or fallback seed exists: when the reservoir is empty a draw is refused
and the caller fails or waits for the owner's notification.
