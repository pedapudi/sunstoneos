/* First set-up over the USB cable: the `setup` command of the USB0 console (apps/os/ssh-info.c; tools/sunstone.py
 * usb setup). It writes the files `card init` writes (tools/sunstone_card.py) and applies them to the running board.
 *
 * Holding the cable is the authority: over SSH the command refuses, as an SSH login needs the key this installs. The
 * host derives the network's PMK, so no passphrase is sent. The card holds the PMK in the clear, so the line that
 * carried it needs no more protection than the card.
 *
 * It runs on the console task, which may wait for the storage and radio owners. */
#include "console.h"
#include "ssh-info.h"
#include "storage.h"
#include "sunstone_board_name.h"
#include "sunstone_net.h"
#include "sunstone_net_memory.h"
#include "wifi-card.h"
#include "os-locale.h"
#include <errno.h>
#include <string.h>

#define KEYS_PATH "/sunstone/ssh/authorized_keys"
#define KEY_TYPE "ssh-ed25519"
#define KEY_START "AAAAC3NzaC1lZDI1NTE5AAAAI"  /* the base64 of every Ed25519 key blob starts so (RFC 8709 section 4) */
#define KEY_BASE64 68u                          /* its 51 bytes */
#define KEYS_MAX 4096u                          /* about 50 keys, read and written back whole */

static int directory(const char *path)
{
    const long rc = os_storage_settings_file_call(&(struct ssh_file_request){.op = SSH_FILE_MKDIR, .path = path});
    return rc == -EEXIST ? 0 : (int)rc;
}

static int network(const char *name, const char *ssid, const char *pmk)
{
    char path[sizeof "/sunstone/wifi/" + OS_WIFI_NAME_BYTES];
    if (!os_wifi_name_valid(name) || strlen(pmk) != 64) return -EINVAL;
    uint8_t record[OS_WIFI_CARD_BYTES];
    if (!os_wifi_card_record(record, ssid, pmk, 0)) return -EINVAL;
    int rc = directory("/sunstone/wifi");
    strcat(strcpy(path, "/sunstone/wifi/"), name);
    if (!rc) rc = os_storage_file_replace(path, "/sunstone/wifi/.new", record, sizeof record);
    if (rc) return rc;
    struct os_wifi_update update = {name, record};
    struct sunstone_net_call call = {.op = SUNSTONE_NET_CALL_WIFI_UPDATE, .task = xTaskGetCurrentTaskHandle(),
        .wifi_update = &update};
    if (!sunstone_net_call_post(&call)) return -ENETDOWN;
    while (atomic_load_explicit(&call.state, memory_order_acquire) != SUNSTONE_NET_CALL_DONE)
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return call.result ? 0 : -ENETDOWN;
}

static int login_key(const char *type, const char *key)
{
    if (strcmp(type, KEY_TYPE) || strlen(key) != KEY_BASE64 || strncmp(key, KEY_START, sizeof KEY_START - 1)) return -EINVAL;
    char *keys = sunstone_net_memory(KEYS_MAX);
    if (!keys) return -ENOMEM;
    int rc = directory("/sunstone/ssh");
    long have = 0, fd = rc ? rc : os_storage_settings_file_call(&(struct ssh_file_request){.op = SSH_FILE_OPEN,
        .path = KEYS_PATH, .flags = SSH_FS_READ});
    if (fd >= 0) {
        have = os_storage_settings_file_call(&(struct ssh_file_request){.op = SSH_FILE_READ, .fd = (int)fd, .data = keys,
            .bytes = KEYS_MAX});
        (void)os_storage_settings_file_call(&(struct ssh_file_request){.op = SSH_FILE_CLOSE, .fd = (int)fd});
    } else if (fd != -ENOENT) have = fd;
    /* Room for a line end, the key's line and the terminator. */
    if (have < 0) rc = (int)have;
    else if ((size_t)have + sizeof KEY_TYPE + KEY_BASE64 + 3 > KEYS_MAX) rc = -ENOSPC;
    else {
        keys[have] = 0;
        long at = 0;
        while (at + KEY_BASE64 <= have && memcmp(keys + at, key, KEY_BASE64)) ++at;
        if (at + KEY_BASE64 > have) {
            if (have && keys[have - 1] != '\n') keys[have++] = '\n';
            strcat(strcat(strcpy(keys + have, KEY_TYPE " "), key), "\n");
            have += (long)(sizeof KEY_TYPE + KEY_BASE64 + 1);
            rc = os_storage_file_replace(KEYS_PATH, "/sunstone/ssh/.keys.tmp", keys, (size_t)have);
        }
    }
    sunstone_net_memory_release(keys);
    return rc;
}

int os_console_setup(struct ssh_cmd *cmd)
{
    const int argc = ssh_cmd_argc(cmd);
    const char *what = argc > 1 ? ssh_cmd_arg(cmd, 1) : "", *text, *saved = "saved\n";
    int rc = -EINVAL;
    if (!os_console_server(ssh_cmd_server(cmd))) rc = -EPERM;
    else if ((rc = directory("/sunstone"))) {}
    else if (argc == 5 && !strcmp(what, "wifi")) rc = network(ssh_cmd_arg(cmd, 2), ssh_cmd_arg(cmd, 3), ssh_cmd_arg(cmd, 4));
    else if (argc == 4 && !strcmp(what, "key")) rc = login_key(ssh_cmd_arg(cmd, 2), ssh_cmd_arg(cmd, 3));
    else if (argc == 3 && !strcmp(what, "name")) {
        char name[SS_BOARD_NAME_MAX + 1];
        rc = os_ssh_hostname(name, ssh_cmd_arg(cmd, 2));
    } else if (argc == 3 && !strcmp(what, "locale")) {
        rc = !strcmp(ssh_cmd_arg(cmd, 2), "none") ? os_locale_clear() : os_locale_set(ssh_cmd_arg(cmd, 2));
        if (rc == -EINVAL) return ssh_cmd_usage(cmd);
        /* As over SSH: the territory is the Wi-Fi region, which the radio rules follow. */
        if (!rc) saved = strcmp(ssh_cmd_arg(cmd, 2), "none") && os_locale_region_listed(ssh_cmd_arg(cmd, 2)) ?
            "saved; its territory sets the Wi-Fi rules, so it must be where the board is\n" :
            "saved; it names no listed territory, so Wi-Fi stays listen-only\n";
    } else rc = -EINVAL;
    if (rc == -EINVAL) return ssh_cmd_usage(cmd);
    text = !rc ? saved : rc == -ENETDOWN ? "saved; it applies when the network starts\n" :
        rc == -EPERM ? "only over the USB cable\n" : rc == -ENODEV ? "no card\n" :
        rc == -EROFS ? "the card is read-only\n" : "the card could not be written\n";
    const int failed = rc && rc != -ENETDOWN;
    (void)(failed ? ssh_cmd_write_err(cmd, text, strlen(text)) : ssh_cmd_write(cmd, text, strlen(text)));
    return failed;
}
