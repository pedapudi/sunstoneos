# Setting up a board: names, networks, keys and a login

SunstoneOS can take its Wi-Fi profiles, SSH login keys and name from the
card or accept settings over USB0 after boot. The SSH shell image combines
the writable FAT32 storage service, Wi-Fi, discovery and SSH.
[Card boot](card-boot.md) · [SSH](ssh.md)

## What a user does

1. Install a bootable SunstoneOS image using the
   [card installation procedure](../boot-slots.md#install-update-and-rollback).
2. To configure the card on the host, run
   `tools/sunstone.py card init TARGET --wifi PROFILE --key ~/.ssh/id_ed25519.pub [--name NAME]`.
   `PROFILE` names a saved host credential. This command writes configuration files.
   For a board with its card installed, power it on and use
   [USB setup](#set-up-over-usb).
3. Once Wi-Fi has an address, use `tools/sunstone.py boards` to find the
   advertised name, then connect with `ssh NAME.local`.
4. Use `wifi`, `bt`, `hostname` or `locale` in the SSH shell to inspect
   and change settings. Use the [USB console](system-information.md#diagnostics-over-usb)
   when the board is running without a network.

A bench board gets a login for one queued run through
`tools/sunstone.py ssh --port P [--minutes N]`.

## Requirements and their reasons

- Every board has a stable name and host key. The default name is
  `sunstone-` followed by six hex digits of the SHA-256 digest of the
  string `sunstone-name` followed by the chip SID. The card's name file
  overrides the default. mDNS probes for conflicts and adds a numeric
  suffix when necessary.
- A card-booted SSH image keeps its Ed25519 host key in the card's
  identity directory. The bench SSH client matches the run's epoch and
  compares the presented key with the DNS-SD fingerprint before giving
  the key to OpenSSH. Discovery depends on trust in the LAN.
- The card holds Wi-Fi credentials, the host key and Bluetooth link keys
  in plain files. Card possession grants access to these files. The
  settings paths share the storage service and publish replacements
  through temporary files. [SSH identity](ssh.md) ·
  [Wi-Fi credentials](../wifi-credentials.md)

## Bench discovery and login

`tools/sunstone.py boards` browses `_ssh._tcp.local` using IPv4 multicast DNS.
The service instance uses the effective board name. The SRV record supplies
the target and port. The TXT fields are `name`, `run` (the 16-digit hexadecimal
queue epoch when present) and `fp` (OpenSSH SHA-256 fingerprint). The A record
resolves the SRV target. Addresses are displayed only on a terminal.

The FAT32 name file contains a DNS host label of 1 to 63 ASCII letters,
digits and interior hyphens, optionally followed by a line ending. The default
hash serializes the four chip SID registers in increasing order with each
word little-endian. The SSH service reads the name from the mounted volume when it first
announces itself, so a saved USB change made before Wi-Fi comes up takes
effect in that announcement.

The responder runs the BSD-licensed lwIP `src/apps/mdns` sources from
[the pinned revision](https://github.com/lwip-tcpip/lwip/tree/af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75/src/apps/mdns).
The network owner runs its callbacks at one-shot deadlines and uses the
network allocator. One declared SSH service uses one service slot. The owner
withdraws the claimed records before fencing the radio transmit path.

`tools/sunstone.py ssh --port P [--minutes N] [--key K]` queues the shell
image with the public key at `/input/authorized_keys` on the bench volume.
Pass `--wifi PROFILE` or set `SUNSTONE_WIFI_PROFILE` to a runner-managed
profile. The run
ends when the user runs `reboot usb` in the shell, or at the end of the
runner's wait, when the runner sends `reboot usb` over USB0. Logging out does
not end it. `tools/sunstone.py` sets the wait (`board.py --run-seconds`) to the
login minutes plus 3 s for OS setup, 120 s for radio startup, 1 s for the
network fence and 3 s for radio cleanup.

## Set-up over USB

    tools/sunstone.py usb --port P setup --ssid "Home network" --key ~/.ssh/id_ed25519.pub --name kitchen

Connect to the running OS on USB0. Omit `--port P` when exactly one OS
device is attached. The tool holds the selected port lock and keeps the same
USB channel open for the entire sequence. A queued run that holds the port
takes precedence. Use any combination of `--name`,
`--locale`, `--key` and `--ssid`. The host prompts for the WPA2
passphrase and sends the derived PMK over USB. The name, locale, key and
network are separate commands in that order. Each successful change is
saved independently. At the first failure the tool lists confirmed saves,
the setting to check and the remaining settings it skipped. A lost reply
leaves the last save uncertain. Follow the port recovery instructions
before checking that setting.

The board requires a writable FAT32 volume and the USB setup command.
Check for it with `tools/sunstone.py usb --port P run 'help setup'`.
Build the workload with `-DSUNSTONE_MANAGEMENT=usb` for cable provisioning
or `-DSUNSTONE_MANAGEMENT=ssh` to enable network login as well.
[Image selection](ssh.md#2-layers-and-placement)

Only the local USB console accepts the settings command. A
saved network is handed to the radio owner for a new association when
needed. The command's success confirms the save. Use `wifi status` over
USB to check association and address acquisition before trying SSH. The
name is saved for the next announcement and can also be applied to a live
announcement. An SSH service using card identity reads the card's login keys at authentication.

`--locale ll_CC` (or `ll`) saves the locale and `none` removes it. Its
territory selects the Wi-Fi rules from the radio's regulatory table, so it
must be where the board is, not only a language preference. The radio
consults it before its first association scan. Reboot after changing or
clearing it on a running station that has already applied a territory.
[Host setup](../../tools/sunstone.py) · [Setup handler](../../apps/os/console-setup.c) ·
[Region selection](../../apps/os/board-radio.c)

## If the board does not appear

On a running OS image, substitute the host port for `P`. Check the linked
commands first. The SSH shell image provides the Wi-Fi commands.

```sh
tools/sunstone.py usb --port P run help
tools/sunstone.py usb --port P run 'wifi status'
tools/sunstone.py usb --port P run 'info app'
tools/sunstone.py usb --port P run dmesg
tools/sunstone.py boards
```

If association failed, inspect the saved profile and the locale setting.
If associated without an address, check DHCP. If the board has an address
but discovery is empty, check multicast reachability and try the address
directly with the expected host key. If SSH refuses the connection, check
the image and startup log. The application can accept the SSH configuration
before the listener opens. A login rejection after connection points to a
different step. Check that the intended public key is installed.
[SSH startup limits](../status/ssh.md#open-work)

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
  `bt pair NUMBER` connects to that scan result and saves its bond.
  `bt pair UUID` scans for the first connectable peer advertising that service.
  Use `0x` and four hex digits for a 16-bit UUID (like `0x1812`) or a
  hyphenated 128-bit UUID. Bare decimal numbers select scan results.
  `bt list` numbers saved bonds, and `bt forget NUMBER` removes the selected bond.
- `hostname` shows the current name. `hostname NAME` saves the label and
  starts a new mDNS probe on the current link.
- `locale` shows the saved locale. `locale ll_CC` (or `locale ll`) changes it
  and `locale none` clears it, with the same restart requirement as USB setup.
  Its territory selects the Wi-Fi rules, so it must be where the board is.

The saved Bluetooth bonds are installed by the first `bt` command once
Bluetooth is ready, so neither the application's start nor the shell waits
for Bluetooth.

The storage worker closes each temporary file before renaming it. The shell's
file commands and SFTP deny access to the Wi-Fi and Bluetooth credential
directories, including through FAT aliases. The card itself holds plain files.

Settings follow the mounted volume. A RAM-only bench volume loses its
settings at the end of the run. A writable card mount persists them across
power cycles. [Bench card setup](../boot-slots.md#on-the-bench)

## Card layout

The FAT32 data partition holds one directory, `/sunstone/`:

| File | Contents | Written by |
|---|---|---|
| `name` | The board's name on one line. An absent file selects the default. | host, SSH shell, USB setup |
| `locale` | `ll_CC` or `ll` and newline | SSH shell, USB setup |
| `wifi/NAME` | SSID, WPA2 credential and priority | host, SSH shell, USB setup |
| `ssh/authorized_keys` | OpenSSH lines, Ed25519 only | host, USB setup, SFTP |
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

<a id="stages"></a>
## Qualification

- Board runs demonstrated simultaneous discovery with a name collision,
  a bench session with a minute idle, and repeat card boot using the same
  name and card-installed host key. The card-boot login pair used the
  earlier bounded image. Card-profile, hostname and Bluetooth bond
  persistence were exercised on scratch media. An associated scan replied
  in 5.333 s and the terminal continued. Reassociation closed the board's
  connection during a profile change while the client remained open.
  [Board setup evidence](../evidence/board-setup.jsonl)
- A board boot without a saved network joined, published the configured
  name and accepted a new SSH key supplied over USB, within 26 s of start
  and without reboot. This demonstration is reported in the change record
  at `0932612f3`. The host setup check models file updates, refusal on
  SSH, duplicate keys and locale set/clear. It uses an immediate radio
  response. [Host setup check](../../checks/console-setup.c)
- The next operator check is a cold boot of the supported card image
  with no Wi-Fi profile or login key. Over USB, inspect the disconnected
  state, save a locale and credentials, check status through DHCP,
  log in with the new key, and verify persistence after a power cycle.
  Include a rejected write and confirm that USB diagnostics remain
  available after a failed association.

<a id="the-stage-4-image-and-its-two-sessions"></a>
<a id="the-stage-4-image"></a>
### The resident image

Build the shell image with `-DSUNSTONE_APPLICATION=ssh-shell`.
MicroPython is enabled by default. The slot contains the image and the
FAT32 partition holds its settings. On a bench board the runner can arm
one card boot and reclaim the OS with `reboot usb` at its deadline.
[Install, update and rollback](../boot-slots.md#install-update-and-rollback) ·
[Boot the card once](../board-runner.md#boot-the-card-once)
