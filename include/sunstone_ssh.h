/* The SSH server, an OS service (docs/designs/ssh.md). An image has it when its application lists
 * sunstone-a733-os-ssh in LIBRARIES, and it serves once the application calls ss_ssh_serve: no call, no server. It runs
 * on the service cores and serves on the board's Wi-Fi network while the radio's serve stage keeps the network up
 * (apps/board/radio.h BOARD_RADIO_STAGE_SERVE). */
#ifndef SUNSTONE_SSH_H
#define SUNSTONE_SSH_H

#include <stddef.h>
#include <stdint.h>

struct ss_ssh {
    uint16_t port;                      /* 0: 22 */
    /* The public keys that may log in, in OpenSSH's authorized_keys format; only ssh-ed25519 lines without options
     * grant. The server copies them during the call, so a session input (ss_grant()->regions) serves. */
    const void *authorized_keys;
    size_t authorized_keys_bytes;
    /* 0: no announce. Otherwise, while no connection is open the service broadcasts one UDP datagram a second to this
     * port, so that a host on the network learns the board's address (it has no name service). The datagram is
     * SS_SSH_ANNOUNCE_MAGIC, the session's run identity (8 bytes), the SSH port (2 bytes) and the host key's Ed25519
     * public key (32 bytes), integers little-endian (tools/ssh_board.py). The datagram is not authenticated: the host
     * key in it serves a host's known_hosts only as far as the network is trusted. */
    uint16_t announce;
};
#define SS_SSH_ANNOUNCE_MAGIC "sunstone-ssh"
#define SS_SSH_ANNOUNCE_BYTES (sizeof(SS_SSH_ANNOUNCE_MAGIC) - 1u + 8u + 2u + 32u)

/* 1 when the service has taken the configuration; it listens once the radio's network is up and serves until the
 * session ends. 0 when the image lacks the service, the call repeats, or the arguments are refused. */
int ss_ssh_serve(const struct ss_ssh *config);

#endif
