# Native USB diagnostics on A733

The FreeRTOS runtime provides a tested USB 2 high-speed device channel on the
attached board's recovery port. It accepts status, echo, log, and recovery
commands. The driver transfers data through programmed I/O and runs in one
FreeRTOS task. The [mimus runtime](mimus-usb.md) extends this channel with asset
uploads and repeated transcription. USB host operation, hardware interrupt delivery, DMA, USB 3,
Type-C role changes, and complete USB qualification remain outstanding.

## Controller and runtime

USB0 uses the sunxi MUSB controller at `0x04100000`. The driver adapts TinyUSB's
sunxi device-controller implementation through the patches in `patches/`.
[Source identities](../sources.lock.json) pin the downloaded implementation.
The AArch64 adaptation uses 32-bit register accesses, A733 clock/reset controls,
and polling from the USB task. Local corrections handle control-transfer
completion coalesced with a subsequent setup packet and arm zero-length IN
packets after responses ending on a packet boundary.

Initialization removes the soft connection, resets the device controller,
enables its gate, and configures the PHY. It inherits parent reference and
interconnect clocks from ROM. Cold initialization and PHY calibration remain
unqualified. This channel uses USB0; the separate DWC3 controller at
`0x06a00000` requires another driver.

The runtime enters nonsecure EL1 through the [EL3 monitor](a733-kernel.md).
The USB task renews the two-second secure recovery timer through SMC
operation `0x734` once per 1 ms tick, before each service burst. A stalled
task stops renewing that deadline.

