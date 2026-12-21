/* Absent from an image without apps/os/ssh-bluetooth-settings.c (apps/os/ssh-settings.h). */
#pragma weak shell_bluetooth
#include "ssh-settings.h"
#include "ssh-bluetooth-settings.h"
#include "sunstone_board_name.h"
#include "os-locale.h"
#include <errno.h>
#include <string.h>

/* `locale` shows the locale, `locale ll_CC` or `locale ll` sets it, `locale none` removes it. Its territory is the Wi-Fi
 * region, which the radio reads at its first scan of a boot; apps/os/os-locale.h says what it changes. */
static int shell_locale(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until)
{
    char text[OS_LOCALE_MAX + 1];
    if (argc > 2) return 2;
    if (argc == 2) {
        int rc;
        if (!strcmp(argv[1], "none")) rc = os_locale_clear();
        else if ((rc = os_locale_set(argv[1])) == -EINVAL) {
            shell_write(run, "Not a locale: write it as ll_CC (en_US) or ll (en).\n", until);
            return 1;
        }
        if (rc) {
            shell_write(run, "The card could not be written.\n", until);
            return 1;
        }
        shell_write(run, "Saved; the radio reads it at its next scan after a restart.\n", until);
        if (strcmp(argv[1], "none") && os_locale_region_listed(argv[1]))
            shell_write(run, "Its territory sets the Wi-Fi region: it must be where the board is.\n", until);
        else
            shell_write(run, "It names no listed territory, so Wi-Fi stays listen-only.\n", until);
        return 0;
    }
    if (os_locale_get(text)) {
        return shell_write(run, text, until) && shell_write(run, "\n", until) ? 0 : 1;
    }
    return shell_write(run, "none\n", until) ? 0 : 1;
}

const struct ss_ssh_command os_ssh_board_commands[] = {
    {.name="wifi", .help="show the Wi-Fi connection, or scan, list, join and forget networks",
     .private_input_subcommand="join", .usage="[status | scan | list | join NAME [SSID] | forget NAME]"},
    {.name="hostname", .help="show or change the board name", .usage="[NAME]"},
    {.name="locale", .help="show, set or remove the locale; its territory sets the Wi-Fi region", .usage="[ll_CC | ll | none]"},
    {.name="bt", .help="show the Bluetooth controller, or scan, pair, forget and list devices",
     .usage="[status | scan | list | pair NUMBER|UUID | forget NUMBER]"},
};
size_t os_ssh_board_command_count(void)
{
    return sizeof os_ssh_board_commands / sizeof *os_ssh_board_commands - (shell_bluetooth ? 0 : 1);
}

/* The first Bluetooth command after Bluetooth is ready restores the bonds kept on the card. */
int ss_ssh_board_setting(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until)
{
    if (argc < 1) return 2;
    if (!strcmp(argv[0], "wifi")) return shell_wifi(run, argc, argv, until);
    if (!strcmp(argv[0], "bt")) return shell_bluetooth ? shell_bluetooth(run, argc, argv, until) : 2;
    if (!strcmp(argv[0], "locale")) return shell_locale(run, argc, argv, until);
    if (strcmp(argv[0], "hostname") || argc > 2) return 2;
    char name[SS_BOARD_NAME_MAX + 1];
    if (os_ssh_hostname(name, argc == 2 ? argv[1] : NULL)) {
        shell_write(run, "Hostname operation failed.\n", until);
        return 1;
    }
    return shell_write(run, name, until) && shell_write(run, "\n", until) ? 0 : 1;
}

