# Setting up a board: names, networks, keys and a login

Names, discovery and bench login are board-qualified. The write-capable radio
image joins from the card and creates its SSH host key on first boot. The
[stage 3 evidence](../evidence/board-setup.jsonl) records the public fingerprint
for the repeat-boot check. The writable shell supports Wi-Fi, Bluetooth LE and
hostname settings. On the board, joining with a hidden 64-hex-digit key,
forgetting a network, renaming the board and pairing an LE peer persist across
a fresh start. `wifi scan` runs on the associated station while the terminal
stays usable: the reply arrives when the scan completes, about 5.3 s, and
transfers then run at the rate they had before it. `wifi join` of the associated
network with an unchanged key changes nothing on the link. With a changed key,
or after `wifi forget`, it re-associates in about 5 s through the link-loss
recovery ([radio service stages](radio-service-stages.md)), which closes open
connections, the shell's own included; an SSH session ends there without a
radio failure. Card setup uses
the SSH server ([ssh.md](ssh.md)), the Wi-Fi credential record
([wifi-credentials.md](../wifi-credentials.md)), Bluetooth bond files
([include/sunstone_bonds.h](../../include/sunstone_bonds.h)) and autonomous
card boot ([card-boot.md](card-boot.md), board-qualified on port 3-3).

## What a user does

1. Write a SunstoneOS card on the host and give it the networks and public keys
   to use: `tools/sunstone.py card init TARGET --wifi NAME --key ~/.ssh/id_ed25519.pub
   [--name NAME]`.
2. Power the board. It joins a configured network and answers SSH.
3. List the boards on the network with `tools/sunstone.py boards` and log in
   with `ssh sunstone-3f9a2c.local`, or with the name the user chose.
4. Change settings on the board from the shell with `wifi`, `bt` and
   `hostname`. The settings commands use the writable card mount.

A board on the test bench, which must return to FEL for the runner, gets the
same login for the length of one queued run: `tools/sunstone.py ssh --port 3-1
[--minutes N]` submits a long-lived run of the shell image, waits for that
board to appear on the network, and starts `ssh`.

## Requirements and their reasons

- **Several boards on one LAN.** Every board has its own name and its own host
  key, and a host can list them all. Link-layer addresses are already unique:
  the Wi-Fi MAC comes from the radio module's efuse through the firmware
  (`drivers/net/aic8800_wifi.c`, the MAC phase), and the Bluetooth address
  from the same module.
- **A stable name per board without a hardware identifier in public text.**
  The default name is `sunstone-` followed by six hex digits of
  SHA-256("sunstone-name" || chip SID). The hash keeps the SID itself off the
  network and out of logs; six hex digits make two boards' defaults collide
  with probability about 1 in 16 million per pair, and mDNS probing resolves
  the rare collision. A name the user sets on the card replaces the default.
- **Name resolution without a server.** mDNS (RFC 6762) and DNS-SD
  (RFC 6763), which Linux (Avahi), macOS and Windows resolve natively. The
  board probes its name before claiming it and, on a conflict, takes the next
  free name (`-2`, `-3`, RFC 6762 section 9). It advertises
  `_ssh._tcp` with a TXT record holding the board's name, its run identity
  when it runs under the queue, and the host key's SHA-256 fingerprint.
  lwIP's mDNS responder (`src/apps/mdns`, BSD licence, already in the pinned
  lwIP source) is ported, not rewritten.
- **Queue identity and host key.** `tools/ssh_board.py` and `tools/sunstone.py ssh`
  match the run's epoch in the TXT record. They compare the SSH public key
  with the advertised fingerprint before giving OpenSSH the key under an
  alias. The pin binds the login to the discovery response. It relies on
  the LAN for the authenticity of that response.
- **A host key that lasts.** A board booted from its card keeps one Ed25519
  host key in the card's identity directory (ssh.md section 5), so
  `known_hosts` stays valid across boots. Queue runs keep their per-run key.