Each tick runs one service burst and then yields for one tick. A pass of the
burst polls the controller, runs TinyUSB and services the protocol. The burst
repeats passes while a pass handles controller events or moves bytes through
either vendor FIFO. After the last such progress it continues for 125 µs, one
high-speed microframe, so the host can collect a written packet or send the
next one. A burst ends after 200 µs of counter time or 64 passes. An idle
host, or a host that abandons a response, therefore costs one pass per tick,
while an active transfer moves several 512-byte packets per tick. The
sustained transfer rate has not been measured on the board. Boot mode 2
also imposes an eight-second application deadline, so a failed host check
returns independently to ROM. Boot mode 3 implements a resident loop without
that application deadline; it has no physical qualification yet. The mimus
application selects mode 4, whose [host lease and task deadlines](mimus-usb.md#task-ownership-and-recovery)
bound its active session.

The ROM and RAM runtime share USB ID `1f3a:efe8` during development. The native
service has product string `sunstoneos RAM diagnostics` and device revision
`0100`; the verified ROM has revision `02b3`. FEL loaders check the revision
before sending recovery requests. A release USB identity remains unresolved.
The existing session access rule covers both services on the verified port.

## Application protocol

The host sends requests to bulk OUT endpoint `0x02` and reads responses from
bulk IN endpoint `0x81`. High-speed packets carry up to 512 bytes. Full-speed
64-byte descriptors are implemented but have not been physically tested.
Only one request may be outstanding.

Each message starts with four little-endian 32-bit words: magic `0x53534f53`,
sequence, command, and payload length. Payloads contain at most 2,048 bytes.
A response preserves the sequence and sets bit 31 of the command. An unknown
command receives command `0xffffffff` with an empty payload.

| Command | Value | Response payload |
| --- | --- | --- |
| Status | 1 | Five little-endian 64-bit values: tick count, CurrentEL, command count, TinyUSB speed, hardware counter |
| Echo | 2 | The request payload |
| Log | 3 | Up to 2,048 bytes of the runtime log, starting at the byte offset given by an optional 4-byte little-endian payload; an offset at or beyond the log end returns no bytes |
| Recover | 4 | Empty acknowledgment, followed by disconnect and ROM return |

Application commands `0x10` through `0x15` add [asset loading and transcription](mimus-usb.md#application-commands).

A header with the wrong magic or a payload length above 2,048 bytes cannot
delimit its body. The device discards every byte queued in the receive FIFO
and replies with the received sequence, command `0xfffffffe` and an empty
payload. It does not return to ROM. Bytes of the same request that arrive
later are parsed as new headers. Most of them are rejected in the same way,
but a well-formed frame inside the discarded body, such as one embedded in an
echo payload, is dispatched like any other request, including Recover and the
application commands. The host therefore sends the reset request described
below and drains the IN endpoint before it relies on the channel again.

The host resynchronizes with a vendor control request: request type `0x40`
(host to device, vendor, device recipient), request `0x01`, value 0, index 0
and no data stage.
The device discards a partial request and any unsent response, clears both
vendor FIFOs and cancels a pending recovery command. A packet the controller
has already loaded can still reach the host, so the host reads the IN
endpoint until a short timeout before it sends the next request. A bus reset
clears the same state. The device stalls every other control request that
reaches the vendor driver. These include request `0x01` addressed to the
interface (request type `0x41`) and the class request `0x20`, which TinyUSB
forwards to the vendor driver of interface 0.

This is a development protocol. Rejection and the reset request are checked
only in a host model. Physical resynchronization and concurrent clients need
qualification before use as a general application transport.

## Build and check

Configure the compiler and FreeRTOS dependency as described in [build.md](build.md).
Then add the pinned USB source and build only the affected target:

```sh
set -e
cache="$HOME/.cache/sunstoneos"
tinyusb=$(python3 tools/fetch-sources.py tinyusb)
cmake -S . -B "$cache/build/qemu-virt" -DTINYUSB_DIR="$tinyusb"
cmake --build "$cache/build/qemu-virt" --target a733-usb-runtime -j 8
llvm-objcopy -O binary "$cache/build/qemu-virt/a733-usb-runtime.elf" \
  "$cache/build/qemu-virt/a733-usb-runtime.bin"
python3 -m venv "$cache/venv"
"$cache/venv/bin/pip" install -r checks/host-requirements.txt
```

The board must already have initialized DDR and a successful physical kernel
result. The check verifies ROM identity and upload contents, holds the shared
board lock, and requires [automatic reconnect access](../tools/README.md).
Run it when changed inputs require physical validation:

```sh
"$cache/venv/bin/python" tools/usb-diagnostic.py \
  --fel "$cache/build/sunxi-a733/sunxi-fel"
```

The check stops at the first failed request. It does not retry connections or
reset the board after a failure. Inspect host USB metadata to establish that
ROM returned independently before using `tools/read-returned-result.py` to
retrieve retained diagnostics. Pass the failed run's evidence directory
and the same `--fel` executable. That reader refuses an active native service.

The host model in `checks/usb-diagnostic-protocol/check.py` compiles the
actual `drivers/usb/diagnostic.c` for AArch64 and runs it under Unicorn with
a modeled TinyUSB vendor stream, controller and host. It covers status, a
2,048-byte echo serviced within one tick, log reads at several offsets, both
rejected header forms, recovery from a truncated request and from an
abandoned response through the reset request, and one recovery-timer renewal
per tick. It models no controller registers.
The reset request stalls for standard, class, vendor-interface,
vendor-endpoint, reserved and IN request types without resetting the channel,
and request type `0x40` resets it once; zero-length IN submission arms the
transmit register. Neither has a retained check (see
[the evidence file](evidence/usb-service.jsonl)). The separate
`a733-monitor-model` target checks recovery-timer renewal and subsequent expiry
in QEMU. Reuse this evidence while the relevant inputs remain unchanged.

## Physical evidence and limits

On 2026-10-15, the board enumerated at high speed and passed status, log,
and echo requests with payload lengths 0, 496, 497, and 2,048 bytes.
The 16-byte header makes the middle cases end at and cross a 512-byte packet
boundary. Status remained available after a 2.1-second host wait, confirming
that the task renewed its initial recovery deadline. The recovery command
returned successfully to FEL, with automatic access to the recreated USB node.

The successful raw image contains 40,124 bytes. Its SHA-256 is
`545a8ce03bc908689c2488eddf34a048d187897eeaa4bd4b2dfb5464eaa14816`.
ELF sections contain 39,912 bytes of text/read-only data, 201 bytes of initialized
data, and 85,184 bytes of reserved RAM. Diagnostics reserve another 20 KiB at
`0x42000000`, including a bounded USB event trace.

Raw evidence is in `~/.cache/sunstoneos/evidence/usb-20261015-234013`.
It includes transactions, input hashes, upload readback, and the returned result.
The result reports stage 5 and status 0. The compiled-driver result is recorded
in `usb-zlp.json`; monitor renewal evidence is in `monitor-renewal.json` under
the same evidence root. Earlier failed runs returned automatically and
retain traces that distinguish control-transfer and zero-length-packet defects.

The host script now preserves the previous diagnostic header while waiting for
the USB cooldown and checks the returned ROM revision explicitly. These host
sequencing changes followed the successful run and received source and
syntax checks; they did not change the firmware image. No repeat of the physical
run was needed for those changes.

This result establishes one bounded diagnostic run from a ROM-initialized
board. It does not establish sustained throughput, long-duration stability,
full-speed operation, suspend/resume, other USB classes, or arbitrary fault
recovery. Those checks remain part of the USB qualification issue.

## Native application USB0 service

The OS owns USB0 through the board providers and
exposes a vendor result channel on the same endpoints. Most applications
derived from the board image include the shared header
`apps/os/usb0_service.h`.
It supplies their device, configuration, qualifier and string descriptors
from a per-image identity: product ID, device revision and product, serial and
interface strings. It also supplies the TinyUSB platform hooks, the provider
startup and the service loop. Each application keeps its own failure policy,
exchange and transmit accounting.

Each image has a build ID: a SHA-256 digest of its listed source, header and
patch inputs, which evidence and fixture records use to name the binary. A
change to the shared header must change the build ID of every image that
compiles it, so only images whose build identity hashes every `apps/os/*.h`
file may include it. The board image and the images that inherit its board
inputs qualify, as do the board, storage-read and eMMC single-core images.
The images that use the header are the board image and the ADC, SPI, UART,
PCIe, PCIe test, monitor, storage read, JPEG decode and encode, H.264 decode
and encode, G2D, ISP0, deinterlace, Bluetooth and mimus board images.
The HEVC and DisplayPort images inherit the board inputs but replace
`apps/os/usb0.c` and do not compile the header. DisplayPort keeps its own
copy of the service loop in `apps/displayport/output.c`, which services one
pass per tick.

The camera, I2S, GPU render, GPU display, HDMI audio, accelerator, NPU
runtime, NPU large-graph and DSI scanout images do not hash `apps/os/*.h`.
Neither do the PWM, RTC, thermal and crypto single-core images, which compile
the same USB source files as their multicore images. All of these application
USB sources therefore keep their own copies of the descriptors, hooks and
service loop. Those loops service one pass per tick, or eight passes per tick
in the GPU display, HDMI audio, NPU large-graph and accelerator owners. Moving
them to the shared header first requires adding the header to the build
identity inputs of every image that compiles them.

The shared loop uses the same burst rules as the diagnostics runtime, with one
more progress condition: a pass that arms the IN endpoint counts as progress.
A response of 512 bytes or less that the same pass writes and flushes leaves
the TX FIFO level unchanged, so without this condition its completion would
wait for the next tick. The loop also rechecks application liveness and
provider health on every pass. The board image's failure path parks only
USB0. An image that reuses the board's USB0 source can add its own revocation
by defining `BOARD_USB0_STOP()`; the mimus board image uses it to fail the
board and revoke Type-C.

In a model of the actual service loop with a modeled vendor stream, controller
and host and a 20 µs host turnaround, a 64 KiB response moves in 13 ticks, a
1,160-byte board frame within one tick and a 2,064-byte request within two
ticks. A 256-byte response completes within one tick, and takes two ticks if
armed-endpoint progress is not counted. A one-pass loop needs one tick per
packet: 128 ticks for the 64 KiB response. Idle and abandoned hosts cost one pass
per tick and no burst exceeds its budget. The shared descriptors of two linked
images match the per-application copies they replaced. These models have no
retained check; they are recorded in [the evidence file](evidence/usb-service.jsonl).

## The OS host channel and console

Every OS image answers on USB0, a core service that starts at boot
(`apps/os/main.c`). It enumerates
as `1f3a:efe8`, like the boot ROM, because the host's access rule grants only
those IDs; `tools/usb-access.py discover()` tells the two apart by device
revision: `02b3` is the ROM's FEL service and `0100` the OS.

Requests are the 16-byte `ss_host_request` and replies the 64-byte
`ss_host_frame` header with its payload (`include/sunstone_host.h`).
Operations below `0x80`, other than the OS reports 5 to 8, belong to the
application (`ss_host_recv`, `ss_host_send`); the OS owns `0x80` and up. The OS
replies from its own frame, so an application reply in flight never shares a
buffer with an OS reply. A request the OS cannot serve, malformed, unknown, or
arriving while an earlier application request is pending, gets a frame with
state `SS_HOST_REFUSED` (2) and the reason as text, and the OS drops the rest
of the OUT stream; the OS keeps running. Only broken invariants of the
OS itself still stop it.

Operation `0x81` (`SS_HOST_CONSOLE_OP`) runs one shell command line on the
OS's own command table (`apps/os/ssh-info.c`), through the shell's local
channel (`ssh_local_*` in `network/ssh/ssh.h`, `network/ssh/ssh_session.c`).
Every OS image links the shell, the table and the console, with no radio and
no network; the SSH service, when an image links it, is the shell's second
transport and serves the same table. The shell's file commands, redirection
and line editor come with the SSH service. The commands run on a console task
at EL1 on the service core at priority 2, never on the USB0 owner, with the
stack bound the stack tool proves for its entry. A request with
`SS_HOST_CONSOLE_RUN` carries the line's length in `argument`, and the line
follows; replies carry output pages of at most `count` bytes, state 0 while
the command runs and state 1 with the exit status in `total` at its end; a
request without the flag asks for the next page. The host waits at most
`SS_HOST_CONSOLE_WAIT_MS` (1 s) for a frame and then asks again with the same
request, so a running command whose host has not asked for one wait and one
transfer (2 s) has lost its host and ends with status 124. A streaming command
therefore runs as long as its host keeps reading, and the host's own deadline
ends it with a channel reset. `log -f`, whose follower belongs to the SSH
service, refuses on the console.

The host resets the channel with vendor request `0x01` (type `0x40`, value,
index and length 0). The reset, a bus reset with its new configuration and a
disconnect all drop the request being read, any reply in flight, the
console's command and both FIFOs. An application request that the
application already holds is abandoned: its reply is dropped when it comes. A
packet the controller already held still completes after the reset; the
OS ignores that completion and the host drains it.

`tools/sunstone.py usb [--port P] run "COMMAND"` runs one line through the
board lock (`tools/usb0_console.py`); a board run's `--usb0-run` does the same
inside its lock once the OS device appears. `log` lists the boot milestones as
lines `EVENT ticks=N`, where N is CNTPCT_EL0 (24 MHz, zero at reset) at the
event: `stage-2 handoff`, `application main`, `card mounted`, `Wi-Fi link up`,
`address leased` and `SSH listening`. A serving link that ends logs `Wi-Fi link
lost` with the access point's IEEE 802.11 reason code, or `stalled` or `packet
loss` when this side gave it up. EL1 readiness is the boot prefix's
`OS services ready` record, dated by the record's own `ticks=`.
