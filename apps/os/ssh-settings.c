/* Absent from an image without apps/os/ssh-bluetooth-settings.c (apps/os/ssh-settings.h). */
#pragma weak shell_bluetooth
#include "ssh-settings.h"
#include "ssh-bluetooth-settings.h"
#include "sunstone_board_name.h"
#include "country.h"
#include <errno.h>
#include <string.h>

/* `country` shows the country, `country XX` sets it (ISO 3166-1 alpha-2, 00 for the world domain), `country none` removes
 * it. The radio reads it at its first scan of a boot; apps/os/country.h says what it changes. */
static int shell_country(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until)
{
    char code[3] = {0};
    if (argc > 2) return 2;
    if (argc == 2) {
        int rc;
        if (!strcmp(argv[1], "none")) rc = os_country_clear();
        else if ((rc = os_country_set(argv[1])) == -EINVAL) {
            shell_write(run, "Unknown country code.\n", until);
            return 1;
        }
        if (rc) {
            shell_write(run, "The card could not be written.\n", until);
            return 1;
        }
        shell_write(run, "Saved; the radio reads it at its next scan after a restart.\n", until);
        return 0;
    }
    if (os_country_get(code)) {
        return shell_write(run, code, until) && shell_write(run, "\n", until) ? 0 : 1;
    }
    return shell_write(run, "none\n", until) ? 0 : 1;
}

const struct ss_ssh_command os_ssh_board_commands[] = {
    {.name="wifi", .help="show the Wi-Fi connection, or scan, list, join and forget networks",
     .private_input_subcommand="join", .usage="[status | scan | list | join NAME [SSID] | forget NAME]"},
    {.name="hostname", .help="show or change the board name", .usage="[NAME]"},
    {.name="country", .help="show, set or remove the Wi-Fi country", .usage="[XX | none]"},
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
    if (!strcmp(argv[0], "country")) return shell_country(run, argc, argv, until);
    if (strcmp(argv[0], "hostname") || argc > 2) return 2;
    char name[SS_BOARD_NAME_MAX + 1];
    if (os_ssh_hostname(name, argc == 2 ? argv[1] : NULL)) {
        shell_write(run, "Hostname operation failed.\n", until);
        return 1;
    }
    return shell_write(run, name, until) && shell_write(run, "\n", until) ? 0 : 1;
}

