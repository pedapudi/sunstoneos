# SSH server

**Status: implemented.**

The SSH engine (`network/ssh`) gives a shell, exec of built-in and application commands, and SFTP, with the hybrid key
exchange `mlkem768x25519-sha256` offered first ([design](../designs/ssh.md)). The OS's SSH service (`apps/os/ssh.c`)
runs it on the service core over the radio owner's network calls. An application starts it with `ss_ssh_serve` and
runs its own commands in its own tasks through two rings per run (`include/sunstone_ssh.h`).

**Software evidence:** host, against OpenSSH 10.2 (`checks/ssh.py`).

**Board-tested scope.** The `ssh-shell` image is board-tested on the Orange Pi Zero 3W over Wi-Fi, with the
radio's serve stage (`--radio-stage-limit 8`) keeping the network up for 49 s of a 60 s session: OpenSSH logs in with
`mlkem768x25519-sha256` and a per-run Ed25519 key; the shell, exec and its exit statuses, 1 MiB through `cat`, and the
application's `relay` command all work. `relay` carries 8 MiB each way intact, returns the exit status its argument
names, ends with 130 at Ctrl-C, and gives up the run when the connection drops mid-transfer. SFTP, scp and shell file
commands work on the card's FAT32 data partition. With a provisioned identity, OpenSSH pins the card's Ed25519 host
key. Replacing the card's authorization file changes which key can log in on the next connection. SSH unmounts the
volume and the SD owner closes the card before a normal return. The ephemeral host key in the test profile uses the
CE TRNG, whose qualification is still open ([radio status](radio.md)).

The paired bench fixture confirms that two boards with the same configured
label advertise distinct names and accept fingerprint-pinned logins. A
terminal remained usable after one minute idle. Both boards returned after
logout. [Board setup evidence](../evidence/board-setup.jsonl)

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| Transport, `curve25519-sha256`, `ssh-ed25519`, ChaCha20-Poly1305, public-key login, shell, exec of built-in commands (stage 2) | board-tested | slowest exec 0.285 s in the file-service image | [design](../designs/ssh.md#11-stages), [records](../evidence/ssh.jsonl) |
| `mlkem768x25519-sha256`, the OpenSSH default, offered first (stage 3) | board-tested | negotiated by OpenSSH's default client | [design](../designs/ssh.md#11-stages), [records](../evidence/ssh.jsonl) |
| Application commands over channel rings, exit status and interrupt (stage 4) | board-tested | 8 MiB each way intact through `relay` in 3.1 to 3.6 s | [design](../designs/ssh.md#application-commands-run-on-the-applications-cores), [records](../evidence/ssh.jsonl) |
| Registry commands, shell pipelines and MicroPython | board-tested on Wi-Fi | A card script completed 6,207 garbage collections while the host verified 196,608 echoed bytes in 500 ms. With `top` on CPU0 and real-time applications waking on local timers, all seven real-time cores met the 1 µs allowance. | [SSH and card-script record](../evidence/system-information.jsonl), [scheduler limits](scheduler.md#known-limits) |
| Transfer rate over the board's Wi-Fi | board-tested | about 15.6 Mbit/s each way, loss-limited (open work 1) | [records](../evidence/ssh.jsonl) |
| SFTP, scp and shell file commands (stage 5) | board-tested | SFTP uploaded and downloaded 8 MiB intact. SCP replaced a 1 MiB file with 1000 bytes. Shell file operations passed and the card closed cleanly | [design](../designs/ssh.md#11-stages), [records](../evidence/ssh.jsonl) |
| Provisioned host key and card-backed authorization (stage 5b) | board-tested | the downloaded public key matches the pinned host key. The host key and replacement authorization survive a reopen | [host key design](../designs/ssh.md#5-randomness-and-the-host-key), [records](../evidence/ssh.jsonl) |
| AES-256-GCM, `direct-tcpip` | open | none | open work 2 and 3 |

## Open work

1. Measure the rate on a link without loss. Host to board, this host's link loses about 2.8% of TCP segments in the
   access point's bridge from its 6 GHz side to its 5 GHz side, which bounds TCP near 16 Mbit/s at the 5 ms round
   trip; the SSH service works about 5% of the transfer time and otherwise waits for input. The measured rates are
   correct for this host and access point. Volume and rate checks wait for the network's receive-loss work.
2. Stage 6 adds AES-256-GCM on the AES and PMULL instructions and measures real-time service during SFTP.
3. Stage 7 adds `direct-tcpip` to the board's listening sockets after application sockets exist.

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
