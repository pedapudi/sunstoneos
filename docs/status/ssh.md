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
4. Let the USB CLI stream diagnostic output without retaining the entire
   capture. Its current callback writes each page to stdout while
   `usb0_console.run` also accumulates the pages in memory. Keep collection
   available for runner checks that consume the full result. Give the
   MicroPython bridge an explicit SSH child exit result so the user can
   distinguish a login failure from an interpreter timeout.
   [USB client](../../tools/usb0_console.py) ·
   [MicroPython bridge](../../tools/mpremote_ssh.py)
5. Keep `direct-tcpip` pending a use that needs it and a public application
   listen API. Generated host keys still depend on the board's unqualified
   entropy source. [Network design](../designs/network-stack.md#8-stages) ·
   [Radio status](radio.md)

## Evidence

Board results are records in `docs/evidence/ssh.jsonl`; add one with `tools/evidence.py add`.

<!-- evidence-table:begin -->
16 records in `docs/evidence/ssh.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1796904850797253630-fc4d1d37` | 2026-12-10 | 3-1 | `b384354451b7` | returned | failed | run_total 71.856 s, host_checks_passed 9 checks, announce_wait 23 s |
| `1796905281004011131-f1eb80bf` | 2026-12-10 | 3-1 | `5b59bd7980b5` | returned | passed | run_total 75.656 s, host_checks_passed 9 checks, announce_wait 23 s, exec_max 0.121 s, cat_1mib 1.581 s |
| `1796908960926201247-bf556749` | 2026-12-10 | 3-1 | `afe7db2d4d91` | returned | passed | run_total 74.539 s, host_to_board_8mib 15.49 Mbit/s, board_to_host_8mib 15.64 Mbit/s, transfer_8mib 4.458 s |
| `1796910268155817421-69b91919` | 2026-12-10 | 3-1 | `fd45ec0f7140` | returned | passed | run_total 70.98 s, host_checks_passed 13 checks, relay_8mib 3.558 s, relay_rate 18.86 Mbit/s, relay_runs 4 runs, relay_ended 2 runs, relay_interrupted 1 runs, relay_gone 1 runs, announce_wait 22.1 s |
| `1796911405921688557-d415b13a` | 2026-12-10 | 3-1 | `4eed5e48623a` | returned | passed | run_total 71.406 s, host_checks_passed 13 checks, relay_8mib 3.113 s, relay_rate 21.56 Mbit/s, relay_runs 4 runs, relay_ended 2 runs, relay_interrupted 1 runs, relay_gone 1 runs, announce_wait 13.1 s |
| `1796923041955210815-8690499c` | 2026-12-10 | 3-1 | `29cdf06ea3c4` | watchdog-reset | failed | run_total 72.661 s, host_checks_passed 9 checks, file_checks_passed 0 checks, announce_wait 25.656 s, exec_max 0.285 s, cat_1mib 1.197 s, storage_open_stage 6 |
| `1796933733981983796-7dfdaa16` | 2026-12-10 | 3-1 | `72023a7b305d` | returned | passed | run_total 9.34 s, sectors_captured 33, identify 0.298954 s, card_clock 5e+07 Hz |
| `1796933903029855829-07820eb8` | 2026-12-10 | 3-1 | `bb20719d1c1b` | watchdog-reset | failed | run_total 72.815 s, shell_exec_transport_checks_passed 9, file_checks_passed 0, launch 57.4557 s |
| `1796934070729623401-ddbf7c47` | 2026-12-10 | 3-1 | `72023a7b305d` | returned | passed | run_total 9.088 s, sectors_captured 33 |
| `1796934130526431253-490b262d` | 2026-12-10 | 3-1 | `8e6a90ac0538` | returned | passed | run_total 73.231 s, checks_passed 14, sftp_batch 5.356 s, cat_roundtrip 1.447 s |
| `1796934231541466456-75b15ccd` | 2026-12-10 | 3-1 | `72023a7b305d` | returned | passed | run_total 9.093 s, sectors_captured 33 |
| `1796934275711954849-e912fbc5` | 2026-12-10 | 3-1 | `8e6a90ac0538` | returned | passed | run_total 72.727 s, provision_sftp 0.386 s |
| `1796934349554017020-f1aa6c02` | 2026-12-10 | 3-1 | `72023a7b305d` | returned | passed | run_total 9.782 s, sectors_captured 33 |
| `1796934381847994134-a22291ca` | 2026-12-10 | 3-1 | `8e6a90ac0538` | returned | passed | run_total 72.446 s, identity_checks_passed 9 |
| `1796934425095558933-f813d41a` | 2026-12-10 | 3-1 | `72023a7b305d` | returned | passed | run_total 11.307 s, sectors_captured 33 |
| `1796934487359533122-f6cd0269` | 2026-12-10 | 3-1 | `8e6a90ac0538` | returned | passed | run_total 71.925 s, identity_checks_passed 3 |
<!-- evidence-table:end -->
