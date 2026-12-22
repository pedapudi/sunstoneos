# An SSH server for SunstoneOS

The SSH service implements public-key login, interactive shell, command
execution and SFTP. OpenSSH 10.2 is the host interoperability reference. The
[board records](../status/ssh.md) cover bounded Wi-Fi runs, application
command completion and cancellation, and file service with a FAT32 card.
TCP forwarding and AES-256-GCM remain proposals.

The same shell parser supports a local USB0 diagnostic console. Use SSH exec
when a robot controller or a development host needs a command's output and
exit status. Use SFTP or OpenSSH's default SCP mode to stage files, and use
USB0 when the network or the SSH listener is unavailable.

## 1. What exists

### The TCP and its sockets

The radio owner runs the network task and owns the TCP sockets. The SSH task
posts listen, accept and close requests to that owner. It reads and writes
through shared rings and receives a notification for socket progress after
it registers a wait. TCP takes the ring size and pending-open limit from the
listener declaration. [Network API](../../network/net.h) ·
[Socket ring](../../network/sockring.h) · [TCP design](../network-tcp.md)

### Cryptography

The selected SSH library links Monocypher and its Ed25519 implementation,
libcrux ML-KEM-768 and the OS storage digest. The board image uses these
libraries on the CPU. The crypto engine supplies entropy through its owner.
[Build](../../cmake/sunstone-os-core.cmake)

### Entropy

The crypto engine's true random number generator (TRNG) supplies 32-byte
blocks conditioned by SHA-256. The CE owner holds them in a reservoir and
wakes the SSH owner after each refill. Board evidence shows delivery of
32 bytes in about 4 ms. Entropy qualification remains open.
[Radio status](../status/radio.md) · [CE owner](../../apps/os/ce.c)

### Shell, tasks and the application

