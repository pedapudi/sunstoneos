# Native USB0 device service and diagnostics on A733

`TYPEC16` carries both board power and the Universal Serial Bus (`USB`) 0 device link on the Orange Pi Zero 3W. Its fixed sink wiring supports the Allwinner boot ROM's `FEL` recovery loader and SunstoneOS's vendor bulk channel. Two images use USB0 for different purposes.

- Every integrated A733 OS image runs the interrupt-driven **OS USB0 service** (`apps/os/usb0.c`) for application requests, result readback, halted memory inspection, and the local shell console.
- The standalone **`a733-usb-runtime`** diagnostic image (`drivers/usb/diagnostic.c`) runs a polled vendor protocol for early bring-up checks.

`TYPEC24` is the separate [USB host and DisplayPort connector](status/usb.md#host-and-type-c).

## Controller and runtime

The standalone `a733-usb-runtime` image drives the sunxi Mentor USB (`MUSB`) device controller at `0x04100000` in Programmed Input/Output (`PIO`) mode. It compiles TinyUSB's sunxi device-controller driver with two local patches in `patches/` (`tinyusb-a733-dcd.patch` and `tinyusb-a733-registers.patch`), pinned by [sources.lock.json](../sources.lock.json). Local fixes handle a control-transfer completion coalesced with a following setup packet and arm zero-length IN packets when a response ends on an exact packet boundary.

`drivers/usb/a733_usb.c` clears soft-connect, holds a 150 ms detach interval, resets the USB0 device controller for 1 ms, releases reset with a 40 µs hold, and configures the physical-layer transceiver (`PHY`). It inherits upstream reference and interconnect clocks from the boot ROM. USB2 uses the separate `DWC3`/xHCI controller at `0x06a00000` ([docs/usb2-host.md](usb2-host.md)).

The runtime enters Non-secure Exception Level 1 (`EL1`) through the [EL3 monitor](a733-kernel.md). Its USB task renews a 2-second secure recovery timer via Secure Monitor Call (`SMC`) operation `0x734` once per 1 ms tick before each service burst. If the task stalls, the monitor resets back to recovery.

On each 1 ms tick, the USB task executes one service burst and then sleeps for one tick. Each pass polls the controller, runs TinyUSB, and services the diagnostic protocol. A burst repeats passes while work moves through controller events or either vendor First-In First-Out (`FIFO`) buffer, then keeps polling for 125 µs (one high-speed microframe) after the last progress so the host can read or send the next packet. A burst stops after 200 µs of counter time or 64 passes, so an idle host costs one pass per tick while active transfers move multiple 512-byte packets per tick. Sustained throughput has not been measured on hardware. Boot mode 2 adds an 8-second deadline for unattended checks, boot mode 3 stays resident without a host-idle timeout (physically unqualified), and boot mode 4 enforces a 30-second host-command lease for [mimus](mimus-usb.md#task-ownership-and-recovery).

Both the boot ROM and the RAM diagnostic enumerate with USB vendor/product ID `1f3a:efe8` during development so the host USB access rule covers both on the verified port. The diagnostic reports product string `sunstoneos RAM diagnostics` and `bcdDevice` `0100`, whereas the verified boot ROM reports `bcdDevice` `02b3`. `FEL` loaders check `bcdDevice` before issuing ROM requests. A production USB ID remains undecided.

## Application protocol

In the standalone `a733-usb-runtime` image, the host writes requests to bulk OUT endpoint `0x02` and reads replies from bulk IN endpoint `0x81`. High-speed packets carry up to 512 bytes, and full-speed 64-byte descriptors exist in code but remain physically untested. Only one request may be in flight at a time.

Each message begins with four little-endian 32-bit words (`magic` `0x53534f53`, `sequence`, `command`, and `payload_length` up to 2,048 bytes). A reply echoes `sequence` and sets bit 31 of `command`. Unknown commands return `0xffffffff` with an empty payload.

| Command | Value | Response payload |
| --- | --- | --- |
| Status | 1 | Five little-endian 64-bit words containing tick count, `CurrentEL`, command count, TinyUSB speed, and 24 MHz hardware counter |
| Echo | 2 | Exact copy of the request payload |
| Log | 3 | Up to 2,048 bytes of runtime log starting at an optional 4-byte little-endian byte offset (empty if at or past log end) |
| Recover | 4 | Empty acknowledgment, followed after 20 ms by USB disconnect, a 150 ms hold, and return to `FEL` |

Application commands `0x10` through `0x15` add [asset loading and transcription](mimus-usb.md#application-commands).

If a header carries a bad magic word or a length above 2,048 bytes, the device cannot tell where the body ends. It flushes all queued bytes from the receive FIFO and replies with the received `sequence`, command `0xfffffffe`, and zero payload without rebooting to ROM. Remaining bytes of that malformed request arriving later are parsed as new headers, which could accidentally match a valid embedded frame. The host therefore sends a channel reset control transfer and drains bulk IN before trusting the channel again.

The channel reset uses a vendor control request with `bmRequestType` `0x40` (host to device, vendor type, device recipient), `bRequest` `0x01`, `wValue` `0`, `wIndex` `0`, and `wLength` `0`. The device drops any partial request or unsent reply, clears both vendor FIFOs, and cancels any pending recovery command. Because a packet already loaded in the controller hardware FIFO can still reach the host, the host reads bulk IN until a short timeout before issuing its next request. A USB bus reset clears the same state. Every other vendor or class control request forwarded to interface 0 stalls, including `bRequest` `0x01` addressed to the interface (`bmRequestType` `0x41`) or class request `0x20`.

Rejection and channel reset are verified in host models only. Physical resynchronization and concurrent clients remain unqualified.

## Build and check

Configure dependencies as described in [docs/build.md](build.md) (or use `tools/configure.py` with the cached toolchain), then build `a733-usb-runtime`.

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

The standalone host client is `tools/usb-diagnostic.py`. Board execution requires an admitted [board queue entry](board-runner.md).

`checks/usb-diagnostic-protocol/check.py` compiles `drivers/usb/diagnostic.c` for AArch64 and executes it under Unicorn against a modeled TinyUSB vendor stream, controller, and host. It verifies Status, a 2,048-byte Echo inside one tick, Log reads at offsets 0 to 6,000, both malformed-header forms, channel reset after a truncated request and after an abandoned response, rejection of non-`0x40` control requests, and one recovery-timer `SMC` per tick without modeling hardware registers. Archived host records in [docs/evidence/usb-service.jsonl](evidence/usb-service.jsonl) also cover vendor request-type stalls and zero-length IN arming. The `a733-monitor-model` target checks recovery-timer renewal and expiry in QEMU.

## Physical evidence and limits

On 2026-10-15 (`usb-20261015-234013`), the board enumerated at high speed and passed Status, Log, and Echo requests with 0-, 496-, 497-, and 2,048-byte payloads, testing exact 512-byte boundary termination and crossing once the 16-byte header is included. Status remained responsive after a 2.1-second host pause, confirming recovery-timer renewal, and Recover returned cleanly to `FEL`. That run covers a bounded high-speed `PIO` session on an already initialized board. Sustained throughput, full-speed device mode, suspend/resume, and physical resynchronization remain open.

## Native application USB0 service

Every integrated A733 OS image starts USB0 during boot (`apps/os/usb0.c`, `apps/os/usb0_service.h`, and `apps/os/usb0-wait.h`). Its owner task (`board-usb0`, pinned to CPU0) runs the shared [USB0 platform startup](usb-platform.md), which verifies upstream supplies and clocks and resets the local USB0 block uniformly from either a `FEL` launch or a card boot. It then runs the patched TinyUSB `MUSB` device driver in `PIO` mode.

The OS routes `MUSB` level interrupt Generic Interrupt Controller (`GIC`) Shared Peripheral Interrupt (`SPI`) 156 (Interrupt ID, `INTID` 188) to CPU0 for event-driven service. The interrupt handler (`os_usb0_irq`) masks `INTID` 188 in the distributor and notifies `board-usb0`. The task drains TinyUSB and controller events in bursts (up to 200 µs or 64 passes, keeping a 125 µs idle tail after progress) and rearms `INTID` 188 only after a pass finds no work. Application replies (`ss_host_send`) and console output also wake `board-usb0` through `os_usb0_notify()`. Start-of-frame interrupts stay disabled so an idle connected host raises no interrupts. A pass that arms an IN packet counts as progress even when the FIFO level is unchanged. If a burst reaches its 200 µs budget while traffic is still flowing, `board-usb0` sleeps until 1 ms after the burst began (`USB0_SHARE_US`), preserving CPU0 time for other core owners.

[checks/usb0-wait.py](../checks/usb0-wait.py) models the `GIC` distributor and controller level line against `apps/os/usb0-wait.h`, confirming zero idle wakes on a quiet connected host and reply dispatch within 200 µs of an application answer, and includes a mutant check that restores 1 ms polling and fails the idle wake bound. Archived burst-model measurements live in [docs/evidence/usb-service.jsonl](evidence/usb-service.jsonl). Both are host models and do not measure board throughput.

On a requested `halt`, USB0 stays up so the host can issue follow-up console commands or read halted memory (`SS_HOST_MEMORY_OP`). On `reboot` or `FEL` return, the OS grants the final console reply a bounded drain window before the `EL3` stop clears `SoftConn` prior to reset. Because USB0 carries the management console during shutdown, it stays outside the normal device-owner quiesce list (`apps/os/cpu-return.c`, `apps/os/boot.c`). Full controller retirement independent of reset remains unqualified.

## The OS host channel and console

The OS USB0 device enumerates as `1f3a:efe8` with `bcdDevice` `0100`, product string `sunstoneos native OS`, and serial `sunstoneos-a733-board`. `tools/usb-access.py discover()` separates the OS (`0100`) from the boot ROM (`02b3`).

The host sends a 16-byte `struct ss_host_request` (`op`, `flags`, `count`, `offset`, `argument`) to bulk OUT `0x02` and reads replies on bulk IN `0x81`. Most replies start with a 64-byte `struct ss_host_frame` header (magic `0x424d494d`) followed by payload bytes (`include/sunstone_host.h`). The OS reserves operations `0x05`–`0x08` and `0x80`–`0xff`.

- Operations `0x05` (previous fault report), `0x06` (Neural Processing Unit report, once opened), and `0x08` (performance control and report) return fixed binary records without a 64-byte header, while operation `0x07` returns paged thermal report frames.
- Operation `0x80` (`SS_HOST_RESULT_OP`) reads pages of the `ss_result` record published by `ss_finish`.
- Operation `0x81` (`SS_HOST_CONSOLE_OP`) runs one OS shell command line.
- Operation `0x82` (`SS_HOST_MEMORY_OP`) reads identity-mapped Normal memory (write-back or non-cacheable) by physical address once a halt establishes owner retirement (`os_stop_snapshot_ready`).
- All other operations below `0x80` go to the application through `ss_host_recv` and `ss_host_send` (`include/sunstone_app.h`).

For any malformed, unknown, or overlapping application request, the OS replies with `state = SS_HOST_REFUSED` (`2`) and an ASCII reason in the payload, flushes the OUT FIFO, and keeps serving.

```c
/* Minimal application handler for custom host requests below 0x80. */
struct ss_host_request req;
if (ss_host_recv(&req, 100000) == 1) {
    uint32_t value = (uint32_t)(req.argument + 1);
    struct ss_host_reply rep = {
        .version = 1, .state = 1, .total = sizeof(value),
        .bytes = sizeof(value), .data = &value,
    };
    (void)ss_host_send(&rep);
}
```

Operation `0x81` executes shell commands on a dedicated `EL1` task (`os-console`, 32 KiB guarded stack, `apps/os/console.c`) using the shared command table (`apps/os/ssh-info.c`) over a local shell channel (`ssh_local_*` in `network/ssh/ssh.h` and `network/ssh/ssh_session.c`), independently of Wi-Fi or SSH. A request with `SS_HOST_CONSOLE_RUN` (`1`) carries the command length (1 to 256 bytes) in `argument`, followed immediately by the command text on bulk OUT. Subsequent requests with `flags = 0` fetch up to `count` bytes of output per frame (`state = 0` while running, `state = 1` with exit status in `total` when finished). The host retries reads every 1 second (`SS_HOST_CONSOLE_WAIT_MS`). If the host stops polling for 2 seconds, the console aborts the running command with exit status 124. `log -f` is refused on the local USB console because the log follower belongs to the SSH service.

Vendor control request `0x01` (`bmRequestType 0x40`, `wValue 0`, `wIndex 0`, `wLength 0`), a USB bus reset with re-configuration, or a disconnect resets the OS channel. It drops any partial request, in-flight reply, active console command, and both FIFOs. An application request already handed to `ss_host_recv` is marked abandoned so its eventual `ss_host_send` is discarded cleanly, and any packet already armed in controller hardware completes as a stale transfer ignored by the OS and drained by the host.

On the development host, run a single shell command over USB0 through the per-port board lock (`tools/usb0_console.py`).

```sh
~/.cache/sunstoneos/venv/bin/python3 tools/sunstone.py usb --port 3-1 run "info"
```

Board bench runs also accept `--usb0-run` inside the runner lock. The `log` command prints boot milestones as `EVENT ticks=N`, where `N` is the 24 MHz `CNTPCT_EL0` counter since reset (`stage-2 handoff`, `application main`, `card mounted`, `Wi-Fi link up`, `address leased`, `SSH listening`). A dropped Wi-Fi link logs `Wi-Fi link lost` with either the access point's IEEE 802.11 reason code or local `stalled`/`packet loss` status. `EL1` service readiness appears in the boot prefix as `OS services ready` with its own `ticks=` field.
