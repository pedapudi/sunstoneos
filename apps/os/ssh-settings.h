#ifndef SUNSTONE_OS_SSH_SETTINGS_H
#define SUNSTONE_OS_SSH_SETTINGS_H
#include "sunstone_ssh.h"

int shell_wifi(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until);
/* While set, an interrupt or the end of the run also wakes the calling task from os_application_wait_ready. */
void os_ssh_watch(struct ss_ssh_run *run, int on);
int shell_write(struct ss_ssh_run *run, const char *s, uint64_t until);
#endif
