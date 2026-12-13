#ifndef SUNSTONE_OS_SSH_CONTROL_H
#define SUNSTONE_OS_SSH_CONTROL_H
#include "ssh.h"
extern const struct ssh_command os_ssh_control_commands[];
extern const size_t os_ssh_control_command_count;
int os_ssh_restart_allowed(void);
/* After the reply has gone and been acknowledged (or the connection's RTO has passed): RETURN (OS_STOP_RETURN) finishes
 * the application; a resident target starts that stop (apps/os/cpu-return.h). */
void os_ssh_restart_reply(unsigned target);
#endif
