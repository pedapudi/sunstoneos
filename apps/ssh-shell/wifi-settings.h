#ifndef SUNSTONE_SHELL_WIFI_SETTINGS_H
#define SUNSTONE_SHELL_WIFI_SETTINGS_H
#include "sunstone_ssh.h"

int shell_wifi(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until);
int shell_write(struct ss_ssh_run *run, const char *s, uint64_t until);
#endif
