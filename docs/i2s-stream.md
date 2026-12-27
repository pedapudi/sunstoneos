# I2S0 receive stream

The integrated OS links the receive owner in [apps/os/audio.c](../apps/os/audio.c)
and the format planner in [drivers/audio/a733_i2s.c](../drivers/audio/a733_i2s.c).
The shared core-0 owner in [apps/os/dma.c](../apps/os/dma.c) serves I2S0 on DMA0
channel 0 and RAM copies on channel 1. Secure EL3 hands DMA0 to the OS before
EL1 starts. INTID 143 wakes the owner, which checks the channel status and
sleeps until the next notification or active deadline.
[DMA0 handoff](../apps/os/dma-open.c) · [Owner waits](designs/dma-audio-owner-events.md)

## Finite windows and continuous receive

For continuous receive, [borrow periods](i2s.md) from the client ring with
`ss_i2s_capture_read`. Each loan remains valid through a stop request until
the caller releases it. Stop completes only after release and DMA drain.

The OS reserves stream state at startup. `ss_capture_open` validates the
format, allocates a reusable application buffer with 64 bytes of writable
headroom and starts the parent clock and DMA service. The first `ss_capture`
request acquires the I2S0 clock and the PB5, PB6 and PB8 pins, then starts
receive. The owner holds the parent lease across windows and retires the local
clock, pins and channel after each window.

Only the task that opened the window can repeat the open, request samples,
wait for them or close it. After `ss_capture` returns 0, that task can
call `ss_i2s_wait_until(deadline_us)` and repeat the same sequence to
collect the samples. The wait also sees completion that arrived before
the task began waiting.

A request returns pending until the owner has copied enough 4,096-byte periods
to cover `max_frames` and stopped the channel. The reported byte length covers
only the requested frames. At 16 kHz with 16-bit mono samples, 160 frames
hold 10 ms of audio. One period holds 2,048 frames and takes 128 ms
at the nominal rate. For 10 ms periods, use [continuous capture](i2s.md)
with `ss_i2s_capture_start_sized(&format, periods, 320)`.

Repeating a completed sequence returns its result
until a later sequence claims the buffer or `ss_capture_close()` releases
it. Close returns 0 while a request is pending. After a successful close
the same task can open another format, start at sequence 1 or play audio.
[Recorded PCM replay](designs/app-abi.md#replay-recorded-pcm-independently-of-i2s-capture)
has its own reader. Bluetooth HFP supplies PCM through a separate
Classic Bluetooth event interface. [Capture implementation](../apps/os/capture.c)
· [Application ABI](../include/sunstone_app.h) · [HFP interface](bluetooth-hfp.md)

## The owner publishes a period after checking DMA ownership

- **Finite receive.** At end-of-queue the owner disables the I2S DMA request,
  checks FIFO headroom and drains the channel. It invalidates the completed
  buffer and rearms into a different buffer before copying, unless the run is
  ending. The DMA writes to owner memory, and the CPU copies each delivered
  period once to the client.
- **Cyclic receive.** The DMA owner links four DMA receive
  buffers. The owner uses the package counter and descriptor, destination and
  remaining-count readbacks to check that the DMA is clear of the buffer being
  copied. The ready period has a one-period guard against both completion and
  reuse. The owner checks again before publishing the copied bytes. Late
  observations, raw-ring overrun and failed position checks can prevent
  publication. Physical completion and reuse ordering still needs measurement.
- **Client ownership.** The client releases periods in delivery order. If the client ring is full, the
  owner drops the period and the next delivered frame index shows the gap.
  Counter timestamps bracket the software's completion observation. Wire
  timestamps are unavailable.

A successful stop disables the I2S DMA request before draining the DMA
channel. The owner checks idle and pending status before restoring the DMA
descriptor and releasing channel and peripheral ownership. An audio fault
refuses further capture and wakes the waiting caller. A failed drain remains
a quiesce failure. A DMA0 controller fault can also affect the RAM-copy channel.
[Internal stream interface](../apps/os/audio-stream.h)

The [shared owner host check](../checks/dma-audio-owner.py) exercises these
modes and stop paths against modeled DMA, I2S and RTOS boundaries.
[Audio status](status/audio.md) distinguishes the current implementation from
the physical loopback and biased-input results. [Archived stream evidence](evidence/i2s-stream.jsonl)
covers the removed stream wrapper.
