# An SSH server for SunstoneOS

Status: **the engine's transport, public-key authentication, shell, exec of built-in commands and SFTP are
implemented and host-tested against OpenSSH 10.2 (`checks/ssh.py`), with the hybrid key exchange
`mlkem768x25519-sha256` offered first. The board's SSH service, the network calls it makes
and the radio's serve stage are implemented; stages 2 to 4 are board-tested with the `ssh-shell` image over Wi-Fi
([status](../status/ssh.md)).** The [stages](#11-stages) say what remains.

The server gives three uses, in this order of delivery:

1. an interactive shell on the board;
2. file transfer with SFTP, which OpenSSH's `sftp` and `scp` both use;
3. remote control by another computer, such as a robot's main computer: exec requests, and TCP forwarding to the
   board's own sockets.

It implements the SSH transport, authentication and connection protocols (RFC 4253, RFC 4252, RFC 4254) with one key
exchange, one host-key type, two ciphers and public-key authentication only. OpenSSH 10.2 on the development host is
the interoperability reference. Paths beginning `net:` are in the network task's files as they stand on the branch that
moves the board's Wi-Fi network onto [the SunstoneOS TCP](../network-tcp.md); every other path is in this tree.

## 1. What exists

### The TCP and its sockets

- **The TCP** (`network/tcp/`, [the TCP](../network-tcp.md)) has passive open: `stcp_listen` and `stcp_accept`
  (`network/tcp/tcp.h:93-95`) with a listen backlog. Its sockets are two rings indexed by sequence number. The reserve,
  commit, peek and consume calls (`tcp.h:103-110`) give in-place access in at most two parts, so a sender can encrypt
  straight into the TX ring. BBR is the default congestion control ([the BBR design](tcp-bbr.md)).
- **The network task** owns every socket and runs in the radio owner. The board's network build places that owner
  on core 5. The task opens listening sockets with `net_tcp_listen` and accepts with `net_tcp_accept`. An
  application reaches a socket through a shared page and two rings. The side that waits sets a flag, and the other
  side wakes it when the flag is set. [Network API](../../network/net.h) · [Build placement](../../cmake/service-mask.cmake)
- **What a server needed, and now has.** The task woke one client task for every socket, and sockets were opened only
  by the radio owner on a request word from that one client, which connects and never listens
  (`apps/os/board-radio.c` `owner_serve`). Three additions serve an OS service ([section 2](#2-layers-and-placement)): a
  socket names the task its wake goes to (`net_sock_set_app`, `network/net.h`), the radio owner performs an OS
  service's calls (`struct sunstone_net_call`, `include/sunstone_net.h`), and the radio's serve stage keeps the
  network up after its address stage. The application socket interface is still stage 4 of
  [the network stack](network-stack.md#8-stages).

### Cryptography

- **No X25519, Ed25519, ChaCha20, Poly1305 or SHA-512 exists in the tree.** OpenSSL 3.5.9 is pinned for WPA3 SAE, but
  it is configured with `no-ecx no-chacha no-poly1305` (`cmake/openssl.cmake:14-25`) and is built only for the host
  model of the radio network, not for a board image.
- **SHA-256** exists in portable C with no OS dependency (`drivers/storage/storage_digest.c`,
  `include/a733_storage_digest.h:5-9`), with an optional path that uses the CPU's SHA-256 instructions
  (`a733_storage_digest.h:10-14`).
- **The crypto engine (CE)** hashes (MD5, SHA-1 to SHA-512, SM3), computes HMAC and runs AES in ECB, CBC and CTR through
  `ss_ce_hash` and `ss_ce_cipher` (`include/sunstone_ce.h`); GCM is not offered. The CE owner (`apps/os/ce.c`) runs a call
  as engine tasks and wakes the caller on INTID 200. Its board-qualified scope is none (`docs/status/security.md`).
- **The CPU's own instructions.** `ID_AA64ISAR0_EL1` reads 0x100010211120 on all eight cores
  (`docs/hardware/a733-facts.json`, `cpu.id_aa64isar0_el1`): AES is 2, so the AES and the 64-bit polynomial multiply
  (PMULL) instructions are present, and SHA2 is 1, so SHA-256 is accelerated and SHA-512 is not. Every task saves the
  SIMD registers on a context switch (`configUSE_TASK_FPU_SUPPORT 2`, `include/FreeRTOSConfig.h:71`).

### Entropy

The only source is the CE's true random number generator (TRNG), whose 32-byte blocks are conditioned by SHA-256 in
the engine. Its status is **board-tested, unqualified** (`docs/status/radio.md:18`): it delivers 32 bytes in about
4 ms on the board, but its health tests run at hardware defaults and nothing characterizes the source
(`docs/security-engines.md`, "Raw entropy access remains a reference gap"), so "no production key may come from it" (`docs/status/radio.md:10`). The CE owner holds
a 256-byte reservoir that any task may take from, all or nothing (`os_ce_entropy_bytes`, `apps/os/ce.c`); the SSH
service takes its seeds from it directly and is notified after each refill. No
generator for other services exists; the lwIP random function is an xorshift generator (`network/net_lwip.c:77`) and
must not be used for keys.

### Shell, tasks and the application

- **The shell has two transports.** The shell (parser, dispatcher, built-ins, pipes and a session with its output)
  is in every OS image with the OS's command table (`apps/os/ssh-info.c`), and the USB0 console runs it on a local
  channel with no network (`docs/usb.md`, "The OS host channel and console"). The SSH channel is its second
  transport: it adds the line editor, the file commands, redirection and SFTP, and SSH `exec` and the shell use the
  same table. Each command runs in an existing task. [Sessions](../../network/ssh/ssh_session.c) ·
  [SSH channel](../../network/ssh/ssh_channel.c)
- **One application per image** (`docs/application-guide.md:17`), linked into the image and started once; owners
  reclaim nothing when it ends (`docs/application-guide.md:436`). Applications run at EL0 in their own translation
  table but are trusted: kernel memory is writable from EL0 (`docs/application-guide.md:29-34`). Calls into the OS are
  function calls; an EL1 owner task does the device work (`docs/designs/app-abi.md`).
- **Service placement.** A task of the kernel's table created without an affinity runs on `A733_SMP_SERVICE_MASK`,
  which is core 0 unless the build sets another set of A55 cores that includes core 0
  (`include/a733_smp_placement.h:36-40`, [service placement](service-placement.md)). An application's task without an
  affinity runs on the other A55 cores (`a733_smp_placement.h:31`).

### Storage

- **The FAT32 read-write service** (`drivers/storage/fat32_rw.c`, the POSIX-like `include/sunstone_fs.h`) is qualified
  on the board for create, append, fsync, rename, replace and unlink across mounts, and for two power cuts
  (`docs/status/storage.md`). Files are append-only: opening a non-empty file for writing without `O_APPEND` gives
  `ENOTSUP` (`drivers/storage/sunstone_fs.c:63`) and a writable descriptor cannot seek (`sunstone_fs.c:175`).
  `O_TRUNC` replaces a file atomically. `ss_stat` gives only the size and whether the path is a directory
  (`include/sunstone_fs.h` `struct ss_stat`). A directory listing came with stage 5: `fwr_opendir` and `fwr_readdir`
  (`include/fat32_dir.h`) walk a directory's entries and give each one's long name, size and type, and `ss_opendir`
  and `ss_readdir` give them to callers of the file calls; the caller holds the listing's position, so a listing takes
  no descriptor.
- **The SD owner** (`apps/os/sd_owner.c`) is a service task, woken by INTID 193 on core 0, in every OS image; it
  writes only inside the card's FAT32 partition at or after sector 139264, through the write fence it builds from the
  card's MBR at mount (`include/a733_storage_fence.h`). One task writes a volume; a second writer's request is refused
  (`docs/sd-card.md:250`). Each written card needs the coordinator's approval (`docs/sd-card.md:189-197`).

## 2. Layers and placement

```
 host (ssh, sftp)                         OS services                                    application cores
 +--------------+   Wi-Fi   +------------------------------------------------+   rings   +------------------+
 |  OpenSSH     | <=======> | core 5 radio owner: network task, TCP, TRNG    |           | application task |
 +--------------+           |   ^ socket rings      ^ calls: listen, accept, |           | (its commands)   |
                            |   v                   v close, entropy         |           +------------------+
                            | core 0 by default: SSH transport, auth,        | <=======> channel rings
                            |   connection, shell, SFTP                      |
                            |   -> SD owner (files)                          |
                            +------------------------------------------------+
```

- **The protocol engine** is OS-free C in `network/ssh/`, like the TCP: it takes the bytes that arrived on a
  connection and the time, and writes the bytes to send. It calls an environment for random bytes, the authorized
  keys, commands and files. The host checks compile the same files the image links.
- **The SSH service** (`apps/os/ssh.c`) is an OS service like the others: an image has it when its application lists
  `sunstone-a733-os-ssh` in `LIBRARIES`, which puts the `ssh` row in the image's start list
  (`apps/os/os-services.h`). Its task starts with the other services, on the service mask
  (`A733_SMP_SERVICE_MASK`), at priority 3, below the radio owner's 4. The application calls `ss_ssh_serve`
  with the port, connection capacities and login-key source. It also declares the buffers for card access,
  shell history and the optional MicroPython service. [SSH service declaration](../../include/sunstone_ssh.h)
- **Network calls.** The network task belongs to the radio owner, so the service asks the owner for a listening
  socket, each accept and each close, and for TRNG bytes, with a `struct sunstone_net_call` that it posts onto a
  lock-free list and the owner performs at its next pass (`apps/os/board-radio.c` `owner_calls`). The listener and its
  connections wake the service's task. Bytes move on the sockets' rings from the service's own task, as the radio's
  client moves its own.
- **The service task** sleeps until a socket wake, a call's completion or its earliest deadline. TCP takes the
  application's ring size and pending-open count from the listener declaration.
- **The radio's serve stage** (`--radio-stage-limit 8`) brings up the network and
  reserves its final second for the transmit fence. A bench login extends the
  serve stage within the application's deadline and leaves time to shut down
  the radio. The SSH task wakes the application when the final authenticated
  connection closes. The application stops SSH and requests the network fence.
- **Discovery.** The network owner probes a host name and publishes the A
  record and the `_ssh._tcp` service. The service TXT record gives the board
  name, the queue epoch and the SHA-256 fingerprint of the SSH host key.
  `tools/ssh_board.py` matches the epoch and gives OpenSSH the verified host
  key under an alias. See [board setup](board-setup.md) for the bench commands
  and the local network trust boundary.

## 3. The protocol subset

| Layer | Implemented | Refused or not offered |
| --- | --- | --- |
| Transport, RFC 4253 | Version exchange; binary packets up to the declared receive budget, which must hold at least 35,000 wire bytes (section 6.1); `KEXINIT`, key exchange, `NEWKEYS`; rekeying at the peer's request, and by the server at 2^31 packets in either direction, so that the 32-bit sequence number never wraps under one key (RFC 4344 section 3.1); `IGNORE`, `DEBUG`, `UNIMPLEMENTED`, `DISCONNECT`; strict key exchange (`kex-strict-s-v00@openssh.com`, OpenSSH `PROTOCOL` 1.10) | Compression; any algorithm below that is not listed |
| Key exchange | `mlkem768x25519-sha256` (draft-ietf-sshm-mlkem-hybrid-kex), offered first; `curve25519-sha256` (RFC 8731), also under its older name `curve25519-sha256@libssh.org` | Diffie-Hellman groups, NIST curves, other post-quantum hybrids |
| Host key | `ssh-ed25519` (RFC 8709) | RSA, ECDSA, certificates |
| Ciphers | `chacha20-poly1305@openssh.com` (OpenSSH `PROTOCOL.chacha20poly1305`); `aes256-gcm@openssh.com` (RFC 5647 with OpenSSH's naming, stage 6) | CBC and CTR modes; separate MACs, since both ciphers authenticate |
| Authentication, RFC 4252 | `none` (answered with the method list), `publickey` with `ssh-ed25519` keys, including the query without a signature (`PK_OK`) | Passwords, keyboard-interactive, host-based |
| Connection, RFC 4254 | `session` channels with `pty-req`, `window-change`, `env` (accepted and ignored), `shell`, `exec`, `subsystem sftp`, `signal`, `exit-status`; `direct-tcpip` to the board's own listening sockets (stage 7); per-channel windows | `x11-req`, agent forwarding, `tcpip-forward` (forwarding from the board to the client) |
| SFTP | Version 3 (`draft-ietf-secsh-filexfer-02`), the version OpenSSH speaks | Later versions; extensions other than `limits@openssh.com` |

Strict key exchange closes the prefix-truncation attack on ChaCha20-Poly1305 (CVE-2023-48795): when both sides offer
it, each resets its packet sequence numbers at `NEWKEYS` and disconnects on any unexpected message during the first
exchange. OpenSSH offers it since version 9.6.

Every offered cipher authenticates its packets, so the MAC negotiation of RFC 4253 section 7.1 never selects a MAC.
The `KEXINIT` still lists `hmac-sha2-256`, because the name list must not be empty; a peer that picks it has picked a
non-authenticating cipher, which the list does not contain.

## 4. Algorithms and the code that computes them

| Function | Algorithm | Code |
| --- | --- | --- |
| Key agreement | X25519 (RFC 7748) | Monocypher `crypto_x25519` |
| Host key signature, user key verification | Ed25519 with SHA-512 (RFC 8032) | Monocypher `crypto_ed25519_sign`, `crypto_ed25519_check` |
| Exchange hash and key derivation | SHA-256 (FIPS 180-4) | `storage_digest` |
| Cipher | ChaCha20 with a 64-bit nonce, and Poly1305 (RFC 8439 primitives, OpenSSH's construction) | Monocypher `crypto_chacha20_djb`, `crypto_poly1305` |
| Cipher, stage 6 | AES-256 in GCM (FIPS 197, SP 800-38D) | New: the CPU's AES and PMULL instructions |
| Key agreement, hybrid | `mlkem768x25519-sha256`: ML-KEM-768 (FIPS 203) encapsulation combined with X25519; K is SHA-256 of the two shared secrets, sent as a string | libcrux's portable ML-KEM-768 (`third_party/libcrux-mlkem768`), wrapped by `network/ssh/ssh_mlkem.c` |
| Random bytes | Hash_DRBG with SHA-256 seeded from the TRNG (section 5); a ChaCha20 keystream with fast key erasure in the engine, fed from it | New: `network/ssh/ssh_drbg.c`, `network/ssh/ssh_crypto.c` |
| Comparison of tags and keys | Constant time | Monocypher `crypto_verify16`, `crypto_verify32` |

**libcrux** supplies ML-KEM-768. It is Cryspen's C, extracted from Rust whose correctness and secret independence
are proved with hax and F*, in the single header that OpenSSH 10.2p1 ships and uses for the same exchange
(`libcrux_mlkem768_sha3.h`, extracted from libcrux revision 84c5d87b3092c59294345aa269ceefe0eb97cc35; MIT, with
parts MIT or Apache-2.0, of which SunstoneOS takes MIT; the licence is beside it in `third_party/libcrux-mlkem768`).
Writing ML-KEM from FIPS 203 was the alternative; the number-theoretic transform, the sampling and the compression are
where an implementation goes wrong without failing an interoperability test, and this code is both verified and the
one OpenSSH's own client runs. The header includes nothing and calls only `memcpy`, `memset` and `memcmp`; the four
OpenSSH names it expects (`fatal_f` and three byte-order conversions) are defined in the wrapper. `checks/ssh.py`
decapsulates the wrapper's ciphertexts with OpenSSL's independent ML-KEM, and checks that an encapsulation key with a
coefficient at or above q is refused (FIPS 203 7.2). The key exchange through the encapsulation is the service's
deepest call chain, 36,272 bytes of stack, which sizes the service task's stack (`apps/os/ssh.c`).

**Monocypher 4.0.2** supplies the curve arithmetic and the stream cipher. Writing X25519 and Ed25519 from the RFCs
is possible, but their field arithmetic is where carry errors and data-dependent timing occur, and neither shows up
in interoperability tests. Monocypher is portable C99 in 3,456 lines (`monocypher.c` and `optional/monocypher-ed25519.c`),
allocates nothing, runs in constant time with respect to secrets, and was audited by Cure53 in 2020 (its
`CHANGELOG.md`, version 3.1.0). It is dual-licensed BSD-2-Clause or CC0-1.0; SunstoneOS takes it under BSD-2-Clause
and keeps the notice. Its archive is pinned in `sources.lock.json` as `monocypher`
(`https://monocypher.org/download/monocypher-4.0.2.tar.gz`, SHA-256
`38d07179738c0c90677dba3ceb7a7b8496bcfea758ba1a53e803fed30ae0879c`) and fetched by `tools/fetch-sources.py`, as lwIP
is. Enabling X25519, Ed25519 and ChaCha20 in the pinned OpenSSL would add a library of about 990 KB of code
(`docs/radio-security.md:184-186`) with a heap-allocating interface, for the same functions.

**AES-GCM runs on the CPU's instructions, not on the crypto engine.** An SSH packet is encrypted and authenticated
before the next one is built, so the cipher's latency adds to every keystroke's echo and every SFTP request. The
engine's request limit of 2,048 bytes splits a 32 KiB SFTP packet into 16 requests, each completed at the next 1 ms
tick, and each needs cache maintenance of its buffers. The AES instructions take the same cache lines the packet
already occupies and finish in the calling task. Measurements on other Cortex-A cores put AES-256-GCM with these
instructions at about 2 to 4 cycles per byte, and a portable ChaCha20-Poly1305 at about 10 to 15; both figures are
estimates for this chip until stage 6 measures them. At an SFTP rate of 30 MB/s on a 1.8 GHz core 0, the estimates
give 3 to 7% of the core for AES-GCM and 17 to 25% for ChaCha20-Poly1305. A client chooses the first
cipher in its own list that the server offers (RFC 4253 section 7.1), and OpenSSH lists ChaCha20-Poly1305 first. The
server offers ChaCha20-Poly1305 first and `aes256-gcm@openssh.com` second, so a client chooses AES-GCM by naming it
(`ssh -c aes256-gcm@openssh.com`) where bulk transfer's core 0 cost matters.

ChaCha20-Poly1305 comes first because it needs no SIMD code and is the cipher OpenSSH selects by default, so the
shell stage depends on nothing that the host cannot test directly.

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

Only public-key authentication exists. In card mode, the service reads `authorized_keys` in the selected identity directory for each authentication
request through a FAT32 read cursor that can run while clients hold all file descriptors. A missing, empty or
unreadable file grants no login. The board test image selects card mode unless the run supplies login keys as an
input file under `/input/`.

When it mounts the volume, the file adapter identifies both SSH directories by their resolved FAT32 clusters.
This protects the private key through SFTP and shell file commands, including case variants and FAT
short aliases. A legacy card also serves its public companion file. To update the login keys over
SFTP, upload `authorized_keys.part-N` with a numeric suffix in the selected identity directory, then
rename it over `authorized_keys`. An interrupted upload leaves the live file intact.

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
| Replies held during a key exchange | One allocation per reply | RFC 4253 section 7.1 forbids other messages between the server's `KEXINIT` and its `NEWKEYS`; a reply to a request that arrives then waits |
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
- **Unauthenticated connections.** A peer on the network can open connections without a key, and each one holds its
  rings and buffers. The configuration therefore declares the memory the server may spend on connections that have
  not authenticated; a connection that would exceed it is reset at accept. A connection must authenticate within
  120 s (OpenSSH's `LoginGraceTime` default) and is closed after 6 failed attempts (OpenSSH's `MaxAuthTries`); both
  bound how long and how often an unauthenticated peer holds that memory. Authenticated connections are bounded only
  by memory, since the key's owner controls the board anyway.

## 8. The connection layer: shell, exec, SFTP and forwarding

### Channels run commands from one table

There are no processes. A **command** is a name with a handler; the shell's command line and an `exec` request both
name one. The server keeps one table of commands: the OS's built-in ones and those the application registers when it
starts the server. A channel that runs a command has an input stream, an output stream and an exit status, which
reach the client as channel data and `exit-status` (RFC 4254 section 6.10).

- **Built-in commands** run in the SSH task on the service core. Each is a step function: it runs until it has
  written what the channel's window allows or has nothing more to do, and is called again when the window opens, input
  arrives or its deadline passes. The engine provides `help`, `echo`, `cat` (stdin to stdout), `uptime`, `sleep`
  and `exit`. A build with `SUNSTONE_SSH_PROFILE` adds `stats` for the previous connection's transfer and wait
  times. A server that serves files also accepts `ls [PATH]`, `cat FILE...`, `mv FROM TO`, `rm PATH...`,
  `mkdir PATH...` and `rmdir PATH...` on the SFTP volume. A file error writes the path and reason to stderr and
  exits with status 1. [Built-ins](../../network/ssh/ssh_commands.c) · [Board commands](../../apps/os/ssh.c)
- **Application commands** run in the application's own task, on its cores. Their channel is a pair of rings with the
  socket protocol of `network/sockring.h`: the SSH task is the kernel side and the application's task the other. An
  application command therefore reads and writes the channel as it would a stream socket, and the SSH task never runs
  application code. This is how a robot's main computer controls the robot: `ssh board arm-status` or a long-lived
  `ssh board telemetry` stream, each a command the application registered.

### Application commands run on the application's cores

An application declares its commands in `struct ss_ssh` when it calls `ss_ssh_serve`: each has a name and a help
line, which the service copies. A client runs one by name, by `exec` or from the shell, as it runs a built-in one; a
task of the application takes each run and moves its bytes on its own core. The calls (`include/sunstone_ssh.h`) are
plain calls, as the application guide describes: atomics on shared memory and a notification of the other side when
the ring protocol says it sleeps.

```c
struct ss_ssh_command { const char *name, *help; };
struct ss_ssh_run *ss_ssh_accept(void *memory, uint32_t input_bytes, uint32_t output_bytes, uint64_t until_us,
                                 unsigned *command, int *argc, const char *const **argv);
size_t ss_ssh_read(struct ss_ssh_run *r, void *data, size_t n);     /* 0: nothing now, or input ended */
size_t ss_ssh_write(struct ss_ssh_run *r, const void *data, size_t n);
int ss_ssh_wait(struct ss_ssh_run *r, unsigned what, uint64_t until_us);  /* input, room, or the run's end */
unsigned ss_ssh_state(const struct ss_ssh_run *r);  /* input ended, interrupted (Ctrl-C or INT), gone */
void ss_ssh_exit(struct ss_ssh_run *r, int status); /* the exit status, after the output written so far */
```

- **The run's memory.** The accepting task gives the memory for the run's shared page and its two rings of
  `network/sockring.h`, `SS_SSH_RUN_BYTES(input_bytes, output_bytes)` bytes from `ss_memory_acquire`. EL1 maps all
  of DRAM at the same address in every space ([application memory](application-memory-layout.md)), so the service
  reaches it with no mapping change, and the memory is the application's again when `ss_ssh_exit` returns. The run's
  bookkeeping and its command-line words are in the kernel heap, which EL0 may write
  ([memory protection](../memory-protection.md)). The service still reads the application's indices as untrusted
  (`ss_kernel_read`): an impossible index ends the run as if its channel had gone.
- **Sizes from the round trip.** The client sends at most the declared channel window ahead;
  the service moves input from the channel into the input ring as the ring has room, so the input ring and the window
  together bound the rate into the command per round trip. 256 KiB each is 420 Mbit/s at the 5 ms round trip measured
  on the board's Wi-Fi. The output ring decouples the command from the client's window and the cipher.
- **One copy each way beyond the cipher's.** Input is decrypted in the connection's buffer, kept in the channel's
  window buffer and copied into the input ring; output is copied from the output ring into the packet and encrypted
  in place. On a terminal the service turns line feeds into CR LF as it does for built-in commands.
- **Wakes.** The service publishes input and wakes the application's waiting task only when its wait flag is set; the
  application's reads and writes wake the service the same way. A run that waits for nothing costs no wake.
- **Queueing.** A run of a command that no task is accepting waits, as a connection waits in a listener's backlog;
  memory is the bound. Several tasks may accept, each taking the next run.
- **Ending.** `ss_ssh_exit` ends the output; the service sends what is in the ring, then `exit-status`, `EOF` and
  `CLOSE`, and `ss_ssh_exit` returns. A channel that ends first, closed by the client or with its connection, makes the
  run gone: the engine calls the command's `stop` hook (`network/ssh/ssh.h` `struct ssh_command`), reads and writes
  return 0, a waiting task returns, and `ss_ssh_exit` returns at once. A run no task took is freed then. Ctrl-C on a
  terminal, or the client's `INT` signal, sets the interrupted state; the command decides what to do.
- **The socket calls.** These are the socket calls of
  [the network stack's application sockets](network-stack.md#8-stages) on the same rings. When those land, a run
  becomes a stream socket for them and these calls remain as their names for a command.

### The shell runs stream commands

The line editor supports backspace, Ctrl-U, Ctrl-C, history, completion and Ctrl-D on an empty line.
A terminal gets echo and CR LF output. A nonterminal channel accepts lines as sent.
The shell and SSH exec use the same command parser, and so does the USB0 console, which has no editor, files or
redirection: the file commands come with the SSH service and the shell refers to them weakly, so in an image without
it a redirection does not parse and `cat FILE` reports no files. [Editor](../../network/ssh/ssh_editor.c) ·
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
| `net`, `wifi`, `bt` | `net` and `bt` print the interface, socket and controller registry rows. `wifi` prints the station's network name, signal, channel, expected link rate, address, time online, reconnect and failure counts, or why it is not online and what to run, from the radio owner's record (`apps/os/wifi-status.c`); over SSH it also scans, lists, joins and forgets networks, and `bt` also reports the controller and pairs devices; `country` and `hostname` show and set the Wi-Fi country and the board name. The board commands (`apps/os/ssh-settings.c`) are on every image that serves SSH, whatever its application, except `bt`, which is only on an image that links `apps/os/ssh-bluetooth-settings.c` (the `ssh-shell` image), because that file also defines the image's BLE declaration, which an application with its own cannot share: the service declares them beside the application's commands and runs them in a task of its own (`ssh-settings`), because they wait for the card, the radio and, for a password, the client's input, which a step in the SSH task must not. An application command of the same name replaces one. Every command answers `help`, `-h` and `--help`, and `help NAME`, with its usage line (`struct ssh_command usage`); a command that refuses its arguments prints the same line on standard error and exits 2. A file named `help` is spelled `./help`.  `ping` posts an asynchronous ICMP echo request to the network owner. `nslookup` uses the owner's resolver. Both return request results to the invoking command. [Network API](../../network/net.h) |
| `dmesg`, `log -f`, `watch INTERVAL COMMAND` | Retained boot and runtime log, a private follow cursor, or a repeated command on an absolute deadline. A slow iteration skips elapsed periods. `watch` releases a completed iteration's resources before starting another. |
| `ls`, `cd`, `pwd`, `cat [file]`, `mkdir`, `mv`, `rm` and file redirection | Use the channel's working directory and the SD owner's file adapter. Normalize `.` and `..` within the served root as SFTP does. Directory completion needs an owner directory iterator. Open `<` for reading, `>` for create/truncate and `>>` for create/append. Report open, flush and close errors. Issue blocking card calls outside the SSH task and enforce the session's write grant. |
| `python`, `python path.py`, `python --raw` | Interpreter task on core 0 with the same command streams. File scripts use the card, and the `sunstone` module reads the registry. |
| `help`, `echo`, `cat` without a path, `uptime`, `sleep`, `stats`, `exit`, `reboot` | Command table, arguments, stdin, monotonic clock, command deadline, SSH profile, channel status, or an explicit supervisor request, respectively. `reboot` boots the card again, `reboot usb` returns to the USB loader and `halt` stops the board's work, each through the OS's one stop (`stop_step` in `apps/os/ssh-info.c`); over SSH they need a serving SSH service that is not stopping (`os_ssh_restart_allowed`). |

`cd`, `exit` and `reboot` act on a shell or board. Run them only when the pipeline contains one command.
File commands use the card volume and directory iterator supplied at server creation. [Board service](../../apps/os/ssh.c) · [Registry and qualification stages](system-information.md)

### SFTP

The `sftp` subsystem (`network/ssh/ssh_sftp.c`) implements version 3 over the file queue that the server's
declaration supplies (`struct ssh_file_ops` in `network/ssh/ssh_file_request.h`), which the shell's file commands use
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

The storage worker serializes requests from SFTP, shell commands, Python, the settings commands and the
application. Login reads the private key policy on the worker through a separate FAT cursor; the host identity is read
there too, and on first boot published from a seed the service draws from its generator. The SD owner carries out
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

A `direct-tcpip` channel (`ssh -L`) connects to a listening socket on the board, so a host can reach an application's
TCP service through the SSH connection without opening it to the network. The channel's data moves between the
channel and the new connection's rings. Connections to other hosts are refused: forwarding off the board is not a use
the owner named. This stage waits for application sockets, stage 4 of [the network stack](network-stack.md#8-stages).

## 9. The real-time cores

The real-time guarantees are judged on cores 1 to 7 ([scheduler realtime](scheduler-realtime.md); the service-core
ruling of 2026-11-14 in [the handoff](../handoff.md), open decision on the service core). The server touches them only in these ways:

- **Placement.** The SSH task is a service task with the default service affinity. SSH and the network owner on core 5 can wake each other across cores.
  An application command can also wake a task on its application core. Reading remote accounting lines adds
  cache traffic without sending an interrupt to request a sample. [Service placement](../../cmake/service-mask.cmake)
- **No page-table or cache maintenance.** The cipher and hashes run on the CPU in cached memory that the task already
  owns, so no buffer needs a clean or invalidate, and the server maps nothing; a page-table change would broadcast a
  TLB invalidation to every core. Its objects come from the heap, which grows in 2 MiB steps from the ledger
  (`runtime/newlib.c:16-23`); a connection's memory is allocated at accept, not per packet.
- **Command admission.** Application accept and teardown have short critical sections. Streaming uses task
  notifications and the shared ring indices. [Application command service](../../apps/os/ssh.c)
- **The shared L3.** All eight cores share the 1 MiB L3 (`docs/hardware/a733-facts.md`, CPU identity). An SFTP
  transfer streams its file and ring data through it and can evict a real-time task's lines, which raises that task's
  worst-case time. No placement avoids this. Stage 6 measures it: the latency workload's worst busy wake on cores 1 to
  7 during a full-rate SFTP transfer, against the same workload with an idle network, by the criterion of the
  service-core ruling (the maximum over three runs within 1 µs of the baseline's maximum).

Report the SSH and network tasks' CPU time per transferred megabyte with the core each runs on. The existing
`core_load` wrapper measures only core 0.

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

The AES-GCM known-answer tests and application commands join the check at their stages.

## 11. Stages

Each stage lands separately and is confirmed by one board run on the OS image with the Wi-Fi network. The board run
finds the host the way the network's LAN peer does: the board broadcasts a request that names the run's epoch
and the peer on the host answers it (`tools/lan_peer.py`). The host then runs OpenSSH against the address the request
came from. No address appears in a record. The host's key pair is made for each run, and its public key is the run's
input file.

| Stage | Change | Board run that confirms it |
| --- | --- | --- |
| 1 | This design | None |
| 2 | Transport, `curve25519-sha256`, `ssh-ed25519`, ChaCha20-Poly1305, public-key authentication, the shell and its built-in commands; the SSH service, its network calls and the radio's serve stage; the host key made at start from the seeded generator; authorized keys from the run's input file | The `ssh-shell` image with `--radio-stage-limit 8`: `tools/ssh_board.py` matches the board’s DNS-SD run identity; its `ssh -tt` logs in over Wi-Fi, runs `help`, `echo` and `uptime`, and exits with status 3; exec requests of `echo`, an unknown command and `exit 5` return 0, 127 and 5, each within 1 s including the TCP connection; 1 MiB through `cat` returns intact; the board returns normally |
| 3 | `mlkem768x25519-sha256`, the OpenSSH default, offered first | `ssh -v` reports `mlkem768x25519-sha256` and the session of stage 2 repeats |
| 4 | Application commands over channel rings, with their exit status and interrupt (`exec` and `exit-status` came with stage 2) | The `ssh-shell` image registers `relay`, which copies its input to its output in its own task and exits with the status its argument names: `ssh board relay 7` carries 8 MiB each way intact and exits 7; `ssh -tt board relay` ends with 130 at Ctrl-C; a run whose connection drops mid-transfer is given up and the next run works; the image's result counts the runs by how they ended. The run checks correctness, not rate: 8 MiB each way takes about 4.5 s at the 15.6 Mbit/s each way measured on the link ([status](../status/ssh.md)) |
| 5 | SFTP and the shell's file commands over the card's FAT32 data partition through the SD owner, and the directory listing in the FAT32 service; needs a card-write approval | In a directory named after the run: `sftp` makes it, puts 8 MiB and 1000 bytes, lists both with their sizes, gets the 8 MiB back with an equal SHA-256, renames the small file over the large one and gets the result, and removes it; `scp` writes a file and replaces it with a shorter one; the shell's `cat`, `ls`, `mv`, `rm` (status 1 and its message for a missing file) and `rmdir` work; the service unmounts the volume clean at its stop. The run checks correctness, not rate, inside the serve stage's 29 s after login |
| 5b | Provisioned Ed25519 host key and `authorized_keys` from the card | `/ssh/host_ed25519.pub` fetched over SFTP equals the key the server presented, and the next run presents the same host key. Replacing `/ssh/authorized_keys` admits the new key at the next connection. |
| 6 | AES-256-GCM on the AES and PMULL instructions; the real-time measurement | SFTP rate and core 0 time per MiB with each cipher; the latency workload's worst busy wake on cores 1 to 7 during SFTP against an idle network, three runs each |
| 7 | `direct-tcpip` to the board's listening sockets, after application sockets exist | `ssh -L` to an application's TCP echo carries 16 MiB intact |

The time budget of each run is written in its evidence record before the run. The fixed parts are the image's
association and DHCP time, from the network's existing runs, and the transfers at the measured upload and download
rates; the run's deadline is their sum with the margin the record states.

## 12. Work owned elsewhere

- **Application sockets** (stage 4 of [the network stack](network-stack.md#8-stages)), which `direct-tcpip` needs.

## 13. Decisions

The owner decided these on 2026-12-10.

1. **Entropy.** The host key and session keys come from a hash-based generator seeded from the TRNG mixed with the
   other sources the board can measure (section 5), never from the TRNG alone. A host key provisioned on the card
   takes precedence over a generated one.
2. **The cipher for bulk transfer.** AES-256-GCM runs on the CPU's AES and PMULL instructions: a request to the crypto
   engine costs more than it saves at SSH packet sizes. ChaCha20-Poly1305 stays first in the server's preference
   order.
3. **Who starts the server.** An OS service that runs when the image or the application declares it, like the other
   services (section 2). No declaration, no server.
4. **The card's one writer.** The existing SD owner task stays the single writer; SFTP goes through the FAT32
   read-write path over it, and the directory listing is added to the FAT32 owner in stage 5.
5. **User key types.** Ed25519 only for now.
6. **A post-quantum key exchange.** `mlkem768x25519-sha256`, the current OpenSSH default, is added once the shell works
   on the board (stage 3), implemented from FIPS 203 or taken from a vetted portable implementation with a compatible
   licence. It is libcrux's verified ML-KEM-768 under the MIT licence (section 4).
