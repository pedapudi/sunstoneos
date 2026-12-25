# An SSH server for SunstoneOS

The Secure Shell (SSH) service implements public-key authentication, an
interactive shell, remote command execution (`exec`), and SSH File Transfer
Protocol (SFTP) version 3. OpenSSH 10.2 serves as the host interoperability
reference. The [board records](../status/ssh.md) cover bounded Wi-Fi runs,
application command completion and cancellation, and FAT32 file service on
microSD. Local TCP forwarding (`direct-tcpip`) and AES-256-GCM remain
unimplemented proposals.

The same command parser also powers a local USB0 diagnostic console. Use SSH
`exec` when a robot controller or development host needs command output and an
exit status over the network. Use SFTP or OpenSSH's default `scp` (which uses
SFTP) to transfer files, and use the USB0 console when networking or the SSH
listener is unavailable.

## 1. What exists

### The TCP and its sockets

The active network owner (the Wi-Fi radio owner by default, or the USB host
task when an application selects USB CDC ECM Ethernet) runs the network task
and owns all TCP sockets. The SSH task posts listen, accept, and close requests
to that owner, moves stream bytes through shared memory rings, and wakes on
FreeRTOS notifications once a wait is armed. TCP sizes connection rings and the
pending-open backlog from the SSH listener configuration
([network API](../../network/net.h), [socket ring](../../network/sockring.h),
[TCP design](../network-tcp.md)).

### Cryptography

The SSH library links Monocypher (including Ed25519), libcrux ML-KEM-768, and
the OS storage SHA-256 digest (`storage_digest`), all running on the CPU. The
Crypto Engine (CE) supplies random bytes through its owner
([OS build](../../cmake/sunstone-os-core.cmake)).

### Entropy

The CE True Random Number Generator (TRNG) produces 32-byte blocks conditioned
with SHA-256. The CE owner buffers them in a 256-byte reservoir and wakes the
SSH owner after each refill. Board measurements show 32-byte delivery in about
4 ms. Production entropy qualification remains open
([radio status](../status/radio.md), [CE owner](../../apps/os/ce.c)).

### Shell, tasks and the application

