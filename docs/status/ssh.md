# SSH server

**Implemented.** The optional SSH service serves interactive shells, SSH exec
and SFTP over the board's network. Applications register commands and take
invocations in their own tasks through [the SSH API](../../include/sunstone_ssh.h).
Every OS image links a USB0 diagnostic console. It runs one shell line per
request without Wi-Fi or SSH authentication. The image determines which
commands and settings are available. [Design](../designs/ssh.md)

**Host-checked scope.** The engine has OpenSSH 10.2 interoperability checks
for shell, exec, rekeying and SFTP, including an unfinished SFTP replacement.
Separate host checks exercise application pipeline admission, USB console
replies, discovery, OS-managed SSH configuration, cable setup and
partial saves under one port lock.
[SSH](../../checks/ssh.py) · [Admission](../../checks/ssh-admission.py) ·
[Console replies](../../checks/usb0-host-reply.py) ·
[Discovery](../../checks/sunstone-discovery.py) ·
[Setup handler](../../checks/ssh-info.py)

The [USB CLI](../../tools/sunstone.py) writes each page to stdout after
checking its byte offset. The [board runner](../../tools/board.py) collects
complete replies. The [MicroPython bridge](../../tools/mpremote_ssh.py)
reports a nonzero SSH exit status observed before cleanup. Otherwise it
returns the status from `mpremote`.

When the network reports a failed socket, the SSH task ends the connection
even if both incoming data and a reply are waiting. A normal TCP FIN still
lets the engine consume the last input bytes. The [host check](../../checks/ssh-admission.c)
uses the OS service loop, socket rings and a simulated engine with pending
output.

The [network host test](../../checks/net-task.c) changes the address after
link loss and denies memory first to the multicast DNS responder and then
to a probe timer. Once memory returns, the board model announces SSH and
an application service at the new address. Discovery and SSH reconnection
after an external access-point outage still need a board test.

## Capabilities

| Capability | Board-demonstrated scope | Evidence |
| --- | --- | --- |
| SSH shell and exec | A bounded Wi-Fi fixture negotiated `mlkem768x25519-sha256`, ran an interactive shell and returned exec statuses including 127 for an unknown command. A 1 MiB `cat` round trip returned intact. | [SSH records](../evidence/ssh.jsonl) |
| Application commands | `relay` returned 8 MiB intact in 3.1–3.6 s and exited with the requested status. Ctrl-C returned 130. Killing the client mid-transfer released the run and the next invocation completed. | [SSH records](../evidence/ssh.jsonl) |
| Registry, pipelines and MicroPython | A card script completed 6,207 garbage collections while the host verified 196,608 echoed bytes in 500 ms. The VM caught the interrupt, `mpremote` read the fixture over SSH, and the memory ledger returned to its initial value. A separate scheduler record covers the real-time wake bound with `top` active. | [System information](../evidence/system-information.jsonl) · [Scheduler limits](scheduler.md#known-limits) |
| SFTP, SCP and shell files | SFTP uploaded and downloaded 8 MiB intact on the FAT32 data partition. SCP replaced a 1 MiB file with 1,000 bytes. Shell file operations passed and OS retirement closed the card. | [SSH records](../evidence/ssh.jsonl) |
| Identity, discovery and login | A provisioned host key survived reopening the card. Replacing `authorized_keys` changed which keys could log in on the next connection. Two bench boards with the same configured name advertised distinct names and accepted pinned logins. One terminal remained usable after a minute idle. A bounded card-boot fixture also logged in by name and retained its host key across boots. | [SSH records](../evidence/ssh.jsonl) · [Board setup records](../evidence/board-setup.jsonl) |

The standalone 8 MiB transfer measured about 15.6 Mbit/s in each direction on
a path with access-point bridge loss. The SSH service spent 243 ms working
in that run and otherwise waited for input. The result characterizes that
link. [SSH records](../evidence/ssh.jsonl)

## Open work

1. Verify `net` over USB when SSH is disabled, when startup fails, and during
   reassociation. The command reports startup and listener state alongside
   the Wi-Fi address. [Startup path](../../apps/os/ssh.c)
2. Qualify `sunstone.py usb setup` on a running card image with Wi-Fi
   unavailable. Verify each setting's result, bring up Wi-Fi, log in with the
   installed key and confirm persistence after reboot. The board setup
   records cover card initialization and remote settings. They do not cover
   this cable workflow. Exercise both the USB-only and SSH management
   settings alongside a workload. [Build](../designs/ssh.md#2-layers-and-placement)
3. Run command and SFTP disconnect checks under concurrent device load on the
   current image. Reconnect after link loss and verify a subsequent command,
   output and exit status, and the original destination after interruption
   of an SFTP replacement. Measure goodput, service CPU time per MiB and
   real-time wake latency during a sustained upload and download. This
   covers a robot's telemetry or a model transfer during inference. Measure
   on a link with independently checked loss before changing buffer sizes
   or prioritizing AES-256-GCM.
4. Keep `direct-tcpip` pending a use that needs it and a public application
   listen API. Generated host keys still depend on the board's unqualified
   entropy source. [Network design](../designs/network-stack.md#8-stages) ·
   [Radio status](radio.md)

## Evidence

Board results are records in `docs/evidence/ssh.jsonl`; add one with `tools/evidence.py add`.
