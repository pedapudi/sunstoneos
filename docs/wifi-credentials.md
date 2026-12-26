# Wi-Fi credentials and remembered joins

Users store a Wi-Fi network's SSID and passphrase locally with [tools/wifi-credential.py](../tools/wifi-credential.py) in their own terminal. When a board run names a credential, the runner stages the 260-byte binary record directly into the board's bench volume in RAM and zeroes it on exit. Passwords and Pairwise Master Keys (PMKs) never enter Git, the build cache, or board-queue logs.

On a running board, the shell command `wifi join` writes the same 260-byte card format, deriving the PMK on the CPU with the pinned BSD-licensed `sha1-pbkdf2.c` from `wpa_supplicant 2.12` ([board-setup.md](designs/board-setup.md#shell-settings)).

## Managing local host credentials

```sh
tools/wifi-credential.py add home       # prompts for SSID, passphrase twice, and optional WPA3 storage
tools/wifi-credential.py list           # prints stored names and SSIDs only
tools/wifi-credential.py fingerprint home
tools/wifi-credential.py remove home
tools/wifi-credential.py selftest       # checks PBKDF2-HMAC-SHA1 against IEEE 802.11i vectors
```

- **Interactive terminal only.** `add` reads the SSID with `input` and the passphrase with `getpass` without echoing, refusing to run unless stdin and stdout are a terminal.
- **Key derivation and validation.** `add` verifies PBKDF2-HMAC-SHA1 (4,096 rounds, SSID as salt, 32-byte PMK) against the three IEEE 802.11i Annex H.4 test vectors before writing. Names are 1 to 40 characters (`[A-Za-z0-9][A-Za-z0-9_.-]{0,39}`), and WPA2 passphrases are 8 to 63 printable ASCII characters.
- **Storage and permissions.** Credentials live in `~/.config/sunstoneos/wifi/NAME.json` (directory mode `0700`, file mode `0600`, written atomically). Keeping the raw passphrase is optional and required only for WPA3 SAE.
- **Fingerprint.** The 8-byte fingerprint is `HMAC-SHA256("sunstoneos wifi credential fingerprint v1", PMK)[:8]`, identifying the credential in queue records without exposing secret bytes.

## Delivery to a board run and OS handling

Submit a board run with `--wifi NAME` ([board-runner.md](board-runner.md#deliver-a-wi-fi-credential)). The queue entry records only the fingerprint. Because the daemon reloads the file at launch, editing a credential after submission invalidates that entry until resubmitted.

- **Bench volume and card format.** The runner writes the 260-byte file `/sunstone/wifi/NAME` (magic `"SSWIFIC1"`, version 1, flags, lengths, 32-byte SSID, 32-byte PMK, optional 64-byte password, zero-padded to 256 bytes, plus a 4-byte little-endian signed priority) into a reserved zeroed cluster of the bench volume. Booted cards read the same directory on FAT32.
- **EL1 receiver.** The storage service loads `/sunstone/wifi/` into EL1-only memory during boot. The radio owner selects the highest-priority visible network with compatible security (breaking ties by byte order of filename) and exposes pointers to the supplicant through `ss_wifi_credential()` ([apps/os/wifi-card.h](../apps/os/wifi-card.h)), returning `-ENOENT` when no profile is selected.
- **OS erasure.** On `ss_finish()`, `board_fail()`, profile switch, forget, or radio quiesce, the OS wipes credential memory with volatile stores and cleans the cache lines to DRAM. No credential byte enters any result word, failure note, or log.

## Runner erasure after abnormal exits

If a run hangs or resets via watchdog before the OS wipes memory, the runner reads the credential region back while holding the port lock (reinitializing DRAM first after a watchdog return). If already zero, it records `wiped-by-os`. Otherwise it writes 260 zero bytes over FEL, verifies a zero readback into an anonymous memory file, and records `zeroed-by-runner`.

If the board fails to return to FEL or readback fails, the runner records `credential_may_remain` and keeps `~/.cache/sunstoneos/board-queue/credential-residue/PORT.json`. The next run on that port zeroes that region before any other step, and credential submissions are refused (`refused-before-launch`) until a verified zero readback clears the marker.

## What the board remembers of its last join

`/sunstone/lastjoin` is a [140-byte file](../apps/os/wifi-card.h) with magic `SSLJOIN3`. It stores the profile name, the leased IPv4 address in network order and up to 42 ascending channel frequencies in MHz where the last full scan heard that network with a usable RSN element. It stores no BSSID. The loader ignores earlier formats and files of any other size.

Once DHCP supplies an address, the radio owner updates its live hint and queues a copy without waiting for storage. The worker reads the file and replaces it only if it is missing or differs. A refused request or a read or write failure leaves the next join free to retry, even with the same hint.

- **Narrow boot scan.** On boot, if no higher-priority configured profile outranks the remembered network and every saved frequency belongs to the current channel catalogue, the first scan covers only those channels in one request (`aic8800_transport_scan_channels()`). Each passive channel costs about 0.11 s (one beacon interval), cutting full-scan boot delay from about 4 s to 115 ms for a single channel (measured on port 3-3 in [status/radio.md](status/radio.md)).
- **Missing-channel retry and full fallback.** If the network is absent on some remembered channels, the owner re-scans only the missing channels once (distinguishing a dropped beacon from a moved node). If any channel is still missing, the network is unseen, or the catalogue changed, the owner immediately runs a full scan and refreshes `/sunstone/lastjoin` after joining. A narrow scan never overwrites the saved set.
- **DHCP `INIT-REBOOT`.** After the handshake, lwIP requests the remembered IPv4 address directly (`net_dhcp_start_reboot`, RFC 2131 sections 3.2 and 4.3.2), falling back to standard DHCP discovery on NAK or timeout.

## Validation

- [checks/wifi-credential.py](../checks/wifi-credential.py) tests PBKDF2 vectors, pseudo-terminal prompting, `0700`/`0600` mode enforcement, fingerprint matching, dry-run bench-volume writes, leak scanning (raw, hex, and base64) with mutation checks, and `apps/os/wifi_card.c` priority and wipe rules.
- [checks/credential-zero.py](../checks/credential-zero.py) models FEL memory across every exit path (OS wiped, normal/failure/host-error return, watchdog DRAM restore, lost board, failed readback, residue marker) with mutation checks.
- Board runs on ports 3-1 and 3-3 exercise `/sunstone/wifi/` credential loading, OS/runner wipe, and single-channel `/sunstone/lastjoin` boot (`docs/evidence/radio.jsonl`, `tools/evidence.py table radio`). Multi-channel shortcut fallback with a channel move remains an open board test ([status/radio.md](status/radio.md#open-work)).