Every OS image links a local shell and the OS diagnostic command table. The
USB0 owner passes the command to the console task. An image that links and
starts the optional SSH service has a second command transport. SSH adds its
own session and command table, the terminal editor and optional files and
MicroPython. Application commands run on application tasks.
[Build](../../cmake/sunstone-os-core.cmake) ·
[Command setup](../../apps/os/ssh.c) · [USB0 console](../usb.md#the-os-host-channel-and-console)

The application and OS tasks run at EL1 and share one address space. A
command handed to an application task is a run within the linked
application. [Application ABI](app-abi.md)

### Storage

The storage service mounts the FAT32 data partition. Its worker serializes
file calls and sends card requests to the SD owner under the storage write
fence. SSH uses the mounted volume and closes its open files when it stops.
The storage service unmounts the volume on OS stop.
[Storage service and write fence](../sd-card.md#the-storage-service)

## 2. Layers and placement

| Task | Owns |
| --- | --- |
| Radio owner | Network state, TCP sockets and DNS-SD |
| SSH owner | SSH sessions, command dispatch, connection rings on the service side and file requests |
| Application task | Accepted command runs and the buffers supplied to the command API |
| Storage worker and SD owner | FAT32 operation ordering and card I/O |
| USB0 owner and console task | USB frames and execution of the local diagnostic command, respectively |

The engine in `network/ssh/` is OS-independent C. Its environment provides
storage, authentication inputs, random bytes and runtime callbacks. Host
checks compile the same protocol engine as the board. The OS service links
when an image lists `sunstone-a733-os-ssh`. With the default elastic pool,
the SSH owner uses the eligible A55 service pool. Its guarded stack is
128 KiB, and its current priority is 3. The radio owner has priority 4. The
USB console uses the effective service mask, a fixed 32 KiB guarded stack
and priority 2. [Task priorities](../../apps/os/os-services.h) ·
[Build placement](../../cmake/service-mask.cmake)

Choose management when configuring the image with `tools/configure.py`.
The workload can run without making any management calls.

| CMake setting | Services added by the image |
| --- | --- |
| `-DSUNSTONE_MANAGEMENT=none` (default) | USB diagnostics are always available. The application selects any additional services. |
| `-DSUNSTONE_MANAGEMENT=usb` | Local provisioning through `usb setup`, including Wi-Fi recovery. Saving a login key leaves network login disabled. |
| `-DSUNSTONE_MANAGEMENT=ssh` | USB provisioning and an OS-managed SSH listener on TCP port 22 with the card's host key, authorized keys and file service. |

The OS submits its SSH configuration before the scheduler starts. The SSH
task waits for the volume and network independently of the workload.
One pending login and a TCP window of 187,500 bytes per direction use the
same budget as the shell fixture. The listener provides Wi-Fi settings,
hostname and locale commands. It omits MicroPython and Bluetooth pairing.

Applications that register their own commands select `sunstone-a733-os-ssh`
in `LIBRARIES` and leave `SUNSTONE_MANAGEMENT` at `none`. This also links USB
setup. The build rejects two owners for SSH startup. An application can
request Bluetooth pairing with `sunstone-a733-os-ssh-bluetooth` if it
leaves the BLE central to that command.
[Image selection](../../cmake/sunstone-image.cmake)

`ss_ssh_serve` submits the application's port, buffer sizes, command
descriptions and login policy. It returns 1 when the owner accepts the
configuration. The owner subsequently creates the server and posts the
listen request. `net` on the USB console reports the startup stage, the TCP
port and any failure. `SSH listening` records a successful bind, and `net`
also reports whether Wi-Fi has an address. TCP keeps the listening socket
through reassociation. Clients must reopen connections that ended during the
drop. The SSH log records when the service runs out of memory admitting a
connection.
[Service declaration](../../include/sunstone_ssh.h) ·
[Startup path](../../apps/os/ssh.c)

The network owner advertises `_ssh._tcp` after listening. Its DNS-SD record
contains the name, the queue epoch if applicable and the SSH host key
fingerprint. Bench tools match the epoch and verify the key against the
advertised fingerprint before passing the key to OpenSSH. The local network
provides the authenticity of the discovery response. Current queued
interactive sessions remain active after logout until an explicit stop or
the runner's deadline. Card-boot sessions use the resident lifecycle.
[Bench and card setup](board-setup.md)

## 3. The protocol subset

| Layer | Implemented | Refused or not offered |
| --- | --- | --- |
| Transport, RFC 4253 | Version exchange; binary packets up to the declared receive budget, which must hold at least 35,000 wire bytes (section 6.1); `KEXINIT`, key exchange, `NEWKEYS`; rekeying at the peer's request, and by the server at 2^31 packets in either direction, so that the 32-bit sequence number never wraps under one key (RFC 4344 section 3.1); `IGNORE`, `DEBUG`, `UNIMPLEMENTED`, `DISCONNECT`; strict key exchange (`kex-strict-s-v00@openssh.com`, OpenSSH `PROTOCOL` 1.10) | Compression; any algorithm below that is not listed |
| Key exchange | `mlkem768x25519-sha256` (draft-ietf-sshm-mlkem-hybrid-kex), offered first; `curve25519-sha256` (RFC 8731), also under its older name `curve25519-sha256@libssh.org` | Diffie-Hellman groups, NIST curves, other post-quantum hybrids |
| Host key | `ssh-ed25519` (RFC 8709) | RSA, ECDSA, certificates |
| Cipher | `chacha20-poly1305@openssh.com` | AES-256-GCM, CBC and CTR modes, separate MACs |
| Authentication, RFC 4252 | `none` (answered with the method list), `publickey` with `ssh-ed25519` keys, including the query without a signature (`PK_OK`) | Passwords, keyboard-interactive, host-based |
| Connection, RFC 4254 | `session` channels with `pty-req`, `window-change`, `env` (accepted and ignored), `shell`, `exec`, `subsystem sftp`, `signal`, `exit-status`, per-channel windows | X11, agent forwarding, local and remote TCP forwarding |
| SFTP | Version 3 with `limits@openssh.com` and `posix-rename@openssh.com` | Later versions and other extensions |

Strict key exchange closes the prefix-truncation attack on ChaCha20-Poly1305 (CVE-2023-48795): when both sides offer
it, each resets its packet sequence numbers at `NEWKEYS` and disconnects on any unexpected message during the first
exchange. OpenSSH offers it since version 9.6.

The transport uses the cipher's integrated authentication. The separate MAC name list in
`KEXINIT` includes `hmac-sha2-256` for protocol compatibility.

## 4. Algorithms and the code that computes them

| Function | Algorithm | Code |
| --- | --- | --- |
| Key agreement | X25519 (RFC 7748) | Monocypher `crypto_x25519` |
| Host key signature, user key verification | Ed25519 with SHA-512 (RFC 8032) | Monocypher `crypto_ed25519_sign`, `crypto_ed25519_check` |
| Exchange hash and key derivation | SHA-256 (FIPS 180-4) | `storage_digest` |
| Cipher | ChaCha20 with a 64-bit nonce, and Poly1305 (RFC 8439 primitives, OpenSSH's construction) | Monocypher `crypto_chacha20_djb`, `crypto_poly1305` |
| Key agreement, hybrid | `mlkem768x25519-sha256`: ML-KEM-768 (FIPS 203) encapsulation combined with X25519; K is SHA-256 of the two shared secrets, sent as a string | libcrux's portable ML-KEM-768 (`third_party/libcrux-mlkem768`), wrapped by `network/ssh/ssh_mlkem.c` |
| Random bytes | Hash_DRBG with SHA-256 seeded from the TRNG (section 5); a ChaCha20 keystream with fast key erasure in the engine, fed from it | New: `network/ssh/ssh_drbg.c`, `network/ssh/ssh_crypto.c` |
| Comparison of tags and keys | Constant time | Monocypher `crypto_verify16`, `crypto_verify32` |

Libcrux supplies the portable ML-KEM-768 implementation from OpenSSH 10.2p1.
The source and license are in
[`third_party/libcrux-mlkem768`](../../third_party/libcrux-mlkem768/).
Monocypher 4.0.2 supplies the curve and cipher primitives. Its archive is
pinned in [`sources.lock.json`](../../sources.lock.json) and the build uses the
BSD-2-Clause license option. [Build](../../cmake/sunstone-os-core.cmake)

ChaCha20-Poly1305 is the only implemented cipher. If a bulk-transfer
measurement identifies CPU time as the limit, compare an AES-256-GCM
implementation on the CPU's AES and PMULL instructions under the same link,
storage and workload conditions.

## 5. Randomness and the host key

The server needs random bytes for its ephemeral X25519 key in each key exchange, for the 16-byte cookie of each
`KEXINIT`, for packet padding, and once for the host key. Ed25519 signatures are deterministic (RFC 8032 section
5.1.6), so signing needs none.

- **Generator.** Hash_DRBG with SHA-256 (NIST SP 800-90A Rev. 1 section 10.1.1, `network/ssh/ssh_drbg.c`), checked
  against NIST's published vectors (`checks/ssh-kat.c`). The service seeds it before the server starts and reseeds it
  at each accepted connection; the engine draws 32 bytes from it before each key exchange into its own ChaCha20
  generator with fast key erasure, which makes the padding and cookies.
- **Sources.** Each source is stated with what it is credited:
  - The CE's TRNG: 32 bytes per seed, taken from the CE owner's reservoir (`apps/os/ce.c`). It is the one source
    the seed relies on. It is unqualified, so its min-entropy is unknown (section 1, Entropy).
  - Timer jitter: the 24 MHz counter's increments across 512 short memory walks, hashed into the seed's entropy input.
    It is not assessed (SP 800-90B), so it is credited with none. It is mixed in so that a fault that makes the TRNG
    repeat its output does not alone make the generator's state predictable.
  - The counter's value and the count of seeds taken, credited with none. They form the instantiation's nonce and each
    reseed's additional input, so two seeds from equal TRNG bytes still differ.
- **What an unqualified source means for the keys.** The generator adds no entropy; its output is as unpredictable as
  the TRNG bytes behind it, and no more. A weak host key lets a peer on the network impersonate the board to a client
  that trusts that key; weak ephemeral keys expose the sessions an observer recorded, including past ones. A host key
  made while the TRNG is unqualified is replaced once it is qualified, and clients see one host-key change.
- **Card identity.** A service declared with `card_identity` uses the 32-byte Ed25519 seed in
  `/sunstone/ssh/host_key`. On first boot the SSH owner seeds its generator from the sources above
  and draws the host seed. It writes the seed to a temporary file in the same directory, closes it
  to flush its contents, and renames it before accepting connections. An existing seed of the wrong
  length or a read error refuses startup. A later boot uses the saved seed without writing a new key.
  The owner can pin the public key in `known_hosts`.
- **Existing cards.** If the new identity directory is absent, a card with the original `/ssh`
  directory uses its provisioned `host_ed25519` and `host_ed25519.pub` pair. The service checks the
  derived public key against both OpenSSH files. An application that passes login keys in memory
  (`authorized_keys` in `struct ss_ssh`) uses an ephemeral host key.

## 6. Authentication

SSH accepts only public keys. For each authentication request in card mode, the storage worker reads
`authorized_keys` from the selected identity directory. Its FAT32 cursor works even when clients hold all
file descriptors. SSH wipes and releases the file buffer after checking the key. A missing, empty or
unreadable file grants no login. The board test image selects card mode unless the run supplies login keys as an
input file under `/input/`.

At mount, the [storage service](../../apps/os/volume.c) identifies both SSH directories by their FAT32 clusters.
This protects the private key through SFTP and shell file commands, including case variants and FAT
short aliases. A legacy card also serves its public companion file. To update login keys over SFTP, upload `authorized_keys.part-N` with a
numeric suffix in the selected identity directory and rename it over
`authorized_keys`. An interrupted upload leaves the live file intact.

- **Format.** OpenSSH's `authorized_keys` lines: an optional options field, the key type, the base64 key and a
  comment. Only `ssh-ed25519` lines grant access.
- **Lines with options are refused, not ignored.** An option such as `from=` or `command=` restricts the key. Ignoring
  it would give the key more access than its owner wrote, so a line with options grants nothing and the server
  records that it skipped it. Supporting `command=` is a later decision.
- **The user name** is accepted whatever it is; there is one user, and the key decides.
- **Signature check.** The signed data is the session identifier, the request fields and the public key, as RFC 4252
  section 7 specifies; the key must match a line byte for byte, and `crypto_ed25519_check` must accept the signature.
  A failure counts toward the connection's limit of attempts (section 7).

## 7. Resource model

Every connection and channel is an object allocated when it opens and freed when it closes. No table has a fixed
number of entries; memory is the bound, as [the unified memory design](unified-memory.md) requires. The sizes come
from the configuration the application declares, or from protocol limits:

| Memory | Size | Source of the size |
| --- | --- | --- |
| TCP rings of a connection | The application's `tcp_buffer_bytes` per direction | `ssh-shell` declares 187,500 bytes per ring from its 300 Mbit/s target and the measured 5 ms round trip. TCP allocates both rings when the connection opens and refuses the open if either allocation fails. [Application budget](../../apps/ssh-shell/main.c), [TCP allocator](../../network/tcp/tcp.c) |
| Pending TCP opens | The application's `pending_opens` | One for the sequential `ssh-shell` fixture. The charge lasts from the start of the TCP handshake through the socket accept queue. [Listener declaration](../../include/sunstone_ssh.h), [TCP listener](../../network/tcp/tcp.c) |
| Input buffer of a connection | The declared `packet_bytes`, including the length field and authentication tag | 35,000 wire bytes by default, the mandatory receive capacity in [RFC 4253 section 6.1](https://www.rfc-editor.org/rfc/rfc4253.html#section-6.1). The transport guard uses the allocated capacity. [Transport](../../network/ssh/ssh_transport.c) |
| Payload buffer of a connection | The input size plus 36 bytes | A signed authentication request can prepend a 32-byte session identifier with its four-byte string length (RFC 4252 section 7) |
| Output queue of a connection | Declared `out_bytes`, at least two packets of the supported outgoing size | An output packet can wait while the server generates a reply |
| Shell line | Declared `line_bytes`, default 4 KiB | The longest command line a shell takes |
| Key-exchange state | About 300 bytes, freed after `NEWKEYS` | X25519 keys, the exchange hash input |
| Channel receive window | Declared `channel_window`, at least two complete requests when SFTP is enabled, because the window is returned by halves | The window is space the server has allocated for data (RFC 4254 section 5.2) |
| Channel object | One object per channel | Holds the channel's state and its command |

The channel advertises the smaller of its receive window and the transport
receive buffer minus 289 bytes. This reserves four length bytes, one padding
count byte, up to 255 padding bytes, a 16-byte authentication tag and 13
extended-data header bytes. Outgoing packets stay within the 32,768-byte
payload size that RFC 4253 section 6.1 requires peers to receive.
[Channel sizing](../../network/ssh/ssh_channel.c), [Transport framing](../../network/ssh/ssh_internal.h)

- **Copies.** An outgoing SFTP read goes from the file provider to the SFTP reply buffer, the channel payload
  buffer, the transport output queue and the TCP transmit ring. Incoming bytes cross the receive ring, transport
  input, channel input and SFTP request buffer, with compaction when the transport retains trailing bytes.
  ChaCha20 and Poly1305 each traverse the bulk packet. [Channel copies](../../network/ssh/ssh_channel.c),
  [Transport buffers](../../network/ssh/ssh_transport.c), [SFTP buffers](../../network/ssh/ssh_sftp.c)
- **Channels do not block each other.** Each channel's window is space its consumer already holds, so a packet for a
  channel is always taken from the TCP ring when it arrives, and a stalled channel holds back only its own peer.
- **Connection admission.** TCP limits pending opens. After accept, connection
  allocation is limited by available memory. The engine defaults to a
  120-second login grace period and six failed authentication attempts.
  [Acceptance](../../apps/os/ssh.c) · [Engine defaults](../../network/ssh/ssh_transport.c)

## 8. The connection layer: shell, exec, SFTP and forwarding

### Channels run commands from one table

There are no processes. A **command** is a name with a handler; the shell's command line and an `exec` request both
name one. The SSH server table includes OS commands and commands registered by the
application when it starts the service. A channel that runs a command has an input stream, an output stream and an exit status, which
reach the client as channel data and `exit-status` (RFC 4254 section 6.10).

- **Built-in commands** run in the SSH owner task. Each is a step function: it runs until it has
  written what the channel's window allows or has nothing more to do, and is called again when the window opens, input
  arrives or its deadline passes. The engine provides `help`, `echo`, `cat` (stdin to stdout), `uptime`, `sleep`
  and `exit`. A build with `SUNSTONE_SSH_PROFILE` adds `stats` for the previous connection's transfer and wait
  times. A server that serves files also accepts `ls [PATH]`, `cat FILE...`, `mv FROM TO`, `rm PATH...`,
  `mkdir PATH...` and `rmdir PATH...` on the SFTP volume. A file error writes the path and reason to stderr and
  exits with status 1. [Built-ins](../../network/ssh/ssh_commands.c) · [Board commands](../../apps/os/ssh.c)
- **Application commands** run in the application's own task, on its cores. Their channel is a pair of rings with the
  socket protocol of `network/sockring.h`: the SSH task is the kernel side and the application's task the other. An
  application command reads and writes the channel through the stream API.
  A robot controller can call a registered `arm-status` command or read
  `telemetry` over SSH. Motion control and deadline enforcement stay in the
  local application.

### Application commands run on the application's cores

An application registers command names, help text, usage and optional
private-input subcommands with `ss_ssh_serve`. The service copies the
metadata. A registered name can override a built-in over SSH. The USB
console has its own table and does not dispatch application commands.
[Application command API](../../include/sunstone_ssh.h)

A worker calls `ss_ssh_accept` with a deadline and 64-byte-aligned read-write
memory sized by `SS_SSH_RUN_BYTES`. Accept supplies the command's index and
argument vector. The worker keeps the memory available through `ss_ssh_exit`. The service
keeps the argument vector valid for that period. Reads and writes can return a partial
count or zero. Use `ss_ssh_state` to distinguish drained input, interrupt and
disconnect, and `ss_ssh_wait` to wait for input or room with a deadline.
The service checks published ring indices before using them.

The channel window and worker rings bound the bytes in flight. The output
ring lets the worker write while the service waits for space in the client
window. On a terminal, the service writes CR LF for a line feed. Application
and service tasks use notifications when a waiting peer can make progress.

A standalone command can wait until a worker accepts it or the channel
closes. A pipeline reserves the workers it needs before opening
redirections. If intake is busy, the shell releases the reservations
without starting the pipeline.

The SSH owner drains application output before closing the channel and
reporting status on normal completion. On disconnect it calls the command's
stop hook and wakes an accepted worker. The worker still calls
`ss_ssh_exit` to release the run. A pending run with no worker is freed on
close. Ctrl-C or a client `INT` sets the interrupt flag for the worker to
handle. The `relay` example shows how to handle partial I/O and report status
on EOF, interrupt and disconnect. [Example](../../apps/ssh-shell/main.c)

### The shell runs stream commands

The line editor supports backspace, Ctrl-U, Ctrl-C, history, completion and Ctrl-D on an empty line.
A terminal gets echo and CR LF output. A nonterminal channel accepts lines as sent.
The shell and SSH exec share a parser with the USB0 console. The local
console has no editor, stdin, file service or application command registry.
SSH supplies file commands and redirection when its file service is enabled. [Editor](../../network/ssh/ssh_editor.c) ·
[Parser](../../network/ssh/ssh_shell.c) · [Tokens](../../network/ssh/ssh_token.c)

Each shell channel owns its working directory, draft line and history. Up/down recall earlier lines and restore
the draft when the user moves past the newest entry. Tab completes a command name at a command position, a registry
name for an object argument, or a card path relative to the current directory. It inserts the common quoted prefix
and lists the alternatives on ambiguity. History uses the session's declared history bytes and evicts whole lines.
Exec requests start at the served root. Closing a channel discards its history.

```text
list      = pipeline { (";" | "&&") pipeline } [ ";" ]
pipeline  = command { "|" command }
command   = word { word | ("<" | ">" | ">>") word }
```

Single and double quotes group literal bytes, including empty arguments. Outside quotes, backslash quotes the
next byte. Recognize the longest unquoted operator first, even adjacent to a word. There is no expansion step.
Parse the whole line before opening files or running commands. Reject missing operands, unclosed quotes and two
sources for one input or sinks for one output. A pipe connects stdout to the next stdin. Stderr stays on the
channel. The pipeline returns its last stage's status, including a failed final file flush or close. Lists run left to right. `&&` runs the next pipeline on
success and `;` runs it after either status. For example, `cd /logs && cat boot.txt | cat` reads the file only
after changing directory succeeds.

Each stage's stdin and stdout bind to a channel, pipe or file endpoint. A pipe edge is **one byte ring**. The producing
stage reserves writable spans and commits bytes. The consumer peeks those same spans and consumes them. Wrap can
split a span in two. This adds the ring storage and index updates, with no forwarding task, intermediate payload
copy or separate socket. A single command still writes directly to the channel. Existing read/write calls wrap the
span operations for commands that copy bytes themselves. Terminal translation happens only at the outer channel.
[Command operations](../../network/ssh/ssh_session.c) · [Ring spans and wait handshake](../../network/sockring.h)

Allocate edges at pipeline admission from the endpoints' declared byte requirements. An edge satisfying two
minimum capacities takes the larger one. The SSH service takes rings used by built-ins and the interpreter from
the unified memory ledger. For an edge that an application reads or writes, the memory service maps the
reservation into the application's address space and holds it until the last endpoint releases it. An application
run uses that edge directly in its existing read/write API. Validate peer indices before using a span. A single application command keeps its existing queue. For a pipeline, reserve its application
acceptors and interpreter together before starting stages. Waiting `ss_ssh_accept` calls supply application ring
sizes. If admission cannot supply all workers, release the reservations and report busy. A single worker cannot drain its own blocked upstream command.

The SSH task steps ready built-ins while other tasks wait or run. A stage retains its offset even within a formatted row and yields on
empty input, full output, a pending owner request or an absolute deadline. Apply fair service across ready
channels. Producer close supplies EOF after buffered bytes drain. Early consumer close wakes the producer with
a broken pipe. Ctrl-C interrupts the entire pipeline (status 130) and cancels the rest of the line. In a standalone
Python invocation it raises a catchable `KeyboardInterrupt`. At the friendly prompt it discards the interrupted
draft and preserves subsequent keystrokes. Disconnect
calls each live stop hook once, closes endpoints and frees each ring after its last user releases it.

| Commands | Data source or action |
| --- | --- |
| `info [path]` | Enumerates typed objects or shows the named object, including application-published fields. |
| `ps`, `top` | Task inventory and per-core task/CPU/IRQ counters. `ps` lists the current inventory. `top` computes deltas for its own interval; `top -n 1` is one sample. |
| `free`, `lsdev`, `lsusb` | Memory ledger and heap, linked devices and accelerators, and live USB attachment descriptors, respectively. |
| `sensors`, `clocks`, `rails` | Thermal policy values and freshness, last verified clock values and rail records. These commands only read. |
| `rt`, `irqs`, `accel` | Per-core wake maxima, jitter and misses for measured paths, IRQ counts by core and ID, and busy-time deltas for GPU, NPU, video and DMA engines. |
| `net`, `wifi`, `bt` | `net` and `bt` print the interface, socket and controller registry rows. `wifi` prints the station's network name, signal, channel, expected link rate, address, time online, reconnect and failure counts, or why it is not online and what to run, from the radio owner's record (`apps/os/wifi-status.c`); over SSH it also scans, lists, joins and forgets networks, and `bt` also reports the controller and pairs devices; `locale` and `hostname` show and set the locale and the board name; the locale's territory selects the Wi-Fi radio rules, so it must be where the board is, not only a language preference. The board commands (`apps/os/ssh-settings.c`) are on every image that serves SSH, whatever its application, except `bt`, which is only on an image that links `apps/os/ssh-bluetooth-settings.c` (the `ssh-shell` image), because that file also defines the image's BLE declaration, which an application with its own cannot share: the service declares them beside the application's commands and runs them in a task of its own (`ssh-settings`), because they wait for the card, the radio and, for a password, the client's input, which a step in the SSH task must not. An application command of the same name replaces one. Every command answers `help`, `-h` and `--help`, and `help NAME`, with its usage line (`struct ssh_command usage`); a command that refuses its arguments prints the same line on standard error and exits 2. A file named `help` is spelled `./help`.  `ping` posts an asynchronous ICMP echo request to the network owner. `nslookup` uses the owner's resolver. Both return request results to the invoking command. [Network API](../../network/net.h) |
| `dmesg`, `log -f`, `watch INTERVAL COMMAND` | Retained boot and runtime log, a private follow cursor, or a repeated command on an absolute deadline. A slow iteration skips elapsed periods. `watch` releases a completed iteration's resources before starting another. |
| `ls`, `cd`, `pwd`, `cat [file]`, `mkdir`, `mv`, `rm` and file redirection | Use the channel's working directory and the storage worker's file adapter. Normalize `.` and `..` within the served root as SFTP does. Directory completion needs an owner directory iterator. Open `<` for reading, `>` for create/truncate and `>>` for create/append. Report open, flush and close errors. Queue card operations on the storage worker under the volume's write fence. |
| `python`, `python path.py`, `python --raw` | Optional interpreter task with the same command streams. File scripts use the card, and the `sunstone` module reads the registry. |
| `help`, `echo`, `cat` without a path, `uptime`, `sleep`, `stats`, `exit`, `reboot` | Command table, arguments, stdin, monotonic clock, command deadline, SSH profile, channel status, or an explicit supervisor request, respectively. `reboot` boots the card again, `reboot usb` returns to the USB loader and `halt` stops the board's work, each through the OS's one stop (`stop_step` in `apps/os/ssh-info.c`); over SSH they need a serving SSH service that is not stopping (`os_ssh_restart_allowed`). |

`cd`, `exit` and `reboot` act on a shell or board. Run them only when the pipeline contains one command.
File commands use the card volume and directory iterator supplied at server creation. [Board service](../../apps/os/ssh.c) · [Registry and qualification stages](system-information.md)

### SFTP

The `sftp` subsystem (`network/ssh/ssh_sftp.c`) implements version 3 over the file queue that the server's
declaration supplies (`struct os_file_ops` in `include/sunstone_file_request.h`), which the shell's file commands use
too: open, read and write at an offset, close, stat, a directory listing, remove, mkdir, rmdir and rename, with POSIX
meanings and negated `errno` results. A request submits one file operation at a time and returns to the server's task,
which serves the other logins until the operation has its result. A server declared without a queue refuses the
subsystem. The host check serves a directory through POSIX calls with the board's rules, and a FAT32 disk image
through the board's own file code (`checks/ssh-linux.c --card`); with `--file-ms` each operation takes that long.

The volume is the storage service's ([SD card](../sd-card.md#the-storage-service), `apps/os/storage.c`): it mounts the
card's FAT32 partition when the OS starts, under the write fence from the card's MBR, and recovers a dirty volume there. SSH
uses it and does not own it. With `files` nonzero (`include/sunstone_ssh.h`) the service serves the volume; every open
is served at once, and a writer's flush buffer is the storage service's (it grows with the file, up to `SS_FILE_WRITE_BUFFER_BYTES`). Without a
volume the service serves no files, unless its identity is on the card, when it serves nothing.

The storage worker serializes requests from SFTP, shell commands, Python,
settings and the application. It reads authorization through a separate
FAT cursor. It also reads the host identity and publishes a new seed on
first boot when a writable card has no saved identity. The SD owner carries out
each card request. A common allocation-unit write takes 0.35 to 0.75 s. `ss_ssh_stop` closes the connections, which
closes their files, and the listening socket; the volume stays mounted until the OS stops.

| SFTP | Board file service | Gap |
| --- | --- | --- |
| `OPEN` for reading, `READ` at any offset, `CLOSE` | `ss_open`, `ss_lseek`, `ss_read`, `ss_close` | None |
| `OPEN` with `CREAT`, `TRUNC` or `APPEND`, `WRITE` at the file's end | `ss_open`, `ss_write` | A `WRITE` elsewhere gets `SSH_FX_OP_UNSUPPORTED`, since writable files are append-only |
| `OPEN` for writing an existing file without `TRUNC` or `APPEND` | A new file beside it, renamed over it at `CLOSE` by `ss_rename` | None for sequential writes; see below |
| `STAT`, `LSTAT`, `FSTAT` | `ss_stat`, `ss_fstat` | Size and type; no times. Permissions are reported as `0644` for files and `0755` for directories, the access the server grants |
| `SETSTAT`, `FSETSTAT` | Size only | A size equal to the current size succeeds; any other size, and permissions, owners and times, get `SSH_FX_OP_UNSUPPORTED` |
| `REMOVE`, `MKDIR`, `RENAME` | `ss_unlink` (a directory gets `EISDIR`), `ss_mkdir`, `ss_rename` | Rename of files within one directory only (`EXDEV` otherwise); a rename onto an existing name fails, as version 3 requires |
| `posix-rename@openssh.com` | `ss_rename` | The same limits; an existing target is replaced atomically, as `rename(2)` does and OpenSSH's `sftp rename` asks for |
| `OPENDIR`, `READDIR` | `ss_opendir`, `ss_readdir` | None; names are the long names, a character beyond ASCII shown as `?` |
| `RMDIR`, `REALPATH` | `ss_rmdir`, which removes an empty directory only; path normalization in the server | None |

OpenSSH 10's `scp` and `sftp put` open an existing destination for writing without `TRUNC`, write it from offset 0,
and set its size to the bytes written before closing. An append-only file cannot take those writes, so the server
writes them to a new file named after the destination with `.part-N` appended, the first such name not in use. At
`CLOSE` it copies the original's bytes beyond the new file's end, unless the client set the size to the bytes
written, and closes the new file, which the storage service then renames over the original. The service knows the
file is a replacement from its `OPEN`, so it also removes it when the connection ends before `CLOSE`, or the OS stops,
and the original stays as it was.

Paths are normalized before they reach the file interface: `.` and `..` are resolved and `..` stops at the served
root. Requests are served one at a time in arrival order, and a reply is written completely before the next request is
read. A read or write carries at most 32 KiB, the size OpenSSH uses and the server advertises in the
`limits@openssh.com` extension; a request and a reply each fit a 33 KiB buffer. Each SFTP channel's receive window is
at least two full packets, so a whole request always fits.

### Forwarding to the board's sockets

Local TCP forwarding remains unimplemented. It would let a development
host reach an application listener through SSH after the public
application socket API supports listening.
[Network stack](network-stack.md#8-stages)

### USB0 console and developer tools

`tools/sunstone.py usb --port P run 'wifi status'` runs one command of up to
256 encoded bytes and returns its exit status. `log` shows retained
milestones for card mount, Wi-Fi association, address assignment and SSH
listen. Use finite samples such as `top -n 3` for a driven capture.
Continuous diagnostics need an active host. `log -f` is available over
SSH. The USB console is a framed diagnostic channel without terminal
editing or interactive input. [Console protocol](../usb.md#the-os-host-channel-and-console)

The host takes the port lock and resets the channel before submitting a
command. The USB owner sends output pages and a final status. While a
command runs, the host renews its output request after a one-second wait.
After about two seconds without a request, a running command can time out
with status 124 when the console task next checks the deadline. Channel
reset or disconnect cancels the command at its next cancellation check.
These checks do not interrupt a synchronous storage or radio call already
in progress. [Console task](../../apps/os/console.c) ·
[USB owner](../../apps/os/usb0.c) · [Host client](../../tools/usb0_console.py)

`tools/sunstone.py usb setup` can save a name, locale, Ed25519 login key
and Wi-Fi profile on a writable mounted card. Only the local console
registers the setup handler, and only when the image links it. The CLI
derives the Wi-Fi PMK on the host and sends one command per setting. Each
setting reports its own result. Wi-Fi persistence precedes the request to
apply the change, so a saved profile can take effect when the network next
starts. A later failure leaves the earlier completed writes in place.
[Setup handler](../../apps/os/console-setup.c) ·
[Host CLI](../../tools/sunstone.py)

Use `tools/sunstone.py boards` to list the LAN services, and
`tools/sunstone.py ssh --port P` to start a queued bench login with an
admitted Wi-Fi profile. Use plain OpenSSH, `sftp` or `scp` on a resident
board. When MicroPython is enabled, `tools/mpremote_ssh.py HOST` connects
upstream `mpremote` to `python --raw` over an SSH exec channel without a
remote PTY. [Board setup](board-setup.md) ·
[MicroPython bridge](../../tools/mpremote_ssh.py)

## 9. The real-time cores

The SSH owner and the network owner can wake each other across cores. A
command may also wake the application worker that services it. Encrypting
and hashing SSH packets use cached CPU memory. Network rings, file buffers
and application pipes still compete for shared cache and memory bandwidth.

Report the CPU time per MiB for the SSH, network and storage tasks with
their effective affinities. Compare offline or idle-network baseline runs
against sustained upload and download with the same real-time workload.
Record worst busy wake and the first wake after transfer starts using the
existing latency criterion. The smaller registry workload has separate
evidence. [Scheduler limits](../status/scheduler.md#known-limits) ·
[Board status](../status/ssh.md)

## 10. Host testing against OpenSSH

`checks/ssh.py` builds the engine with Monocypher and the storage digest under AddressSanitizer and
UndefinedBehaviorSanitizer, with a host driver (`checks/ssh-linux.c`) that serves it on a TCP socket of the loopback
interface. The host's OpenSSH client connects with key pairs and a `known_hosts` file made in the check's output
directory. This tests the SSH protocol against OpenSSH; the SunstoneOS TCP's agreement with Linux on the wire is
tested separately by `checks/net-tcp-linux.py`. The check covers:

- known-answer tests (`checks/ssh-kat.c`): FIPS 180-4's SHA-256 example, RFC 7748 section 5.2 (X25519), RFC 8032
  section 7.1 test 1 (Ed25519, and the check refusing an altered signature), RFC 8439 appendix A.1 test vector 1
  (ChaCha20) and section 2.5.2 (Poly1305), RFC 4251 section 5's mpint examples, and the generator's key erasure;
- the shell through a terminal (`ssh -tt`): `help`, quoted words, backspace, Ctrl-C of a running `sleep`, and `exit 3`
  ending the session with status 3;
- exec: output, status 127 and a message on standard error for an unknown command, and 16 MiB through `cat`
  compared byte for byte, once with OpenSSH's default key-exchange limit and once with a re-exchange every MiB;
- SFTP with OpenSSH's `sftp` and `scp`: a directory made, 20 MB uploaded, listed, downloaded, renamed and removed,
  and an existing file replaced by a shorter and then a longer one. A small SFTP client in the check covers what
  OpenSSH's clients never send: a partial overwrite that keeps the original's tail, a connection that ends mid-write
  (the original is kept and no new file is left), a write away from the file's end, and `..` above the root;
- refusals: a key granted only by a line with options, a key removed from `authorized_keys` since the previous
  connection (and one added), a bit flipped on the wire (the server disconnects with `MAC_ERROR`), and a peer that
  sends its version and nothing more (closed at a 1 s grace time).

Separate host checks exercise command worker admission, USB command replies and the cable setup handler.
[Admission](../../checks/ssh-admission.py) · [USB replies](../../checks/usb0-host-reply.py) ·
[Setup handler](../../checks/ssh-info.py)

## 11. Stages

The table maps the delivery stages to their board scope and remaining
checks. The test runner finds the board using the DNS-SD queue identity.
The board test client supplies a public login key as a run input. The
[evidence records](../evidence/ssh.jsonl) give the exact inputs and limits.

| Stage | Capability | Board scope or remaining check |
| --- | --- | --- |
| 2 | Shell, exec and Ed25519 login | The Wi-Fi fixture ran `help`, `echo` and `uptime` in a PTY. Exec returned 0, 127 and 5 for a success, an unknown command and an explicit exit. A 1 MiB `cat` round trip returned intact. |
| 3 | Hybrid key exchange | OpenSSH negotiated `mlkem768x25519-sha256` while running the shell and exec fixture. |
| 4 | Application commands | `relay` returned 8 MiB intact and exited 7. Ctrl-C returned 130. Disconnect released the run and the next invocation completed. |
| 5 | SFTP, SCP and shell files | The fixture verified FAT32 create, list, upload, download, replace and remove, with clean card retirement. |
| 5b | Provisioned host and login keys | The legacy public host key on the card matched the presented key. Replacing the authorization changed the next login and reopening preserved the identity. |
| 6 | Bulk transfer under real-time load | Measure SFTP goodput, CPU time per MiB and worst busy wake against an idle-network baseline. Evaluate AES-256-GCM only if the service CPU time warrants it. |
| 7 | Local forwarding | Pending a public application listener and a board use that requires forwarding. |

The next board milestone joins the cable and network workflows on the
current OS image. Provision over USB without an existing network, use
`log` and `wifi status` to distinguish startup phases, then authenticate
with the installed key. Interrupt a relay and an SFTP replacement during
normal device activity. Confirm the next login and run, the original file,
and clean OS retirement.

## 12. Work owned elsewhere

The [network stack's public application sockets](network-stack.md#8-stages)
would supply a local listener for future SSH forwarding. The
[radio status](../status/radio.md) covers the entropy source and network
qualification.

## 13. Decisions

- Use OpenSSH's Ed25519 public-key format. A provisioned card key supplies
  the host identity when configured.
- Keep settings and file transfers on the storage service's existing FAT32
  path and single SD owner.
- Link SSH only for images that use it. Keep the diagnostic shell available
  over USB0 before network startup.
- Retain upstream cryptographic primitives and the current interoperable
  cipher while measuring the sources of transfer and real-time cost.
