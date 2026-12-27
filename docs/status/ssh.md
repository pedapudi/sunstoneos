# SSH server

**Implemented.** The optional Secure Shell (SSH) service serves interactive
shells, remote command execution (`exec`), and SSH File Transfer Protocol
(SFTP) over the active network (Wi-Fi by default, or USB CDC ECM Ethernet when
selected). Applications register commands and accept runs in their own tasks
through [the SSH API](../../include/sunstone_ssh.h). Every OS image links a
local USB0 diagnostic console that executes one shell line per request without
networking or SSH authentication. Linked libraries and build options decide
which commands and settings are included ([SSH design](../designs/ssh.md)).

**Host-checked scope.** The protocol engine passes OpenSSH 10.2
interoperability checks covering shell, `exec`, rekeying, and SFTP (including
interrupted overwrites). Separate host checks cover application pipeline
admission, USB0 console replies, Multicast DNS (mDNS) discovery, OS-managed SSH
startup, cable provisioning, and partial saves under the per-port lock
([SSH check](../../checks/ssh.py), [admission](../../checks/ssh-admission.py),
[console replies](../../checks/usb0-host-reply.py),
[discovery](../../checks/sunstone-discovery.py),
[setup handler](../../checks/ssh-info.py)).

The [USB CLI](../../tools/sunstone.py) streams each output page to stdout after
verifying its byte offset, while the [board runner](../../tools/board.py)
collects full replies. The [MicroPython bridge](../../tools/mpremote_ssh.py)
propagates any nonzero SSH exit status seen before cleanup and otherwise
returns the status from `mpremote`.

When the network stack flags a failed socket, the SSH task terminates the
connection even if unread input and queued replies remain, whereas an orderly
TCP FIN still lets the engine drain trailing input bytes. The
[admission host check](../../checks/ssh-admission.c) exercises the production
service loop, shared socket rings, and a simulated engine with pending output.

On 3-1 a test image deliberately disconnected the Wi-Fi station while an
SSH session was active. That session closed. The client rediscovered the
board and authenticated a fresh command with the same host key, boot ID
and address. The reconnect count rose from zero to one. The 2.619 s
interval includes discovery, login and command execution
([record 1798330958709436153-3d0e6c8b](../evidence/ssh.jsonl)).

A host replay interrupted an SFTP overwrite after the server acknowledged
16,000 bytes. A simulated Wi-Fi disconnect caused the [network driver](../../drivers/net/aic8800_netdev.c)
to withdraw the lease and wake the [SSH service](../../apps/os/ssh.c).
After a simulated reassociation, DHCP assigned the same address. A fresh
OpenSSH connection on the original listener ran `cat` and returned all
900 original bytes. The host filesystem held no unfinished replacement.

The [network host check](../../checks/net-task.c) separately verifies that
mDNS announces SSH and an application service at a changed address once
memory becomes available. Discovery and SSH reconnection after a physical
[access-point outage](../designs/radio-service-stages.md#link-loss-and-reassociation)
remain unverified.

## Capabilities

| Capability | Board-demonstrated scope | Evidence |
| --- | --- | --- |
| SSH shell and `exec` | A bounded Wi-Fi fixture negotiated `mlkem768x25519-sha256`, ran an interactive pseudo-terminal shell, returned `exec` statuses including 127 for an unknown command, and completed a byte-exact 1 MiB `cat` round trip. | [SSH records](../evidence/ssh.jsonl) |
| Application commands | `relay` returned 8 MiB byte-exact in 3.1 to 3.6 s with the requested exit status. Ctrl-C returned 130. Killing the client mid-transfer released the run and the next invocation succeeded. | [SSH records](../evidence/ssh.jsonl) |
| Registry, pipelines, and MicroPython | A card script completed 6,207 garbage collections while the host verified 196,608 echoed bytes in 500 ms. The interpreter caught Ctrl-C, `mpremote` read the fixture over SSH, and the memory ledger returned to its starting value. A separate scheduler record covers real-time wake bounds with `top` running. | [System information](../evidence/system-information.jsonl), [scheduler limits](scheduler.md#known-limits) |
| SFTP, SCP, and shell files | SFTP uploaded and downloaded 8 MiB intact on the FAT32 data partition, SCP replaced a 1 MiB file with 1,000 bytes, shell file commands passed, and OS retirement cleanly closed the card. | [SSH records](../evidence/ssh.jsonl) |
| Identity, discovery, and login | A provisioned host key survived card reopen, replacing `authorized_keys` changed login admission on the next connection, two bench boards sharing one configured name claimed distinct mDNS names and accepted pinned logins, one terminal stayed usable across a 1-minute idle pause, and a bounded card-boot fixture logged in by name while keeping its host key across boots. | [SSH records](../evidence/ssh.jsonl), [board setup records](../evidence/board-setup.jsonl) |

The standalone 8 MiB transfer ran at roughly 15.6 Mbit/s each way across an
access-point bridge with packet loss. The SSH owner spent 243 ms doing active
work during that run and waited for input the rest of the time, so the link
rather than SSH set the rate ([SSH records](../evidence/ssh.jsonl)).

## Open work

1. Verify `net` over USB0 when SSH is disabled, when SSH startup fails, and
   during Wi-Fi reassociation, confirming listener status alongside the IPv4
   address ([startup path](../../apps/os/ssh.c)).
2. Qualify `tools/sunstone.py usb setup` on a running card image while Wi-Fi is
   unavailable, confirming per-setting status, subsequent Wi-Fi bring-up, login
   with the installed key, and persistence across reboot under both
   `SUNSTONE_MANAGEMENT=usb` and `SUNSTONE_MANAGEMENT=ssh` alongside a workload
   ([SSH placement](../designs/ssh.md#2-layers-and-placement)).
3. Run command and SFTP disconnect tests under concurrent device load on the
   current image. Reconnect after link loss and verify command output, exit
   status, and preservation of the original target file after interrupting an
   SFTP overwrite. Measure SFTP goodput, service CPU time per MiB, and
   real-time wake latency during sustained upload and download on a link with
   independently measured packet loss before tuning buffer sizes or adding
   AES-256-GCM.
4. Keep local TCP forwarding (`direct-tcpip`) deferred until a board workflow
   requires it. Card-generated host keys remain tied to the unqualified
   bring-up entropy source ([radio status](radio.md)).

## Evidence

Board results live in `docs/evidence/ssh.jsonl`. Add new entries with `tools/evidence.py add`.
