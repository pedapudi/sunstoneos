#ifndef SSH_SHELL_BLUETOOTH_SETTINGS_H
#define SSH_SHELL_BLUETOOTH_SETTINGS_H

#include <stdint.h>
struct ss_ssh_run;

int shell_bluetooth(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until);

#endif
