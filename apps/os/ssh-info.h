#ifndef SUNSTONE_OS_SSH_INFO_H
#define SUNSTONE_OS_SSH_INFO_H

#include "ssh.h"
#include "obs-view.h"

extern const struct ssh_command os_ssh_info_commands[];
extern const size_t os_ssh_info_command_count;
size_t os_console_command_count(void);

#endif