- **Credentials live on the card in plain files, as on Linux.** The threat
  model is the one Linux and Raspberry Pi OS use for `wpa_supplicant.conf`
  and `/etc/ssh`: whoever holds the card or controls the board holds its
  Wi-Fi passwords, host key and Bluetooth link keys. SunstoneOS keeps them
  out of logs, results and evidence, and loads the Wi-Fi credential at EL1
  into the existing credential record (`SS_WIFI_CREDENTIAL_ADDRESS`), so the
  supplicant path is unchanged. Encrypting them with a board-held key would
  protect only a card removed from the board; it needs a factory-programmed
  hardware key whose presence on these boards is unknown, and it would make a
  card moved to a replacement board lose its configuration. Applications are
  trusted ([application guide](../application-guide.md#limits-today)), so
  file permissions would add nothing either.
- **The host writes the card's first configuration.** `card init` writes the
  same files the board writes; there is no separate provisioning format.
- **Settings changed on the board persist.** The shell commands write the
  card's configuration through the FAT32 owner with the same write-then-rename
  publication `authorized_keys` already uses.
- **The test bench keeps working.** Boards served by `tools/board.py` must
  return to FEL at every reset (card-boot.md). The interactive login on those
  boards is a queued run, ended by `reboot usb` from the shell or by the
  runner's wait, after which the runner reclaims the board with `reboot usb`.

## Bench discovery and login

`tools/sunstone.py boards` browses `_ssh._tcp.local` using IPv4 multicast DNS.
The service instance uses the effective board name. The SRV record supplies
the target and port. The TXT fields are `name`, `run` (the 16-digit hexadecimal
queue epoch when present) and `fp` (OpenSSH SHA-256 fingerprint). The A record
resolves the SRV target. Addresses are displayed only on a terminal.

The FAT32 name file contains a DNS host label of 1 to 63 ASCII letters,
digits and interior hyphens, optionally followed by a line ending. The default
hash serializes the four chip SID registers in increasing order with each
word little-endian. The read-only bench image reads the file through the SD
loader. An image with the storage service reads it in the service's startup
pass ([SD card](../sd-card.md#the-storage-service)).

The responder runs the BSD-licensed lwIP `src/apps/mdns` sources from
[the pinned revision](https://github.com/lwip-tcpip/lwip/tree/af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75/src/apps/mdns).
The network owner runs its callbacks at one-shot deadlines and uses the
network allocator. One declared SSH service uses one service slot. The owner
withdraws the claimed records before fencing the radio transmit path.

`tools/sunstone.py ssh --port P [--minutes N] [--key K]` queues the shell
image with the public key and the mode as files on the bench volume
(`/input/authorized_keys`, `/input/mode`). Set
`SUNSTONE_WIFI_PROFILE` to the runner-managed profile for the bench. The run
ends when the user runs `reboot usb` in the shell, or at the end of the
runner's wait, when the runner sends `reboot usb` over USB0. Logging out does
not end it. `tools/sunstone.py` sets the wait (`board.py --run-seconds`) to the
login minutes plus 3 s for OS setup, 120 s for radio startup, 1 s for the
network fence and 3 s for radio cleanup.

## Set-up over USB

    tools/sunstone.py usb setup --ssid "Home network" --key ~/.ssh/id_ed25519.pub --name kitchen

This command gives a running board its Wi-Fi network, login key and name over
the cable that powers it. The board needs no network, login or restart, and
its card stays in. Each option may be given alone. The command asks for the
Wi-Fi passphrase and sends the PMK derived from it.

The board runs each setting as a `setup` command on its USB console
(`apps/os/console-setup.c`). The command writes the files that `card init`
writes, adds the key to those already there, and applies the network and the
name at once. Holding the cable is the authority to do so, so the same command
over SSH is refused.

## Shell settings

- `wifi scan` shows the SSID, signal strength and security in a terminal.
  `wifi join NAME [SSID]` saves a WPA2 network and applies it. The SSID
  defaults to NAME. Enter a passphrase or a 64-digit hexadecimal WPA2 PSK
  at the hidden prompt or on stdin. The board derives the PMK from a
  passphrase with the WPA supplicant's PBKDF2 implementation. A hexadecimal
  PSK supplies the PMK directly. Switching networks can end the SSH connection.
  `wifi list` shows each saved name and priority.
  `wifi forget NAME` removes the saved profile from future association.
  An active link can continue using its negotiated session keys until it
  disconnects.
- `bt scan` lists connectable LE peers by number and signal strength.
  `bt pair NUMBER` connects to that scan result and saves its bond. An
  advertised 128-bit service UUID can also select a peer. `bt list` numbers
  saved bonds, and `bt forget NUMBER` removes the selected bond.
- `hostname` shows the current name. `hostname NAME` saves the label and
  starts a new mDNS probe on the current link.

The saved Bluetooth bonds are installed by the first `bt` command once
Bluetooth is ready, so neither the application's start nor the shell waits
for Bluetooth.

The storage worker closes each temporary file before renaming it. The shell's
file commands and SFTP deny access to the Wi-Fi and Bluetooth credential
directories, including through FAT aliases. The card itself holds plain files.

A queued run's volume is in memory, so settings saved in its shell end with the
run. They persist on a board that booted from its card. [On the
bench](../boot-slots.md#on-the-bench) gives the way to write a card that stays
in the board.

## Card layout

The FAT32 data partition holds one directory, `/sunstone/`:

| File | Contents | Written by |
|---|---|---|
| `name` | The board's name, one line; absent means the default | host `card init`, shell `hostname` |
| `wifi/NAME` | One network: SSID, PMK and password, priority | host `card init`, shell `wifi join` |
| `ssh/authorized_keys` | OpenSSH lines, Ed25519 only | host, shell, SFTP |
| `ssh/host_key` | The board's Ed25519 host key | board, at first boot |
| `bt/bonds` | Bluetooth bond records (existing `ss_classic_bond_save` format) | board |

### File formats

For `card init`, `TARGET` is the mounted data partition or a regular image
file. Image editing uses mtools and accepts either a FAT32 volume or an MBR
card image with one FAT32 partition. Initialization adds the public key to
`authorized_keys` and preserves existing keys.

`name` contains one DNS host label and a newline. Each `wifi/NAME` file
holds the 256-byte Wi-Fi credential record ([Wi-Fi
credentials](../wifi-credentials.md)) followed by a signed 32-bit
little-endian priority. `card init` sets priority to zero. On the bench the
runner writes the file it delivers with `--wifi` into the bench volume's
`/sunstone/wifi/`. At startup the radio selects the available compatible network with
the highest priority. The filename identifies the configuration independently
of its SSID.

`ssh/authorized_keys` contains OpenSSH Ed25519 public-key lines.
`ssh/host_key` holds the 32 raw bytes of the Ed25519 seed. On first use the
SSH service writes the seed to a temporary file and closes it before renaming
it to `host_key`. An unreadable or malformed key fails startup so a storage
error cannot silently change the board's identity. `bt/bonds` uses the
existing [52-byte Bluetooth bond records](../../include/sunstone_bonds.h).
An absent bond file represents an empty pairing list.

## Stages

Each stage is one deliverable, gated once and run on the board once.

1. **Names and discovery.** Board name from the card or the SID hash; the
   lwIP mDNS responder with probing and conflict renaming; `_ssh._tcp` with
   its TXT record; DNS-SD discovery in `tools/ssh_board.py`; `tools/sunstone.py boards`. The host tool is Python standard
   library only, so it needs no Avahi. Board check: two queue runs at once on
   ports 3-1 and 3-3 give two names, both listed, and each `ssh` lands on the
   board it names; a forced name collision ends with one board renamed.
2. **Interactive login on bench boards.** `tools/sunstone.py ssh --port P
   [--minutes N]`: submits the shell image with the user's public key and a
   wait of N minutes, waits for that run's DNS-SD record, and runs `ssh`
   against the pinned host key. `reboot usb` in the shell ends the run, so
   the board returns to the queue early. Board check: a login of several
   minutes with an idle period, then `reboot usb` returning the board.
3. **Card configuration.** The `/sunstone/` layout, `card init`, the OS
   reading the configured networks into the credential record and the host
   key from the card. Board check: a card written by `card init` makes a
   radio image join Wi-Fi with no `--wifi` option, and two runs show the
   same host key fingerprint.
4. **The resident system image.** A card-booted image with Wi-Fi, mDNS, SSH,
   the shell and MicroPython that runs until power-off, on boards outside the
   bench. On a bench board it is tested through card boot's boot-once arming,
   so the next reset still returns to FEL. Board check: a card boot with no
   host action after arming, login by name, a second boot-once boot keeps the
   name and host key.
5. **Settings from the shell.** `wifi scan|join|forget|list`,
   `bt scan|pair|forget|list`, `hostname`, each persisted to the card and
   applied immediately. Board check: join a second network from the shell,
   reboot, the board rejoins it; pair a device, reboot, the bond restores.

Stages 1 through 3 serve the bench. The stage 4 resident image uses the same
card configuration.

<a id="the-stage-4-image-and-its-two-sessions"></a>
### The stage 4 image

The resident image is the SSH shell application (`-DSUNSTONE_APPLICATION=ssh-shell`;
MicroPython is on by default). It runs until the OS stops: `reboot`,
`reboot usb` or `halt` from the shell or over USB0. It writes its files (the
board name, the host key, network files and bonds) on the card's FAT32
partition, which the OS's write fence allows on every card the tools prepare
([boot slots](../boot-slots.md#the-os-writes-only-the-fat32-partition-and-an-opened-slot)).
Its slot holds only the image; `tools/card-boot.py` plans it from the ELF
([install, update and rollback](../boot-slots.md#install-update-and-rollback)),
and the plan's payload and header go to the card with mode 10 writes.

On a bench board the slot is tested with one boot-once run
(`tools/board.py submit IMG --kind cpu-return --lifetime resident
--boot-once-slot PLAN/plan.json --approved-by coordinator`). The runner
reclaims the serving OS with `reboot usb` when its wait (`--run-seconds`,
default 180 s) passes, and the next reset returns the board to FEL ([boot the card once](../board-runner.md#boot-the-card-once)).

The network file reaches the card through the shell: `wifi join NAME SSID`
reads the passphrase or a 64-hex-digit key from standard input and writes
`/sunstone/wifi/NAME`, and `wifi forget NAME` removes it. SFTP cannot read or
write `/sunstone/wifi` or `/sunstone/bt` (`network/ssh/ssh_files.c`).

When the card is opened after a card boot, the OS's SD platform takes the
card over from boot0's transfer state: PF0 to PF5 in the SD function, the
SMHC0 bus gate open and its reset released. It resets the controller before
the first command, as it does from the reset state that FEL leaves
(`a733_mmc_sd0_inherited_mux` in `include/a733_mmc_platform.h` and the
BASELINE and ENABLE steps in `drivers/storage/a733_mmc_platform.c`). Stage 2
admits and keeps the same state (`boot/a733/stage2/admission.c`).

Stage 4 is board-qualified on port 3-1 (2026-12-12, slot A generation 9,
[evidence](../evidence/board-setup.jsonl)). The slot format of that date
carried a session beside the image with a 300 s run bound, which ended each
boot:

- **Install.** A FEL run of the image saved the network file with
  `wifi join bench`, and `wifi list` showed `bench 0`. The board advertised
  `sunstone-ea9684` with host key
  `SHA256:pYUtCIgiBH9eTRY82BJYcanUOnNCtUboaqebuA3OLIY`
  (`1797128065345625367-a785c7b5`).
- **Boot 1.** With no host action after arming, the client found the board
  by name 23.3 s after submission, with the same host key; `wifi list`
  showed `bench 0`; logout ended the bounded session. The board returned
  40.8 s after submission with GP2 `0x0c0240b1`, LAST `0x01115000` and a
  zero fault word (`1797130497543643313-9bec1148`).
- **Boot 2.** The same name and host key; `wifi forget bench` exited 0 and
  `wifi list` was then empty, so the scratch card holds no network file;
  `reboot` ended the session with the same return record, 40.8 s after
  submission (`1797130556281932566-2a63dd67`).

Two earlier boot-once runs of this stage failed and led to the current
image:

- In `1797128588474980066-24eefb4f` the supervisor stopped renewal 12.15 s
  after power-on because the radio service was silent or stale (stop detail
  `0xa`); no other failure was recorded and nobody logged in. The cause is
  not known: the failure did not recur in the three later boots. When a
  service stops renewal now, the supervisor's failure record carries the
  radio's state word (`board_radio_state` in `apps/os/board-radio.c`) as its
  value and the reason, the service named and the age of the stop
  (`board_resident_stop_record` in `apps/os/services.c`) as its caller word.
- In `1797130139584938171-bc63d87b` login, `wifi list` and logout worked,
  but after the completion stop closed admission the radio's failure
  shutdown found its deadline passed and recorded a failure, so the fault
  word was `0xfa5b0400`. A finished application's stop is the result, so
  `board_fail_note` (`apps/os/main.c`) records nothing after it.
