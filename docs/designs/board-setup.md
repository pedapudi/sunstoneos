# Setting up a board: names, networks, keys and a login

**Status.** Names, discovery and the bench login are implemented. Card provisioning,
resident SSH and settings commands remain design work. This builds on
the SSH server ([ssh.md](ssh.md)), the Wi-Fi credential record
([wifi-credentials.md](../wifi-credentials.md)), Bluetooth bond files
([include/sunstone_bonds.h](../../include/sunstone_bonds.h)) and autonomous
card boot ([card-boot.md](card-boot.md), board-qualified on port 3-3).

## What a user does

1. Write a SunstoneOS card on the host and give it the networks and public keys
   to use: `tools/sunstone.py card init --wifi NAME --key ~/.ssh/id_ed25519.pub
   [--name NAME]`.
2. Power the board. It joins a configured network and answers SSH.
3. List the boards on the network with `tools/sunstone.py boards` and log in
   with `ssh sunstone-3f9a2c.local`, or with the name the user chose.
4. Change settings on the board from the shell: `wifi scan`, `wifi join`,
   `wifi forget`, `bt scan`, `bt pair`, `bt forget`, `hostname`. Each change
   is written to the card and applies on the next boot as well as now.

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
  free name (`-2`, `-3`, RFC 6762 section 9) and logs it. It advertises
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
- **Credentials at rest stay with the board.** Wi-Fi passwords and PMKs on the
  card are encrypted with a key derived from a secret only that board can read
  (the A733's secure storage key or another eFuse-held secret reachable only at
  EL3 or EL1). A card moved to another board, or read on a host, yields no
  credential. Decryption happens at EL1 into the existing credential record
  (`SS_WIFI_CREDENTIAL_ADDRESS`, EL1-only), so the supplicant path is
  unchanged. Authorized keys and Bluetooth bonds stay in their existing files;
  link keys are encrypted the same way. If no such secret is reachable, that
  is reported, and credentials are not written to the card in clear text.
- **The host writes the card's first configuration.** `card init` encrypts
  nothing itself. It writes the credential in a provisioning file that the
  board encrypts and replaces on first boot, and it states that the
  provisioning file holds the credential in clear text until then.
- **Settings changed on the board persist.** The shell commands write the
  card's configuration through the FAT32 owner with the same write-then-rename
  publication `authorized_keys` already uses.
- **The test bench keeps working.** Boards served by `tools/board.py` must
  return to FEL at every reset (card-boot.md). The interactive login on those
  boards is a queued run with a declared lifetime, ended by the run's own
  deadline or by the user logging out, never a resident image.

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
loader. An image with the SSH file service reads it from its existing mount.

The responder runs the BSD-licensed lwIP `src/apps/mdns` sources from
[the pinned revision](https://github.com/lwip-tcpip/lwip/tree/af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75/src/apps/mdns).
The network owner runs its callbacks at one-shot deadlines and uses the
network allocator. One declared SSH service uses one service slot. The owner
withdraws the claimed records before fencing the radio transmit path.

`tools/sunstone.py ssh --port P [--minutes N] [--key K]` queues a returning
shell image with the public key and an interactive mode input. Set
`SUNSTONE_WIFI_PROFILE` to the runner-managed profile for the bench. The SSH service
counts authenticated connections so the host's key scan cannot end the run.
A closed final connection wakes the application to withdraw the records and
stop the service. The session deadline bounds runs without a logout.

## Card layout

The FAT32 data partition holds one directory, `/sunstone/`:

| File | Contents | Written by |
|---|---|---|
| `name` | The board's name, one line; absent means the default | host `card init`, shell `hostname` |
| `wifi/NAME.cred` | One network: SSID, encrypted PMK and password, priority | board (from provisioning or `wifi join`) |
| `wifi/NAME.provision` | One network in clear text, consumed at first boot | host `card init` |
| `ssh/authorized_keys` | OpenSSH lines, Ed25519 only | host, shell, SFTP |
| `ssh/host_key` | The board's Ed25519 host key, encrypted like credentials | board, at first boot |
| `bt/bonds` | Bluetooth bond records, link keys encrypted | board |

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
   lifetime of N minutes, waits for that run's DNS-SD record, and runs `ssh`
   against the pinned host key. Logging out of the last connection ends the
   run, so the board returns to the queue early. Board check: a session of
   several minutes with an idle period, then logout returning the board.
3. **Card configuration and protected credentials.** The `/sunstone/` layout,
   the board-held key and the encryption of credentials, host keys and link
   keys, `card init`, and the first-boot provisioning. Board check: a card
   provisioned on the host joins Wi-Fi from its encrypted record, and the
   same card in a simulated second board (a different key) refuses to decrypt.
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

Stages 1 and 2 serve the bench today. Stage 3 precedes 4 so that no card ever
holds a credential in clear text beyond provisioning.
