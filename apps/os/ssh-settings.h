#ifndef SUNSTONE_OS_SSH_SETTINGS_H
#define SUNSTONE_OS_SSH_SETTINGS_H
#include "sunstone_ssh.h"

/* The board's settings commands, which the SSH service declares beside the application's and runs in a task of its own
 * (apps/os/ssh.c): every image with the service has them whatever its application. A run is taken by ss_ssh_board_setting,
 * which returns 2 for arguments it refuses. */
extern const struct ss_ssh_command os_ssh_board_commands[];
/* The count: the last command, bt, is there only in an image that links apps/os/ssh-bluetooth-settings.c, which also
 * defines the image's BLE declaration (ss_ble) and so serves an application that declares none of its own. */
size_t os_ssh_board_command_count(void);
int ss_ssh_board_setting(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until_us);

int shell_wifi(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until);
/* While set, an interrupt or the end of the run also wakes the calling task from os_application_wait_ready. */
void os_ssh_watch(struct ss_ssh_run *run, int on);
int shell_write(struct ss_ssh_run *run, const char *s, uint64_t until);
#endif
