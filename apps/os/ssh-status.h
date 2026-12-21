#ifndef SUNSTONE_OS_SSH_STATUS_H
#define SUNSTONE_OS_SSH_STATUS_H
#include <stdint.h>

enum os_ssh_phase {
    OS_SSH_IDLE,
    OS_SSH_CONFIGURING,
    OS_SSH_STARTING_SERVER,
    OS_SSH_OPENING_LISTENER,
    OS_SSH_LISTENING,
    OS_SSH_STOPPED,
    OS_SSH_OWNER_FAILED,
    OS_SSH_BAD_CONFIG,
    OS_SSH_CONFIG_MEMORY,
    OS_SSH_CARD_UNAVAILABLE,
    OS_SSH_IDENTITY_FAILED,
    OS_SSH_PYTHON_FAILED,
    OS_SSH_ENTROPY_FAILED,
    OS_SSH_SERVER_FAILED,
    OS_SSH_NETWORK_FAILED,
    OS_SSH_LISTEN_FAILED,
};

struct os_ssh_status {
    uint16_t phase, port;
    int32_t detail;
};

struct os_ssh_status os_ssh_status_read(void);
const char *os_ssh_status_reason(unsigned phase);

#endif
