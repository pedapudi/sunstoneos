# Give the board a Wi-Fi network's credentials

The user stores a network's SSID and password with `tools/wifi-credential.py`, in their own terminal. A board run
that names the network receives the credential from the runner. The password reaches no agent, no repository file,
no build-cache file and no board-queue record.


The writable shell's `wifi join` also creates records in this format. It uses
the same pinned wpa_supplicant SHA-1 implementation as the native supplicant,
with the BSD-licensed `src/crypto/sha1-pbkdf2.c` from that source archive
running on the CPU. The [shell settings](designs/board-setup.md#shell-settings)
describe how to enter the passphrase.

## Store a network

```sh
tools/wifi-credential.py add home       # prompts for the SSID, the password twice, and whether to keep the password
tools/wifi-credential.py list           # names and SSIDs only
tools/wifi-credential.py fingerprint home
tools/wifi-credential.py remove home
tools/wifi-credential.py selftest       # PBKDF2 against the IEEE 802.11i test vectors
```

- `add` reads the SSID with `input` and the password with `getpass`. It never echoes or prints either, and it
  refuses to run when its input or output is not a terminal, so an agent's script cannot drive it.
- It derives the WPA2 pairwise master key (PMK): PBKDF2-HMAC-SHA1, 4096 rounds, the SSID as salt, 32 bytes. Every run
  of `add` first checks that derivation against the three IEEE 802.11i test vectors.
- The answer to "Store the password for WPA3?" decides whether the password is kept. WPA2 needs only the PMK. WPA3
  SAE needs the password, because it derives its own key from it.
- The credential lives in `~/.config/sunstoneos/wifi/NAME.json`. The directory has mode 0700 and the file mode 0600;
  the tool writes the file atomically. The file holds the SSID, the PMK and, on request, the password.
- The fingerprint is the first 8 bytes of HMAC-SHA256 of the PMK under the label
  `sunstoneos wifi credential fingerprint v1`. It identifies the credential without revealing it.
- A name is 1 to 40 characters of letters, digits, `_`, `.` and `-`. A WPA2 passphrase is 8 to 63 printable ASCII
  characters.

## Use a network in a run

An agent submits with `--wifi NAME` ([board runner](board-runner.md#deliver-a-wi-fi-credential)). The run's
evidence records the fingerprint only, so the name stays out of results, ledgers and anything committed from them. The daemon reads the file when the run starts, so changing the password with `add` after a
submission refuses that run; the submitter then resubmits.

## What the OS does with it

- The runner writes the network as the file `/sunstone/wifi/NAME` of the bench volume, the same 260 bytes (the 256-byte
  record and its priority) that a card holds, from memory, into a cluster that the volume reserves as zeros
  ([The bench volume](board-runner.md#the-bench-volume)). The OS reads its networks from that directory as it does from
  a card.
- The radio's supplicant calls `ss_wifi_credential` (`include/sunstone_wifi_credential.h`) at EL1. It receives pointers
  to the SSID, the 32-byte PMK and the password (NULL when only the PMK was stored). The loader reads `/sunstone/wifi/` of the volume the OS booted from. The radio selects the highest-priority configured network heard with compatible security and copies
  its record here. Equal priorities use the first filename in byte order. Within one network the existing access-point
  rate and signal comparison applies. Without an uploaded or selected credential the call returns `-ENOENT`.
- The OS wipes the record with stores the compiler cannot remove, and cleans the cache lines, when the run ends
  (`ss_finish`) and when the board fails (`board_fail`). Later calls return `-ENOENT`.
- The value appears in no result word, failure note or diagnostic.

## What the runner does when the OS cannot wipe

A run that ends in a watchdog reset or a hang never reaches `board_fail` or the radio owner's wipe, so the runner zeroes the
record itself. On every exit of a run that began the upload (a normal return, a failure return, a host error, a
watchdog return to FEL), while it still holds the board lock, it reads the region back. If the OS wiped it, the region reads
zero and the runner writes nothing. Otherwise it writes 260 zero bytes over the file's cluster by FEL and reads them back as zero.
After a watchdog return the fresh instance's DRAM is brought up again first, as at the start of any run. The result records
`credential_wipe`: the address, the size, `wiped-by-os` or `zeroed-by-runner`, and that the readback was zero. No
credential byte is read into a file or a log: the readback goes to an anonymous memory file.

If the board does not return to FEL, or the zero write or its readback fails, the entry records `credential_may_remain`. A
marker file for the port, `~/.cache/sunstoneos/board-queue/credential-residue/PORT.json`, is written before the upload and
removed only after a zero readback; it holds the port, the address and the size. The next run on the port zeroes the region
before anything else, and a credential run is refused (`refused-before-launch`) until that zero write succeeds.

## What the board remembers of its last join

`/sunstone/lastjoin` is one 140-byte file the radio owner queues to the storage service (`os_storage_file_replace_detached`)
when the lease is known and the join differs from what is held, so a stable network costs one write, not one per boot. It
holds the configured network's file name, the leased address and the set of channels (their frequencies) on which the last
full scan saw that network with a usable RSN element (`apps/os/wifi-card.h`). The file has room for every channel of the
profile's catalogue, so the set is never cut. It is radio data: it stays on the card, it holds no access point's address,
and no log or commit carries its values. A file of an earlier version is ignored, and that boot scans every channel.

**The first scan of a boot covers those channels and no others**, in one scan request (`aic8800_transport_scan_channels`).
It chooses with the full scan's rule (the network of highest priority, then the highest expected rate, then the stronger
signal), so with an unchanged channel plan its choice is the full scan's. This holds for a network of one access point and
for a network of several under one name (a mesh): a node that has moved to another channel since the last full scan is
found there, and a closer node on a second channel is found because that channel is in the set. The cost is about 0.11 s
for each remembered channel on a passive scan (one beacon interval), against about 4 s for all of them, and less with a
locale territory set (`locale en_US`, which must be where the board is), where the channels that may initiate are probed.

When the network is not seen on one of the remembered channels, the first scan looks once more at the missing channels
alone (one more dwell on each, about 0.11 s per channel): one miss is ambiguous between a lost beacon and a node that moved,
and a second dwell tells them apart for a fraction of a full scan's cost. The full scan follows at once, and refreshes the
set, when the network is still missing on a channel after that (a missing network on a channel is evidence that the channel
plan changed), when it was seen on none, when it is no longer configured, or when a remembered frequency is not in the
profile's catalogue. A narrow scan never changes the set. The known limit: a node added on a channel that is not in the set is
seen only at the next full scan, such as the recovery after a loss of the link or a boot where the network was missing on a
channel. After the handshake the DHCP client asks for the remembered address (INIT-REBOOT, RFC 2131 3.2 and 4.3.2;
`net_dhcp_start_reboot`), which needs no server identifier and no discovery. The address is kept per network, since a mesh
has one DHCP server; a different subnet is answered by a NAK and discovery. A NAK, or no answer on the retransmission
schedule, sends it to discovery.

The shortcut covers the remembered network only, so it is used only while no other configured network outranks it: a
profile added since, or of higher priority that was out of range last time, sends the boot to the full scan, which can
choose it. The choice of the full scan is the choice of the narrow one otherwise. The set is refreshed by every full scan,
including the one after a loss of the link.

The width and band follow from the frequency and the access point's beacon, so neither is kept.

## What is checked

`checks/wifi-credential.py` uses a fake credential in a temporary directory, never `~/.config`. It checks the PMK
against the test vectors, the prompts and file modes under a pseudo-terminal, the refusals (missing file, changed
fingerprint, bad file mode, bad directory mode, link), a scan of every queue file for the password and the PMK in raw,
hex and base64 form after a dry-run launch, the scan's failure when the PMK is written into the entry, and the OS
receiver on the host and as an AArch64 object. `checks/credential-zero.py` models the board's memory and plans the zero write for
each exit kind (OS wiped, normal return, failure return, host error, watchdog return, no return, failed transport, a
zero write that does not read back), scans every file for the credential, and fails when the final step, the zero write, the
DRAM bring-up, the marker or the start-of-run clearing is removed. No board run has exercised the receiver.
