# Setting up a board: names, networks, keys and a login

SunstoneOS reads Wi-Fi profiles, Secure Shell (SSH) login keys, and its
network hostname from the microSD card's FAT32 data partition, and can also
receive those settings over USB0 after boot. The `ssh-shell` image combines
the writable FAT32 storage service, Wi-Fi, local-network discovery, and
SSH. [Card boot](card-boot.md) · [SSH](ssh.md)

## What a user does

1. Install a bootable SunstoneOS image onto a microSD card following the
   [card installation procedure](../boot-slots.md#install-update-and-rollback).
2. Provision the card on a Linux host by running
   `tools/sunstone.py card init TARGET --key ~/.ssh/id_ed25519.pub [--name NAME] [--wifi PROFILE]`,
   where `PROFILE` names a saved host Wi-Fi credential. Omit `--wifi` to
   leave existing profiles and priorities unchanged. The board can still
   join saved networks. To defer all setup until after boot,
   insert the card, power on the board, and configure it over
   [USB setup](#set-up-over-usb).
3. Once Wi-Fi obtains an IPv4 address, run `tools/sunstone.py boards` to
   discover the advertised name, then log in with `ssh NAME.local`.
4. Use `wifi`, `bt`, `hostname`, or `locale` inside the SSH shell to view
   or update settings. Use the
   [USB console](system-information.md#diagnostics-over-usb) whenever the
   board has no network connection.

For a single queued bench session without modifying a card, run
`tools/sunstone.py ssh --port P [--minutes N]`.

## Requirements and their reasons

- Every board has a stable default hostname and SSH host key. The default
  hostname is `sunstone-` followed by six hexadecimal digits of the SHA-256
  digest of `sunstone-name` concatenated with the chip's Security ID (SID).
  `/sunstone/name` overrides that default. Multicast Domain Name System
  (mDNS) probes for name collisions and appends a numeric suffix when
  needed.
- A card-booted SSH image stores its Ed25519 host key on the card so the
  identity persists across reboots. During a bench SSH session, the host
  tool matches the run's boot epoch and checks the presented key against
  the DNS Service Discovery (DNS-SD) fingerprint before passing the key to
  OpenSSH. Local-network discovery assumes a trusted LAN.
- Wi-Fi credentials, the SSH host key, and Bluetooth link keys are stored
  as plain files on the FAT32 partition, so physical possession of the card
  grants access to them. All settings paths share the storage service and
  commit updates atomically via temporary files. [SSH identity](ssh.md) ·
  [Wi-Fi credentials](../wifi-credentials.md)

## Bench discovery and login

`tools/sunstone.py boards` browses `_ssh._tcp.local` over IPv4 mDNS. Each
instance uses the board's effective hostname. The `SRV` record carries
target host and port, the `TXT` record carries `name`, `run` (16-digit hex
queue epoch when on a bench run), and `fp` (OpenSSH SHA-256 host-key
fingerprint), and the `A` record resolves the IPv4 address. IP addresses
are printed only when stdout is a terminal.

`/sunstone/name` holds one DNS host label (1 to 63 ASCII letters, digits,
and interior hyphens) with an optional trailing newline. Default-name
hashing serializes the four chip SID words in increasing order as
little-endian 32-bit integers. Because the SSH service reads `/sunstone/name`
when first announcing itself, a hostname saved over USB before Wi-Fi comes
up takes effect on that initial announcement.

The mDNS responder runs the BSD-licensed lwIP `src/apps/mdns` sources from
[the pinned revision](https://github.com/lwip-tcpip/lwip/tree/af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75/src/apps/mdns)
inside the network owner using one-shot timers and the network allocator.
One SSH service uses one responder slot, and the owner withdraws its
records before fencing radio transmission at shutdown.

`tools/sunstone.py ssh --port P [--minutes N] [--key K]` queues `ssh-shell`
with the public key placed at `/input/authorized_keys` in the RAM bench
volume. Pass `--wifi PROFILE` or set `SUNSTONE_WIFI_PROFILE` to select a
runner-managed Wi-Fi credential. The run ends when you run `reboot usb` in
the shell or when the runner's `--run-seconds` timer expires and sends
`reboot usb` over USB0. Simply logging out of SSH keeps the board running.
`tools/sunstone.py` sets `--run-seconds` to the requested login minutes
plus 3 s for OS setup, 120 s for radio startup, 1 s for network fencing,
and 3 s for radio cleanup.

## Set-up over USB

```sh
tools/sunstone.py usb --port P setup --ssid "Home network" --key ~/.ssh/id_ed25519.pub --name kitchen
```

This command talks to the running OS over USB0 (omit `--port P` when only
one SunstoneOS USB device is connected). The tool takes the port lock and
reuses one USB channel for the full sequence. A queued bench worker holding
the port takes precedence. You may combine `--name`, `--locale`, `--key`,
and `--ssid` in any subset. For `--ssid`, the host prompts locally for the
WPA2 passphrase and sends only the derived Pairwise Master Key (PMK) over
USB. Changes apply in the order name, locale, key, and Wi-Fi network, and
each confirmed write persists independently. If a step fails, the tool
prints which settings succeeded, which setting to inspect, and which were
skipped. If the USB reply is lost, follow port recovery before checking the
last setting.

USB setup requires a writable FAT32 volume and the linked setup command
(verify with `tools/sunstone.py usb --port P run 'help setup'`). Build
applications with `-DSUNSTONE_MANAGEMENT=usb` for cable setup alone or
`-DSUNSTONE_MANAGEMENT=ssh` for cable setup plus background SSH
([image selection](ssh.md#2-layers-and-placement)).

Only the local USB0 console accepts `setup` (SSH rejects it). A saved Wi-Fi
profile is handed immediately to the radio owner to trigger association,
and a saved name takes effect on the next announcement or updates an active
mDNS announcement. Run `wifi status` over USB to verify association and
Dynamic Host Configuration Protocol (DHCP) lease before attempting SSH. An
SSH server using card identity reads `/sunstone/ssh/authorized_keys` on
each login attempt.

`--locale ll_CC` (or `ll`) saves the regulatory territory, and `none`
clears it. Because the territory selects Wi-Fi channel and transmit-power
rules from the radio's regulatory table, set it to the board's actual
country. The radio reads the locale before its first association scan, so
reboot after changing or clearing it once the station has already applied a
territory. [Host setup](../../tools/sunstone.py) ·
[Setup handler](../../apps/os/console-setup.c) ·
[Region selection](../../apps/os/board-radio.c)

## If the board does not appear

Substitute the host USB port for `P` and inspect the running board over
USB0 (`ssh-shell` provides the Wi-Fi commands).

```sh
tools/sunstone.py usb --port P run help
tools/sunstone.py usb --port P run 'wifi status'
tools/sunstone.py usb --port P run 'info app'
tools/sunstone.py usb --port P run dmesg
tools/sunstone.py boards
```

If Wi-Fi failed to associate, inspect the saved profile and locale. If
associated without an IPv4 address, investigate DHCP. If the board has an
IPv4 address while `boards` returns nothing, verify LAN multicast and try
connecting directly by IP address with the expected host key. If SSH
refuses the TCP connection, check the linked image and `dmesg` startup log
(an application can accept SSH configuration before the listener opens). A
login rejection after connecting points to `/sunstone/ssh/authorized_keys`
mismatch ([SSH startup limits](../status/ssh.md#open-work)).

## Shell settings

- `wifi scan` lists visible SSIDs, signal strengths, and security modes on
  a terminal. `wifi join NAME [SSID]` saves and applies a WPA2 profile
  (defaulting SSID to `NAME`), reading a passphrase or 64-hex-digit
  Pre-Shared Key (PSK) from a hidden prompt or stdin and deriving the PMK
  via `wpa_supplicant`'s PBKDF2 implementation when given a passphrase.
  Switching networks can drop the active SSH session. `wifi list` prints
  saved names and priorities, and `wifi forget NAME` removes a profile for
  future scans while leaving an active link running until disconnect.
- `bt scan` lists connectable Bluetooth Low Energy (LE) peers by index and
  signal strength. `bt pair NUMBER` bonds with a listed scan result, while
  `bt pair UUID` scans for the first connectable peer advertising a 16-bit
  hex UUID (`0x1812`) or hyphenated 128-bit UUID. `bt list` numbers saved
  bonds, and `bt forget NUMBER` deletes one.
- `hostname` prints the active hostname, and `hostname NAME` saves a new
  label and initiates a fresh mDNS probe on the active link.
- `locale` prints the saved locale, `locale ll_CC` (or `ll`) updates it,
  and `locale none` clears it, with the same reboot requirement as USB
  setup once a territory has been applied.

Saved Bluetooth bonds load lazily on the first `bt` command after Bluetooth
is ready, so neither application startup nor the SSH shell blocks waiting
for Bluetooth.

The storage worker closes every temporary file before renaming it into
place. Shell file commands and SSH File Transfer Protocol (SFTP) block
access to Wi-Fi and Bluetooth credential directories, including through
short FAT aliases, while the underlying microSD card still holds plain
files. Settings follow the mounted volume, so RAM bench runs discard
changes at reset while writable microSD boots retain them across power
cycles ([bench card setup](../boot-slots.md#on-the-bench)).

## Card layout

All persistent board settings live under `/sunstone/` on the FAT32 data
partition.

| File | Contents | Written by |
|---|---|---|
| `name` | Board hostname on one line (absent selects the default `sunstone-<hash>`) | host, SSH shell, USB setup |
| `locale` | `ll_CC` or `ll` followed by a newline | SSH shell, USB setup |
| `wifi/NAME` | SSID, WPA2 credential, and priority | host, SSH shell, USB setup |
| `ssh/authorized_keys` | OpenSSH public-key lines (Ed25519 only) | host, USB setup, SFTP |
| `ssh/host_key` | 32-byte raw Ed25519 seed | board, on first boot |
| `bt/bonds` | 52-byte version-1 Bluetooth bond records | board |

### File formats

For `tools/sunstone.py card init`, `TARGET` may be a mounted FAT32
directory or an image file (edited via `mtools`, supporting either a raw
FAT32 volume or an MBR disk image with one FAT32 partition). Initialization
appends the public key to `authorized_keys` without erasing existing keys.

`name` holds one DNS host label and a newline. Each `wifi/NAME` file holds
the 256-byte Wi-Fi credential record
([Wi-Fi credentials](../wifi-credentials.md)) followed by a signed 32-bit
little-endian priority (`card init` writes 0). On a bench run with
`--wifi`, the runner places that record inside `/sunstone/wifi/`. At
startup, the radio chooses the highest-priority visible compatible network.
The filename identifies the profile independently of its SSID.

`ssh/authorized_keys` accepts only OpenSSH Ed25519 public-key lines (up to
4,096 bytes total). `ssh/host_key` stores the 32-byte Ed25519 seed, created
on first boot via a closed temporary file renamed into place. A corrupted
or unreadable host key aborts SSH startup so a storage fault cannot
silently replace board identity. `bt/bonds` holds
[52-byte bond records](../../include/sunstone_bonds.h), and an absent file
means zero saved bonds.

<a id="stages"></a>
## Qualification

- Physical board runs exercised simultaneous mDNS discovery with a name
  collision, a one-minute idle bench SSH session, repeated card boots
  preserving hostname and host key, and scratch-card persistence for Wi-Fi
  profiles, hostnames, and Bluetooth bonds. An associated Wi-Fi scan
  completed in 5.333 s without dropping the terminal, and switching
  profiles closed the board's connection cleanly.
  [Board setup evidence](../evidence/board-setup.jsonl)
- A board booted with no saved Wi-Fi profile joined a network, advertised
  its configured hostname, and accepted a new SSH key over USB within 26 s
  of startup without rebooting (recorded at commit `0932612f3`). The host
  check (`checks/console-setup.c`) verifies atomic file replacement,
  refusal over SSH, duplicate-key handling, and locale set and clear using
  a mocked immediate radio response.
- Remaining operator qualification is a cold boot of the supported card
  image with no Wi-Fi profile or SSH key, verifying disconnected USB
  diagnostics, saving locale and credentials over USB, observing DHCP and
  SSH login with the new key, confirming persistence across a power cycle,
  and verifying that USB diagnostics stay reachable after a rejected write
  or failed association.

<a id="the-stage-4-image-and-its-two-sessions"></a>
<a id="the-stage-4-image"></a>
### The resident image

Build the interactive shell image with `-DSUNSTONE_APPLICATION=ssh-shell`
(MicroPython is enabled by default). The active boot slot holds the image
and the FAT32 partition holds its settings. On a bench board, the runner
can arm a single card boot and reclaim the board with `reboot usb` at the
deadline.
[Install, update and rollback](../boot-slots.md#install-update-and-rollback) ·
[Boot the card once](../board-runner.md#boot-the-card-once)
