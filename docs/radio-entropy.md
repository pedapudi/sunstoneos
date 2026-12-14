# Radio consumers draw copied bytes from the actual CE entropy service

The radio entropy adapter connects asynchronous A733 crypto-engine requests to
the synchronous random-byte callbacks used by WPA2 and the network task. One
radio task refills a fixed reservoir. That task, and one optional second
consumer task, consume copied bytes without calling the hardware. Independent source review, the focused
sanitizer composition and native compilation passed. Physical entropy remains
unqualified.

The adapter is defined in [a733_radio_entropy.h](../include/a733_radio_entropy.h)
and implemented in [a733_radio_entropy.c](../drivers/net/a733_radio_entropy.c).
It borrows an initialized [CE entropy client](entropy.md), its actual shared
engine and the existing common pool mutex. It creates no allocator, CE owner,
clock token or mutex. Other CE clients must use the same engine and mutex.
The dedicated entropy client cannot have another request owner.

## The association stage's bring-up source is not this adapter

The association stage (`--radio-stage-limit 5`) does not construct this adapter. It passes the supplicant a callback that
draws from the CE owner's unqualified reservoir (`apps/os/ce.c`) (see [entropy](entropy.md)). That is for bring-up on the board
only, never for production: nothing in the stage qualifies the source, and the profile must declare the entropy
unqualified before the stage runs. The qualification requirement below applies to every production use.

## Physical qualification remains an independent prerequisite

Construction requires an external qualification callback bound to the actual
CE engine and an immutable qualification record. That authority must establish
raw-source characterization and successful startup testing for the current
health-test enable epoch. It must also cover the engine's retained lifetime.
Neither programmed health thresholds nor a count of conditioned output requests
establishes those facts. This adapter supplies no successful production callback.

The qualification context, CE callback backing, task identities, source client,
pool and engine remain allocated throughout the image lifetime. All consumers
preserve the exact retained CE token. Reset, token release and profile replacement
require a separate recovery protocol and invalidate this adapter's assumptions.
No configuration field can make the current board entropy physically qualified.

## Only the recorded owner advances CE work

Call the constructor during serialized boot before scheduling. The owner task
calls `a733_radio_entropy_poll` before its normal radio iteration. Each call
takes the existing pool mutex without waiting and advances at most one actual
CE request or poll. The adapter requests 256 bytes at a time and preserves one
absolute refill deadline across CE-client contention and partial completion.
Pool-mutex contention before the first admitted refill remains pending.

A completed refill enters private staging. The owner checks the deadline and
actual clock token before publishing it into a 512-byte reservoir. Contention
at this final token check preserves staging and retries metadata; it does not
repeat a completed hardware task. The short reservoir lock never spans a CE
call, mutex operation or callback. The owner stops requesting bytes when less
than a complete refill fits.

The constructor binds the actual initialized counter used by the CE clock
registry. Once a refill has a deadline, owner polling observes that counter
before attempting the pool mutex. Expiry therefore closes copied-byte admission
even when another pool consumer prevents CE access. Partial source staging is
erased when the owner can obtain the mutex and complete metadata retention.

The application must prefill before starting WPA2 or the network stack, then
poll often enough for its admitted workload. No new radio-station call is wired
by this component alone. Full native association still requires concrete boot
admission, firmware artifacts, SoC identity and an application coordinator.

## Synchronous consumers cannot block or access CE

The byte callback matches the supplicant interface and the word callback the
network task's (`random32` in `aic8800_network_config`). The sequence callback
derives a TCP initial sequence number; no product image uses it. Every callback
accepts only the recorded owner or the configuration's `consumer` task, which
may be absent. No caller-supplied task ID grants access.

Each successful call copies 1–256 fresh bytes and erases the consumed reservoir
positions. A sequence request consumes a fresh independent 32-bit word; endpoint
addresses do not seed a deterministic generator. No PRNG or fallback seed is
provided. A refusal leaves the caller's entire output unchanged.

A consumer that finds the reservoir lock held retries the lock a fixed 256
times. Every holder keeps it only for one copy of at most 256 bytes or for an
erase after a fault. The word and sequence callbacks return three results:
1 after copying bytes, 0 for a temporary refusal (too few bytes or a lock still
held after the retries), and -1 for a fault or an invalid caller. The byte
callback returns 1 or 0; the supplicant treats every refusal as a failure.

In images built with SAE, OpenSSL's random generator requests bytes through
the supplicant byte callback only while a supplicant is entered: for its seed
and nonces when it first runs, and again after a fixed number of requests
([details](radio-security.md#openssl-supplies-the-elliptic-curve-arithmetic)).

The network task draws four words, its 16-byte secret, once when it is
activated, and any refusal refuses the activation. The sequence callback cannot
report failure to its caller, so supplicant byte requests and ordinary word
requests leave the last 16 reservoir bytes for it. A supplicant
request that would reach into those bytes is refused, as during exhaustion.
Those bytes cover four connection attempts between refills. Reservoir capacity
does not establish a sustainable network rate or scheduling bound; that depends
on actual consumers and CE service time.

## Faults preserve resources and discard private copies

The consumer checks the adapter's and the CE engine's atomic fault flags, the
counter's, and the CE's own clock token before copying bytes. A CE fault
releases the CE's clock claims and leaves the registry healthy, so another CE
client's failure is seen through the token, not through the registry.
An observed fault closes admission and erases reservoir contents. Owner polling
also checks CE binding, request results, deadlines and final token authority.
Failure erases adapter staging, retains the actual CE engine and invokes the
entropy client's retained path to erase partial conditioned bytes. Pending
retention retries metadata only. The device-owned page is never cleared or
released while DMA access may remain possible.

Completed consumer calls cannot be revoked. Concurrent fault and
consumer calls are ordered at the short reservoir admission check. A later
fault cannot authorize another consumption. The current cooperative mappings
do not protect private state from arbitrary privileged corruption.

## Validation scope

The adapter has no retained host check. A sanitizer run of fixtures that
composed the actual entropy service, CE engine, controller, clock registry
and pool covered refill and circular-buffer consumption, copied and wrong-task
refusal, output aliases, exhaustion, mutex contention, final-token contention,
late authority loss, deadline retention, the sequence reserve and concurrent
publication. The fixtures and the run are described in
[the evidence file](evidence/radio-entropy.jsonl). Execution does not establish
random-source quality, physical CE behavior, native radio application
execution, or physical network operation.
