#ifndef SUNSTONE_OS_SSH_CONTROL_H
#define SUNSTONE_OS_SSH_CONTROL_H
#include "ssh.h"
extern const struct ssh_command os_ssh_control_commands[];
extern const size_t os_ssh_control_command_count;
int os_ssh_request_restart(void);
#endif
