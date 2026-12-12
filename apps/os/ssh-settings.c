#include "ssh-settings.h"
#include "ssh-bluetooth-settings.h"
#include "sunstone_board_name.h"
#include <string.h>

int ss_ssh_board_setting(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until)
{
    if (argc < 1) return 2;
    if (!strcmp(argv[0], "wifi")) return shell_wifi(run, argc, argv, until);
    if (!strcmp(argv[0], "bt")) return shell_bluetooth(run, argc, argv, until);
    if (strcmp(argv[0], "hostname") || argc > 2) {
        shell_write(run, "usage: hostname [NAME]\n", until);
        return 2;
    }
    char name[SS_BOARD_NAME_MAX + 1];
    if (os_ssh_hostname(name, argc == 2 ? argv[1] : NULL)) {
        shell_write(run, "Hostname operation failed.\n", until);
        return 1;
    }
    return shell_write(run, name, until) && shell_write(run, "\n", until) ? 0 : 1;
}

void ss_ssh_board_settings_restore(uint64_t until)
{
    (void)shell_bluetooth_restore(until);
}