Every OS image links the local shell parser and the OS diagnostic command
table. The USB0 owner passes diagnostic lines to the console task. Images that
link and start the optional SSH service add a second command transport with
session management, a terminal line editor, and optional file commands and
MicroPython. Application-registered commands execute on application tasks
([OS build](../../cmake/sunstone-os-core.cmake),
[SSH owner](../../apps/os/ssh.c),
[USB0 console](../usb.md#the-os-host-channel-and-console)).

Application and OS tasks execute together at AArch64 Exception Level 1 (EL1) in
one virtual address space, so an application command runs directly inside the
linked application ([application ABI](app-abi.md)).

### Storage

The storage service mounts the microSD card's FAT32 data partition at boot. Its
worker serializes file operations and sends block requests to the SD owner
within the partition write fence. SSH uses the mounted volume and closes its
open files on shutdown while the storage service unmounts the volume on OS stop
([storage service and write fence](../sd-card.md#the-storage-service)).

## 2. Layers and placement

| Task | Owns |
| --- | --- |
| Radio owner (or USB network owner) | Network state, TCP sockets, and DNS-Based Service Discovery (DNS-SD) |
| SSH owner (`os-ssh`) | SSH sessions, command dispatch, service-side channel rings, and file requests |
| Settings worker (`ssh-settings`) | Blocking board settings commands (`wifi`, `hostname`, `locale`, optional `bt`) |
| Application worker task | Accepted application command runs and caller-supplied ring memory |
| Storage worker and SD owner | FAT32 operation serialization and card I/O |
| USB0 owner and console task | USB0 frames and local diagnostic command execution |

The protocol engine in `network/ssh/` is standalone C with zero OS headers. Its
environment callbacks provide storage, authentication inputs, random bytes, and
runtime hooks so host checks compile the exact engine linked into board images.
Linking `sunstone-a733-os-ssh` includes the SSH owner (`os-ssh`), which runs in
the elastic A55 service pool with a 128 KiB guarded stack at priority 3 (the
radio owner runs at priority 4). The settings worker (`ssh-settings`) runs in
the same pool at priority 3 with a 16 KiB guarded stack. The USB console runs
at priority 2 with a 32 KiB guarded stack
([task priorities](../../apps/os/os-services.h),
[build placement](../../cmake/service-mask.cmake)).

Select OS-managed provisioning or SSH when configuring an image with
`tools/configure.py`. The application workload can run without calling any
management API.

| CMake setting | Services added by the image |
| --- | --- |
| `-DSUNSTONE_MANAGEMENT=none` (default) | USB diagnostics stay available. The application selects any extra services. |
| `-DSUNSTONE_MANAGEMENT=usb` | Adds local cable provisioning through `usb setup`, including Wi-Fi recovery. Saving a login key leaves network SSH disabled. |
| `-DSUNSTONE_MANAGEMENT=ssh` | Adds USB provisioning and an OS-managed SSH listener on TCP port 22 using card host identity, card `authorized_keys`, and FAT32 file service. |

Under `-DSUNSTONE_MANAGEMENT=ssh`, the OS submits its configuration before the
scheduler starts (`pending_opens = 1`, `tcp_buffer_bytes = 187500` per
direction, `files = 1`, `card_identity = 1`). The SSH owner waits for the
volume and network independently of the application, exposing Wi-Fi settings,
hostname, and locale commands while omitting MicroPython and Bluetooth pairing.

Applications that register custom commands link `sunstone-a733-os-ssh` in
`LIBRARIES` and leave `SUNSTONE_MANAGEMENT` at `none` (which also links USB
setup). The build rejects enabling both `SUNSTONE_MANAGEMENT=ssh` and an
application SSH owner. Applications can also link
`sunstone-a733-os-ssh-bluetooth` for the `bt` pairing command if they do not
declare their own Bluetooth Low Energy (BLE) central
([image selection](../../cmake/sunstone-image.cmake)).

`ss_ssh_serve` submits the application's port, buffer sizes, commands, and
login policy, returning `1` when accepted (or a negative step-and-status code
when card files or card identity fail). The owner creates the server and posts
the TCP listen call. Running `net` on the USB console reports the SSH startup
phase, TCP port, failure detail, and whether the network has an IPv4 address,
with `SSH listening` indicating an active bind. Listening sockets survive Wi-Fi
reassociation, while clients must reopen dropped connections. Out-of-memory
connection rejections appear in the OS log
([service declaration](../../include/sunstone_ssh.h),
[startup path](../../apps/os/ssh.c)).

Once listening, the network owner advertises `_ssh._tcp` via Multicast DNS
(mDNS) and DNS-SD, carrying the hostname, optional bench run epoch, and OpenSSH
SHA-256 host-key fingerprint. Bench scripts match the epoch and verify the key
against that fingerprint before invoking OpenSSH, relying on local-network
authenticity for discovery. Queued interactive bench sessions stay active after
logout until explicitly stopped or the runner deadline arrives, whereas
card-boot images run as resident services ([bench and card setup](board-setup.md)).

## 3. The protocol subset

| Layer | Implemented | Refused or omitted |
| --- | --- | --- |
| Transport (RFC 4253) | Version exchange, binary packets up to declared `packet_bytes` (minimum 35,000 wire bytes, section 6.1), `KEXINIT`, key exchange, `NEWKEYS`, peer-initiated rekeying, server rekeying every 2^31 packets per direction so 32-bit sequence numbers never wrap under one key (RFC 4344 section 3.1), `IGNORE`, `DEBUG`, `UNIMPLEMENTED`, `DISCONNECT`, and strict key exchange (`kex-strict-s-v00@openssh.com`, OpenSSH `PROTOCOL` 1.10) | Compression and any unlisted algorithm |
| Key exchange | `mlkem768x25519-sha256` (`draft-ietf-sshm-mlkem-hybrid-kex`, preferred) and `curve25519-sha256` (RFC 8731, including legacy alias `curve25519-sha256@libssh.org`) | Diffie-Hellman groups, NIST curves, other post-quantum hybrids |
| Host key | `ssh-ed25519` (RFC 8709) | RSA, ECDSA, certificates |
| Cipher | `chacha20-poly1305@openssh.com` | AES-256-GCM, CBC, CTR, separate MACs |
| Authentication (RFC 4252) | `none` (returns supported method list) and `publickey` with `ssh-ed25519` keys including signature-free `PK_OK` probes | Passwords, keyboard-interactive, host-based |
| Connection (RFC 4254) | `session` channels with `pty-req`, `window-change`, `env` (accepted and ignored), `shell`, `exec`, `subsystem sftp`, `signal`, `exit-status`, and per-channel flow-control windows | X11, agent forwarding, local and remote TCP forwarding |
| SFTP | Version 3 with `limits@openssh.com` and `posix-rename@openssh.com` | Later SFTP versions and other extensions |

Strict key exchange prevents the ChaCha20-Poly1305 prefix-truncation attack
(CVE-2023-48795). When both endpoints advertise it (supported since OpenSSH
9.6), each resets packet sequence numbers at `NEWKEYS` and disconnects on any
unexpected message during the initial exchange. Although ChaCha20-Poly1305
provides integrated authentication, `KEXINIT` lists `hmac-sha2-256` in its
Message Authentication Code (MAC) field for protocol compatibility.

## 4. Algorithms and the code that computes them

| Function | Algorithm | Implementation |
| --- | --- | --- |
| Key agreement | X25519 (RFC 7748) | Monocypher `crypto_x25519` |
| Host signing and user verification | Ed25519 with SHA-512 (RFC 8032) | Monocypher `crypto_ed25519_sign` and `crypto_ed25519_check` |
| Exchange hash and key derivation | SHA-256 (FIPS 180-4) | `storage_digest` |
| Authenticated encryption | ChaCha20 (64-bit nonce) with Poly1305 (RFC 8439 primitives, OpenSSH framing) | Monocypher `crypto_chacha20_djb` and `crypto_poly1305` |
| Hybrid post-quantum key agreement | `mlkem768x25519-sha256` combining ML-KEM-768 (FIPS 203) with X25519 via SHA-256 over both shared secrets | libcrux portable ML-KEM-768 (`third_party/libcrux-mlkem768`), wrapped by `network/ssh/ssh_mlkem.c` |
| Random byte generation | SHA-256 Hash_DRBG seeded from TRNG (section 5), feeding a per-connection ChaCha20 generator with fast key erasure | `network/ssh/ssh_drbg.c` and `network/ssh/ssh_crypto.c` |
| Constant-time tag and key comparison | Constant-time equality | Monocypher `crypto_verify16` and `crypto_verify32` |

Libcrux supplies the portable ML-KEM-768 implementation extracted from OpenSSH
10.2p1 under
[third_party/libcrux-mlkem768](../../third_party/libcrux-mlkem768/). Monocypher
4.0.2 supplies X25519, Ed25519, ChaCha20, and Poly1305, pinned in
[sources.lock.json](../../sources.lock.json) under its BSD-2-Clause license
option ([OS build](../../cmake/sunstone-os-core.cmake)).

ChaCha20-Poly1305 is the sole cipher. Adding AES-256-GCM accelerated with Arm
AES and PMULL instructions is warranted only if bulk-transfer profiling shows
CPU cipher time is the bottleneck under the target link and storage workload.

## 5. Randomness and the host key

The server draws random bytes for ephemeral X25519 keys, 16-byte `KEXINIT`
cookies, packet padding, and first-boot host key generation. Ed25519 signatures
are deterministic (RFC 8032 section 5.1.6) and consume no random bytes.

- **Generator.** `network/ssh/ssh_drbg.c` implements SHA-256 `Hash_DRBG`
  (NIST SP 800-90A Rev. 1 section 10.1.1), verified against NIST vectors in
  `checks/ssh-kat.c`. The service seeds it before listening and reseeds it on
  every accepted connection. Before each key exchange, the engine draws 32
  bytes into a per-connection ChaCha20 stream with fast key erasure for cookies
  and packet padding.
- **Entropy inputs.**
  - The CE TRNG supplies 32 bytes per seed from the CE owner's reservoir
    (`apps/os/ce.c`). Because raw TRNG assessment remains open, its min-entropy
    is unverified (section 1).
  - Timer jitter from 24 MHz counter increments across 512 short memory walks
    hashes into the seed input. Because it lacks SP 800-90B assessment, it is
    credited with zero entropy and serves only as defense against a stuck TRNG
    repeating identical blocks.
  - The current counter value and a monotonic seed counter form the nonce and
    reseed personalization input, credited with zero entropy, ensuring two
    seeds never match even on repeated TRNG blocks.
- **Security consequence of an unqualified TRNG.** A Deterministic Random Bit
  Generator (DRBG) creates no new entropy, so key unpredictability is bounded
  by the TRNG bytes beneath it. A weak host key allows impersonation, and weak
  ephemeral keys expose recorded traffic. Any host key generated before TRNG
  qualification must be replaced once the TRNG is qualified, producing one
  client-visible host-key rotation.
- **Card host identity.** When `card_identity` is true, SSH loads the 32-byte
  Ed25519 seed from `/sunstone/ssh/host_key`. On first boot without a saved
  file, the owner generates the seed, writes a temporary file in the same
  directory, closes it to flush, and atomically renames it before accepting
  logins. A corrupt length or read failure aborts startup, while subsequent
  boots reuse the saved seed so clients can pin it in `known_hosts`.
- **Legacy card layout.** If `/sunstone/ssh` is absent, a card with `/ssh` uses
  its provisioned OpenSSH `host_ed25519` and `host_ed25519.pub` pair after
  verifying that both files match the derived public key. Applications passing
  in-memory `authorized_keys` (`card_identity = false`) use an ephemeral host
  key per boot.

## 6. Authentication

SSH accepts public-key authentication only. On each login attempt in card mode,
the storage worker reads `authorized_keys` from the active identity directory
using a dedicated FAT32 read cursor that works even when clients hold every
public file descriptor, then wipes and frees the buffer. A missing, empty, or
unreadable file denies all logins. The `ssh-shell` board test image selects
card mode unless `/input/authorized_keys` is supplied as a run input.

At mount time, the [storage service](../../apps/os/volume.c) records the FAT32
cluster numbers of both SSH identity directories so SFTP and shell file
commands can never read or overwrite the private host key through case variants
or 8.3 short aliases (a legacy card still permits reading `host_ed25519.pub`).
To update login keys safely over SFTP, upload `authorized_keys.part-N` (with a
numeric suffix) in the identity directory and rename it over `authorized_keys`
so an interrupted transfer preserves the active file.

- **Key format.** Standard OpenSSH `authorized_keys` lines containing an
  optional options field, key type, base64-encoded public key, and optional
  comment. Only `ssh-ed25519` entries are accepted.
- **Key options are rejected outright.** Options such as `from=` or `command=`
  restrict a key's privileges. Ignoring them would widen access, so any line
  with options is skipped and logged rather than granted.
- **Username.** Any username is accepted because the board has a single trust
  domain and authentication depends solely on the key.
- **Signature verification.** The server verifies `crypto_ed25519_check` over
  the session identifier, request fields, and byte-exact public key per
  RFC 4252 section 7. Failed attempts count toward the connection limit of 6.

## 7. Resource model

Every connection and channel allocates dynamically on open and frees on close
with no fixed-size static tables, bounded only by available memory
([unified memory design](unified-memory.md)). Buffer sizes derive from the
caller's `struct ss_ssh` configuration or protocol floors.

| Memory | Size | Rationale |
| --- | --- | --- |
| Connection TCP rings | `tcp_buffer_bytes` each way | `ssh-shell` selects 187,500 bytes per direction for 300 Mbit/s at 5 ms RTT. TCP refuses the open if either ring fails to allocate ([application budget](../../apps/ssh-shell/main.c), [TCP allocator](../../network/tcp/tcp.c)). |
| Pending TCP opens | `pending_opens` | `1` in `ssh-shell`. Charged from initial SYN through the accept queue ([listener declaration](../../include/sunstone_ssh.h), [TCP listener](../../network/tcp/tcp.c)). |
| Connection input buffer | `packet_bytes` (default 35,000 wire bytes) | Covers the mandatory 35,000-byte receive capacity of [RFC 4253 section 6.1](https://www.rfc-editor.org/rfc/rfc4253.html#section-6.1), including length prefix and authentication tag ([transport](../../network/ssh/ssh_transport.c)). |
| Connection payload buffer | `packet_bytes + 36` | Reserves space to prepend a 32-byte session identifier and 4-byte length during RFC 4252 section 7 signature verification. |
| Connection output queue | `out_bytes` (at least two outgoing packets) | Lets replies serialize while an earlier encrypted packet drains to TCP. |
| Shell draft line | `line_bytes` (default 4 KiB) | Caps maximum interactive command line length. |
| Key-exchange state | About 300 bytes (freed after `NEWKEYS`) | Holds temporary X25519 keys and exchange-hash transcript state. |
| Channel receive window | `channel_window` (at least two full requests with SFTP) | Window updates fire at half consumption, so two requests keep one request arriving while the other processes (RFC 4254 section 5.2). |
| Channel object | One allocation per open channel | Stores channel flow state and active command state. |

Each channel advertises the smaller of its receive window and the transport
input buffer minus 289 bytes (reserving 4 length bytes, 1 padding-length byte,
up to 255 padding bytes, 16 tag bytes, and 13 extended-data header bytes).
Outbound packets stay within RFC 4253 section 6.1's 32,768-byte payload limit
([channel sizing](../../network/ssh/ssh_channel.c),
[transport framing](../../network/ssh/ssh_internal.h)).

- **Data copies.** Outbound SFTP reads pass through the file provider, SFTP
  reply buffer, channel payload buffer, transport output queue, and TCP TX
  ring. Inbound bytes cross the TCP RX ring, transport input buffer (with
  compaction when trailing bytes remain), channel input, and SFTP request
  buffer, with ChaCha20 and Poly1305 scanning each bulk packet
  ([channel](../../network/ssh/ssh_channel.c),
  [transport](../../network/ssh/ssh_transport.c),
  [SFTP](../../network/ssh/ssh_sftp.c)).
- **Channel independence.** Because each channel window fits inside memory its
  consumer already holds, incoming packets always drain out of the TCP RX ring
  and a stalled channel blocks only its own sender.
- **Admission limits.** TCP bounds pending handshakes via `pending_opens`,
  available memory bounds active connections, and the engine enforces a
  120-second login grace period and a 6-attempt authentication limit
  ([acceptance](../../apps/os/ssh.c),
  [engine defaults](../../network/ssh/ssh_transport.c)).

## 8. The connection layer: shell, exec, SFTP and forwarding

### Channels run commands from one table

SunstoneOS has no POSIX processes. Every command is a named handler shared by
interactive shell lines and SSH `exec` requests, combining OS built-ins and
application-registered commands. Each command channel carries stdin, stdout,
and an exit status delivered via `exit-status` (RFC 4254 section 6.10).

- **Built-in commands** execute cooperatively as step functions inside `os-ssh`,
  yielding whenever the channel window fills, input empties, or a deadline
  arrives. Built-ins include `help`, `echo`, `cat` (stdin to stdout), `uptime`,
  `sleep`, and `exit`. Defining `SUNSTONE_SSH_PROFILE` adds `stats` to report
  the prior connection's stage timings. When file service is enabled, the shell
  also provides `ls [PATH]`, `cat FILE...`, `mv FROM TO`, `rm PATH...`,
  `mkdir PATH...`, and `rmdir PATH...`, reporting errors on stderr with exit
  status 1 ([built-ins](../../network/ssh/ssh_commands.c),
  [board commands](../../apps/os/ssh.c)).
- **Application commands** run on application tasks on application cores over a
  pair of `network/sockring.h` rings (`os-ssh` holds the kernel side and the
  application task holds the peer side). A host controller can query telemetry
  or invoke actions over SSH while hard control loops remain local.

### Application commands run on the application's cores

An application registers commands (`name`, `help`, optional `usage`, and
optional `private_input_subcommand`) in `ss_ssh_serve`, which copies the
strings. Registered names can override SSH built-ins, while the USB0 console
uses its own table and never dispatches application commands
([application SSH API](../../include/sunstone_ssh.h)).

A worker task calls `ss_ssh_accept` with 64-byte-aligned read-write memory of
size `SS_SSH_RUN_BYTES(input_bytes, output_bytes)` and a deadline, receiving
the command index and argument vector (`argc`, `argv`). That memory and `argv`
belong to the run until `ss_ssh_exit` returns. `ss_ssh_read` and `ss_ssh_write`
may move partial counts or `0`. Workers inspect `ss_ssh_state` for
`SS_SSH_INPUT_ENDED`, `SS_SSH_INTERRUPTED` (Ctrl-C or `INT`), and `SS_SSH_GONE`
(closed channel or dropped link), and block in `ss_ssh_wait` for `SS_SSH_INPUT`
or `SS_SSH_ROOM`. The service validates published ring indices before every
access and translates `\n` to `\r\n` on pseudo-terminal (PTY) channels.

```c
#include "sunstone_ssh.h"
#include <string.h>

void handle_one_command(void *ring_mem, uint32_t ring_bytes)
{
    unsigned cmd;
    int argc;
    const char *const *argv;
    struct ss_ssh_run *run = ss_ssh_accept(ring_mem, ring_bytes, ring_bytes,
                                           UINT64_MAX, &cmd, &argc, &argv);
    if (!run)
        return;
    const char reply[] = "ok\n";
    size_t sent = 0;
    while (sent < sizeof(reply) - 1) {
        sent += ss_ssh_write(run, reply + sent, sizeof(reply) - 1 - sent);
        if (ss_ssh_state(run) & (SS_SSH_GONE | SS_SSH_INTERRUPTED))
            break;
        if (sent < sizeof(reply) - 1)
            (void)ss_ssh_wait(run, SS_SSH_ROOM, UINT64_MAX);
    }
    ss_ssh_exit(run, 0);
}
```

A standalone command waits until a worker accepts it or the channel closes. A
pipeline reserves all required workers before opening file redirections and
releases every reservation immediately if any stage is busy. On normal
completion, `os-ssh` drains the output ring before closing the channel and
sending `exit-status`. On disconnect, it sets `SS_SSH_GONE` and wakes any
waiting worker, which must still call `ss_ssh_exit` to release the run. A full
echo example (`relay`) lives in [apps/ssh-shell/main.c](../../apps/ssh-shell/main.c).

### The shell runs stream commands

The interactive line editor supports backspace, Ctrl-U, Ctrl-C, Up/Down
history, Tab completion, and Ctrl-D on an empty line, with echo and `\r\n` on
PTY channels while non-PTY channels accept raw lines. The SSH shell, SSH
`exec`, and USB0 console share one parser, while the USB0 console omits line
editing, stdin, file service, and application commands
([editor](../../network/ssh/ssh_editor.c),
[parser](../../network/ssh/ssh_shell.c),
[tokenizer](../../network/ssh/ssh_token.c)).

Each shell channel owns its working directory, draft buffer, and line history
(bounded by `history_bytes`, evicting whole lines and freed on channel close).
Tab completes command names, observability registry paths, or card paths
relative to the current directory, inserting the longest common quoted prefix
or listing candidates. `exec` requests always start at `/`.

```text
list      = pipeline { (";" | "&&") pipeline } [ ";" ]
pipeline  = command { "|" command }
command   = word { word | ("<" | ">" | ">>") word }
```

Single and double quotes protect literal bytes (including empty words), and
unquoted backslashes escape the next byte. The parser matches the longest
unquoted operator first with no variable or glob expansion, validates the full
line before opening files, and rejects missing operands, unclosed quotes, or
duplicate redirections. Pipes connect stdout to the next stage's stdin while
stderr writes to the channel. A pipeline returns the last stage's exit status
(including flush or close errors). Lists execute left to right, running the
next pipeline conditionally on `&&` or unconditionally on `;`.

Every pipe edge between stages is a single shared byte ring accessed with
zero-copy reserve, commit, peek, and consume calls (splitting into at most two
spans at wrap), avoiding intermediate forwarding tasks or extra copies
([command operations](../../network/ssh/ssh_session.c),
[ring protocol](../../network/sockring.h)). Single commands write straight to
the channel, and PTY `\r\n` translation applies only at the outer channel.
Pipe rings allocate at pipeline admission from the unified memory ledger using
the maximum of the two endpoints' required sizes, and all application acceptors
and any Python interpreter reserve together before launching stages so one
worker can never deadlock waiting on itself.

`os-ssh` steps ready built-ins fairly across active channels, preserving
intra-row formatting state and yielding on empty input, full output, pending
owner requests, or deadlines. Producer close delivers EOF after buffered bytes
drain, and early consumer close signals broken pipe to the producer. Ctrl-C
aborts the entire pipeline with status 130 (or raises `KeyboardInterrupt` in
standalone `python`) and discards the remaining command list. Disconnect calls
each stop hook once and frees rings after every user releases them.

| Commands | Data source or action |
| --- | --- |
| `info [path]` | Lists typed observability objects or prints one named object, including application-published metrics. |
| `ps`, `top` | Lists tasks (`ps`) or computes per-core CPU and IRQ deltas per interval (`top`, or `top -n 1` for a single sample). |
| `free`, `lsdev`, `lsusb` | Shows memory ledger and heap usage, linked devices and accelerators, and attached USB descriptors. |
| `sensors`, `clocks`, `rails` | Read-only snapshots of thermal policy and readings, verified clocks, and power-rail records. |
| `rt`, `irqs`, `accel` | Reports per-core real-time wake maxima, jitter, and misses, interrupt counts by core and ID, and GPU, NPU, video, and DMA busy deltas. |
| `net`, `wifi`, `bt`, `locale`, `hostname`, `ping`, `nslookup` | `net` and `bt` print interface, socket, and controller registry rows. `wifi` prints station status, SSID, signal, channel, link rate, IPv4 address, uptime, and reconnect counts from `apps/os/wifi-status.c`. Over SSH, `wifi` also scans, lists, joins, and forgets profiles, `locale` sets Wi-Fi regulatory territory (choosing legal radio rules for the board's physical region), and `hostname` updates the board name. These board commands (`apps/os/ssh-settings.c`) run on the `ssh-settings` worker task so blocking card, radio, or secret-prompt waits never stall `os-ssh`. Linking `apps/os/ssh-bluetooth-settings.c` adds `bt` pairing when the application does not claim the BLE central. Application commands of the same name override them. Every command supports `help`, `-h`, `--help`, and `help NAME`, exiting with status 2 on invalid arguments (use `./help` for a file named `help`). `ping` runs asynchronous ICMP echo and `nslookup` invokes the network owner's DNS resolver ([network API](../../network/net.h)). |
| `dmesg`, `log -f`, `watch INTERVAL COMMAND` | Reads retained boot and runtime logs, follows new entries with a private cursor, or repeats a command on an absolute interval (skipping overrun periods and freeing each iteration before starting the next). |
| `ls`, `cd`, `pwd`, `cat [file]`, `mkdir`, `mv`, `rm`, `<`, `>`, `>>` | Operates on the card FAT32 volume through the storage worker under the write fence, normalizing `.` and `..` within `/`. |
| `python`, `python path.py`, `python --raw` | Optional MicroPython task sharing command streams, running scripts from the card and exposing the `sunstone` registry module. |
| `help`, `echo`, `cat` (stdin), `uptime`, `sleep`, `stats`, `exit`, `reboot`, `halt` | Built-in table, argument echo, stdin copy, monotonic uptime, deadline sleep, profile stats, channel exit, and board stop requests (`reboot` reboots the card, `reboot usb` returns to FEL USB loader, `halt` stops work via `stop_step` in `apps/os/ssh-info.c`, requiring an active non-stopping SSH service over SSH). |

`cd`, `exit`, `reboot`, and `halt` mutate shell or board state and execute only
as a single-stage command ([board service](../../apps/os/ssh.c),
[system information](system-information.md)).

### SFTP

`network/ssh/ssh_sftp.c` implements SFTP version 3 over the asynchronous file
request queue (`struct os_file_ops` in `include/sunstone_file_request.h`),
shared with shell file commands. Each request submits one storage operation and
returns to `os-ssh` so other sessions stay responsive. Servers configured
without `files` reject the `sftp` subsystem. Host checks test both POSIX
directories and real FAT32 disk images (`checks/ssh-linux.c --card`, with
`--file-ms` to inject storage latency).

The underlying volume belongs to the storage service
([SD card](../sd-card.md#the-storage-service), `apps/os/storage.c`), which
mounts FAT32 under the Master Boot Record (MBR) write fence at boot and
recovers dirty volumes. Setting `files` nonzero serves that volume using the
storage service's write flush buffer (up to `SS_FILE_WRITE_BUFFER_BYTES`). If
no volume mounted, SSH serves no files, and if `card_identity` is set, SSH
refuses to start.

The storage worker serializes SFTP, shell, Python, settings, and application
requests while the SD owner executes card I/O (a typical allocation-unit flush
takes 0.35 to 0.75 seconds). `ss_ssh_stop` closes active sessions, open files,
and the listening socket while leaving the volume mounted until OS stop.

| SFTP operation | Board file call | Limitations |
| --- | --- | --- |
| `OPEN` (read), `READ`, `CLOSE` | `ss_open`, `ss_lseek`, `ss_read`, `ss_close` | None |
| `OPEN` (`CREAT`, `TRUNC`, `APPEND`), `WRITE` | `ss_open`, `ss_lseek`, `ss_write` | Sparse gap writes and non-end writes on append handles return `SSH_FX_OP_UNSUPPORTED` |
| `OPEN` (write existing file without `TRUNC` or `APPEND`) | Stages into a sibling `.part-N` file and renames over target at `CLOSE` | Overlapping writes inside replacement work, while sparse skips return unsupported |
| `STAT`, `LSTAT`, `FSTAT` | `ss_stat`, `ss_fstat` | Reports size and type only (no timestamps), with fixed mode `0644` for files and `0755` for directories |
| `SETSTAT`, `FSETSTAT` | Size check only | Matching current size succeeds, while size changes, permissions, ownership, and timestamps return `SSH_FX_OP_UNSUPPORTED` |
| `REMOVE`, `MKDIR`, `RENAME` | `ss_unlink`, `ss_mkdir`, `ss_rename` | Unlinking a directory returns `EISDIR`. Rename requires same directory (`EXDEV` otherwise) and refuses existing destinations per SFTP v3 |
| `posix-rename@openssh.com` | `ss_rename` | Same single-directory rule, atomically replacing an existing target for OpenSSH `sftp rename` |
| `OPENDIR`, `READDIR` | `ss_opendir`, `ss_readdir` | Returns FAT long filenames with non-ASCII characters mapped to `?` |
| `RMDIR`, `REALPATH` | `ss_rmdir` and server path normalization | Removes empty directories only |

OpenSSH 10 `scp` and `sftp put` open existing targets for writing without
`TRUNC`, overwrite from offset 0, and truncate at close. To protect the target
across disconnects, the server writes into an unused `<target>.part-N` sibling,
copies any remaining tail bytes at `CLOSE` unless truncated, and atomically
renames the replacement over the target. Any disconnect or OS stop before
`CLOSE` deletes the temporary file and leaves the original untouched.

All paths normalize `.` and `..` clamped at `/`. SFTP processes one request at
a time per channel, capping reads and writes at 32 KiB (advertised via
`limits@openssh.com`, fitting in 33 KiB request and reply buffers within a
two-packet channel window).

### Forwarding to the board's sockets

Local TCP forwarding (`direct-tcpip`) remains unimplemented. Although the
public socket API already supports application listeners (`ss_tcp_listen` in
[include/sunstone_tcp.h](../../include/sunstone_tcp.h)), SSH port forwarding is
deferred until a concrete board workflow requires it.

### USB0 console and developer tools

`tools/sunstone.py usb --port P run 'wifi status'` executes one command line up
to 256 encoded bytes over USB0 and returns its exit status. `log` displays
retained boot milestones (card mount, Wi-Fi association, IPv4 lease, SSH
listen). Use bounded commands such as `top -n 3` over USB0 because the USB0
channel has no interactive input or terminal editing (`log -f` runs over SSH)
([console protocol](../usb.md#the-os-host-channel-and-console)).

The host holds the per-port lock and resets the USB0 channel before sending a
command, renewing output reads every second. Without a host read for about 2
seconds, a running command times out with exit status 124 on its next deadline
check. Channel reset or disconnect cancels the command at its next check,
without interrupting an active synchronous storage or radio call
([console task](../../apps/os/console.c), [USB0 owner](../../apps/os/usb0.c),
[host client](../../tools/usb0_console.py)).

`tools/sunstone.py usb setup` writes board name, locale, Ed25519 login key, and
Wi-Fi profile to a mounted writable card when the image links the setup
handler. The CLI computes the Wi-Fi Pairwise Master Key (PMK) on the host and
sends one setting per command, persisting Wi-Fi credentials before applying
them so a later failure preserves earlier writes
([setup handler](../../apps/os/console-setup.c),
[host CLI](../../tools/sunstone.py)).

Use `tools/sunstone.py boards` to discover LAN boards via mDNS, and
`tools/sunstone.py ssh --port P` for queued bench logins. Resident card-boot
boards work directly with standard `ssh`, `sftp`, and `scp`. With MicroPython
enabled, `tools/mpremote_ssh.py HOST` bridges upstream `mpremote` to
`python --raw` over SSH `exec` without a PTY
([board setup](board-setup.md),
[MicroPython bridge](../../tools/mpremote_ssh.py)).

## 9. The real-time cores

The SSH and network owners wake each other across cores, and application
commands wake their worker tasks. Packet encryption and hashing use cached DRAM
and share cache and memory bandwidth with network rings, file buffers, and
application pipes.

To qualify mixed-load impact, report CPU time per MiB for the SSH, network, and
storage tasks with their effective core affinities, comparing an idle-network
baseline against sustained upload and download alongside the same real-time
workload. Record worst busy wake and the first wake after transfer start under
the scheduler latency criterion
([scheduler limits](../status/scheduler.md#known-limits),
[board status](../status/ssh.md)).

## 10. Host testing against OpenSSH

`checks/ssh.py` compiles the SSH engine, Monocypher, and `storage_digest` under
AddressSanitizer and UndefinedBehaviorSanitizer with a loopback host driver
(`checks/ssh-linux.c`) and drives it with the host's OpenSSH client using
fresh keys and `known_hosts`. Wire TCP compatibility with Linux is tested
separately by `checks/net-tcp-linux.py`.

- **Known-answer tests (`checks/ssh-kat.c`).** FIPS 180-4 SHA-256, RFC 7748
  section 5.2 X25519, RFC 8032 section 7.1 Ed25519 (including altered-signature
  rejection), RFC 8439 appendix A.1 ChaCha20 and section 2.5.2 Poly1305,
  RFC 4251 section 5 `mpint` encoding, and DRBG fast key erasure.
- **Interactive PTY shell (`ssh -tt`).** `help`, quoted arguments, backspace,
  Ctrl-C interrupting `sleep`, and `exit 3` returning status 3.
- **Remote `exec`.** Output capture, exit status 127 with stderr for unknown
  commands, and 16 MiB byte-exact `cat` round trips at default rekeying and
  1 MiB forced rekeying.
- **SFTP and SCP.** Directory creation, 20 MB upload, listing, download,
  rename, removal, shorter and longer overwrites, plus a custom SFTP client
  testing tail-preserving partial overwrites, mid-write disconnects leaving the
  original intact and zero leftover `.part-N` files, sparse-write rejection, and
  `..` clamping at `/`.
- **Security refusals.** Rejecting `authorized_keys` lines with options, live
  key addition and removal between logins, wire bit-flip disconnection with
  `MAC_ERROR`, and 1-second login-grace expiry on a silent peer.

Additional host checks cover application command admission, USB0 console
replies, and cable setup handling ([admission](../../checks/ssh-admission.py),
[USB replies](../../checks/usb0-host-reply.py),
[setup handler](../../checks/ssh-info.py)).

## 11. Stages

The delivery stages below summarize board-verified scope and open checks. The
runner locates bench boards via the DNS-SD epoch, and board tests supply a
per-run public key via `/input/authorized_keys`
([SSH evidence](../evidence/ssh.jsonl)).

| Stage | Capability | Board scope or remaining check |
| --- | --- | --- |
| 2 | Shell, exec, and Ed25519 login | Wi-Fi fixture ran `help`, `echo`, and `uptime` in a PTY, returned `exec` statuses 0, 127, and 5, and completed a byte-exact 1 MiB `cat` round trip. |
| 3 | Hybrid key exchange | OpenSSH negotiated `mlkem768x25519-sha256` across the shell and exec fixture. |
| 4 | Application commands | `relay` returned 8 MiB byte-exact with exit status 7, Ctrl-C returned 130, and mid-transfer disconnect released the run so the next run succeeded. |
| 5 | SFTP, SCP, and shell files | Verified FAT32 create, list, upload, download, replace, and remove with clean card unmount and retirement. |
| 5b | Provisioned host and login keys | Legacy card host key matched on login, replacing `authorized_keys` took effect on the next login, and reopening preserved the identity. |
| 6 | Bulk transfer under real-time load | Open. Measure SFTP goodput, CPU time per MiB, and worst busy wake against an idle-network baseline, and evaluate AES-256-GCM only if CPU time proves limiting. |
| 7 | Local TCP forwarding | Deferred until a board workflow needs `direct-tcpip`. |

The next board milestone validates cable provisioning and network recovery
together on a current image. Provision over USB0 with no network configured,
confirm startup phases via `log` and `wifi status`, log in with the installed
key, interrupt both `relay` and an SFTP overwrite under load, and verify
subsequent login, intact original files, and clean retirement.

## 12. Work owned elsewhere

[Radio status](../status/radio.md) tracks production entropy qualification and
wireless link recovery, while
[network stack stages](network-stack.md#8-stages) tracks underlying socket and
USB Ethernet qualification.

## 13. Decisions

- Use OpenSSH's `ssh-ed25519` public-key format and persist a provisioned card
  host key when `card_identity` is configured.
- Route all settings and SFTP file operations through the storage service's
  confined FAT32 path and single SD owner.
- Keep SSH optional per image while linking the local USB0 diagnostic console
  into every image for pre-network recovery.
- Retain audited upstream cryptographic primitives (Monocypher and libcrux) and
  ChaCha20-Poly1305 while measuring actual transfer and real-time CPU costs.
