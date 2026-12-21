# Native USB0 device service and diagnostics on A733

TYPEC16 carries board power and the USB0 device link on the Orange Pi Zero
3W. Its fixed sink wiring supports the boot ROM's FEL recovery link and
SunstoneOS's vendor bulk channel. The OS uses the channel for application
requests, result reads and its shell console. The standalone diagnostic
image uses its own request format. TYPEC24 is the separate
[USB host and DisplayPort connector](status/usb.md#host-and-type-c).

## Controller and runtime

The standalone `a733-usb-runtime` image uses the sunxi MUSB controller at
`0x04100000`. The driver adapts TinyUSB's
sunxi device-controller implementation through the patches in `patches/`.
[Source identities](../sources.lock.json) pin the downloaded implementation.
The AArch64 adaptation uses A733 clock and reset controls and polls the
controller from the USB task. Local corrections handle control-transfer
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

The standalone host client is `tools/usb-diagnostic.py`. Its wire protocol
applies to this image. Board access and a new physical run require an
admitted [board queue entry](board-runner.md).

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

The retained diagnostic run is `usb-20261015-234013`. It covers a bounded
high-speed exchange from an already initialized board using PIO. Sustained
throughput, full-speed device operation, suspend/resume and physical protocol
resynchronization remain open.

## Native application USB0 service

The A733 OS starts USB0 in every boot. Its native provider claims the USB0
platform, verifies upstream power and clocks, and resets the local block
before initializing the device controller and PHY. A FEL start can find
the ROM's PIO device active. A card start can find the block cold. Both
enter the same [platform startup](usb-platform.md). The OS then uses the
patched TinyUSB MUSB driver in PIO mode. See
[`apps/os/usb0.c`](../apps/os/usb0.c) and
[`apps/os/usb0_service.h`](../apps/os/usb0_service.h).

On core 0, the INTID 188 handler masks the level interrupt and notifies the
USB0 task. The task runs TinyUSB, clears controller status and rearms the
line after a pass finds no work. Application replies also notify the task.
The start-of-frame interrupt stays off when unused. Active servicing stops
after 200 µs or 64 passes. A pass that arms an IN packet counts as progress
even if it leaves the FIFO level unchanged. After a budget-limited burst
with work still moving, the task sleeps until 1 ms after the burst began so
other owners on core 0 can run.

The [USB0 wait check](../checks/usb0-wait.py) models the controller level
and distributor and exercises the current wait and service loop. It checks
an idle host with zero timeout wakes and a reply leaving within 200 µs of
the application's modeled answer. These are software results. The separate
[burst model](evidence/usb-service.jsonl) measures modeled packet movement
with a specified host turnaround.

On a requested halt, the OS keeps USB0 available for the next command. On
reboot or return to FEL it gives the last console reply a bounded interval
to drain, then the EL3 stop clears SoftConn before reset. The OS keeps
USB0 out of the device-owner retirement sequence because it still carries
the console. Soft disconnect ends the link. Complete controller and
provider retirement independent of reset remains unqualified. See the
[stop supervisor](../apps/os/cpu-return.c) and [EL3 stop](../apps/os/boot.c).

## The OS host channel and console

The A733 OS device enumerates
as `1f3a:efe8`, like the boot ROM, because the host's access rule grants only
those IDs; `tools/usb-access.py discover()` tells the two apart by device
revision: `02b3` is the ROM's FEL service and `0100` the OS.

The host sends the 16-byte `ss_host_request` to bulk OUT endpoint `0x02`.
Most replies carry a 64-byte `ss_host_frame` header followed by a payload on
bulk IN endpoint `0x81`. Operations 5, 6 and 8 return fixed records when their
services are available. The OS owns operations 5 through 8 and `0x80` and
above. The application handles other operations through `ss_host_recv` and
`ss_host_send`. See [the wire types](../include/sunstone_host.h). The OS
uses a separate buffer for its replies. It answers a malformed or unknown
request, or an application request that arrives while another is pending,
with `SS_HOST_REFUSED` (2) and a text reason. It flushes the OUT FIFO and
continues serving the channel.

Operation `0x81` (`SS_HOST_CONSOLE_OP`) runs one shell command line on the
OS's own command table (`apps/os/ssh-info.c`), through the shell's local
channel (`ssh_local_*` in `network/ssh/ssh.h`, `network/ssh/ssh_session.c`).
The USB0 console works independently of network bring-up. Images with SSH
also use the command table over SSH. The console task executes commands at
EL1 and the USB0 task moves request and reply bytes.

A request with `SS_HOST_CONSOLE_RUN` carries the line length in `argument`,
followed by 1 to 256 bytes of command text. Replies carry at most `count`
bytes of output. State 0 means the command is running. State 1 carries its
exit status in `total`. A request without the flag fetches the next output.
The host waits at most 1 s for a frame before repeating the request.
A command ends with status 124 when the host has stopped fetching output
for 2 s. The host can also end it through the channel reset. The console
refuses `log -f` because the follower uses the SSH service.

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
