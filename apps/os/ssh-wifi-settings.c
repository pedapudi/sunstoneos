#include "ssh-settings.h"
#include "wifi-card.h"
#include "storage.h"
#include "sunstone_app.h"
#include "sunstone_net.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

static const char wifi_directory[] = "/sunstone/wifi";
static const char wifi_temp[] = "/sunstone/wifi/.new";
#define WIFI_PATH_BYTES (sizeof wifi_directory + OS_WIFI_NAME_BYTES)

int shell_write(struct ss_ssh_run *run, const char *s, uint64_t until)
{
    size_t remaining = strlen(s);
    while (remaining) {
        if (ss_ssh_state(run) & (SS_SSH_INTERRUPTED | SS_SSH_GONE)) return 0;
        size_t n = ss_ssh_write(run, s, remaining);
        if (!n && !ss_ssh_wait(run, SS_SSH_ROOM, until)) return 0;
        s += n;
        remaining -= n;
    }
    return 1;
}

static void wipe(void *buffer, size_t bytes)
{
    volatile unsigned char *p = buffer;
    while (bytes--) *p++ = 0;
}

static long path_op(enum ssh_file_op op, const char *path)
{
    return os_storage_settings_file_call(&(struct ssh_file_request){.op=op, .path=path});
}

static int radio_call(struct sunstone_net_call *call)
{
    call->task = xTaskGetCurrentTaskHandle();
    if (!sunstone_net_call_post(call)) return 0;
    /* The caller lends these buffers until the owner completes or closes the queue. */
    while (atomic_load_explicit(&call->state, memory_order_acquire) != SUNSTONE_NET_CALL_DONE)
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return call->result;
}

static int list(struct ss_ssh_run *run, uint64_t until)
{
    long fd = path_op(SSH_FILE_OPENDIR, wifi_directory);
    if (fd < 0) return fd == -ENOENT ? 0 : (int)fd;
    char name[256], path[WIFI_PATH_BYTES], line[OS_WIFI_NAME_BYTES + 16];
    long rc;
    struct ssh_file_request entry = {.op=SSH_FILE_READDIR, .fd=(int)fd, .data=name, .bytes=sizeof name};
    while ((rc = os_storage_settings_file_call(&entry)) == 1) {
        if (entry.st.directory || entry.st.size != OS_WIFI_CARD_BYTES || !os_wifi_name_valid(name)) continue;
        snprintf(path, sizeof path, "%s/%s", wifi_directory, name);
        long profile = os_storage_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_OPEN, .path=path, .flags=SSH_FS_READ});
        if (profile < 0) { rc = profile; break; }
        uint8_t record[OS_WIFI_CARD_BYTES] = {0};
        long n = os_storage_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_READ, .fd=(int)profile,
            .offset=OS_WIFI_CARD_BYTES - 4, .data=record + OS_WIFI_CARD_BYTES - 4, .bytes=4});
        long closed = os_storage_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_CLOSE, .fd=(int)profile});
        if (n != 4 || closed < 0) { rc = -EIO; break; }
        snprintf(line, sizeof line, "%s %ld\n", name, (long)os_wifi_card_priority(record));
        if (!shell_write(run, line, until)) { rc = -ECANCELED; break; }
    }
    long closed = os_storage_settings_file_call(&(struct ssh_file_request){.op=SSH_FILE_CLOSEDIR, .fd=(int)fd});
    return (int)(rc < 0 ? rc : closed);
}

static int survey(struct ss_ssh_run *run, uint64_t until)
{
    if (!ss_ssh_terminal(run)) {
        shell_write(run, "Wi-Fi scan requires a terminal.\n", until);
        return 2;
    }
    void *memory;
    if (ss_memory_acquire(sizeof(struct os_wifi_scan), SS_MEMORY_READ | SS_MEMORY_WRITE, &memory) != SS_MEMORY_OK)
        return 1;
    struct os_wifi_scan *scan = memory;
    scan->count = 0;
    scan->overflow = 0;
    int ok = radio_call(&(struct sunstone_net_call){.op=SUNSTONE_NET_CALL_WIFI_SCAN, .wifi_scan=scan});
    for (unsigned i = 0; ok && i < scan->count; ++i) {
        const struct os_wifi_scan_row *row = &scan->rows[i];
        char line[4 * sizeof row->ssid + 32], *p = line;
        for (unsigned j = 0; j < row->bytes; ++j) {
            unsigned ch = row->ssid[j];
            /* A beacon can carry terminal control bytes. Escape them at display time. */
            if (ch >= 32 && ch < 127 && ch != '\\') *p++ = (char)ch;
            else {
                snprintf(p, 5, "\\x%02x", ch);
                p += 4;
            }
        }
        snprintf(p, (size_t)(line + sizeof line - p), "\t%d dBm\t%s\n", row->dbm,
                 row->security == WIFI_WPA2_PSK ? "WPA2-PSK" : row->security == WIFI_OPEN ? "open" : "protected");
        ok = shell_write(run, line, until);
    }
    if (ok && scan->overflow) ok = shell_write(run, "Additional networks omitted.\n", until);
    wipe(scan, sizeof *scan);
    ss_memory_release(scan);
    return ok ? 0 : 1;
}

static int read_secret(struct ss_ssh_run *run, char value[65], uint64_t until)
{
    const int terminal = ss_ssh_terminal(run);
    if (terminal && !shell_write(run, "Passphrase or PSK: ", until)) return 0;
    size_t used = 0;
    int overflow = 0, invalid = 0;
    for (;;) {
        unsigned state = ss_ssh_state(run);
        if (state & (SS_SSH_INTERRUPTED | SS_SSH_GONE)) return 0;
        unsigned char c;
        if (!ss_ssh_read(run, &c, 1)) {
            if (state & SS_SSH_INPUT_ENDED) break;
            if (!ss_ssh_wait(run, SS_SSH_INPUT, until)) return 0;
            continue;
        }
        if (c == '\n' || c == '\r') break;
        if (terminal && c == 21) { used = 0; overflow = invalid = 0; continue; }
        if (terminal && (c == 8 || c == 127)) {
            if (!overflow && used) --used;
            continue;
        }
        if (c < 32 || c > 126) invalid = 1;
        if (used == 64) overflow = 1;
        else value[used++] = (char)c;
    }
    if (terminal && !shell_write(run, "\n", until)) return 0;
    value[used] = '\0';
    return !overflow && !invalid && used >= 8;
}

static int join(struct ss_ssh_run *run, const char *name, const char *ssid, const char *path, uint64_t until)
{
    if (!*ssid || strlen(ssid) > 32) return -EINVAL;
    char secret[65];
    uint8_t record[OS_WIFI_CARD_BYTES];
    int valid = read_secret(run, secret, until) && os_wifi_card_record(record, ssid, secret, 0);
    wipe(secret, sizeof secret);
    int rc = -EINVAL;
    if (valid) {
        rc = (int)path_op(SSH_FILE_MKDIR, "/sunstone");
        if (!rc || rc == -EEXIST) rc = (int)path_op(SSH_FILE_MKDIR, wifi_directory);
        if (!rc || rc == -EEXIST) rc = os_storage_file_replace(path, wifi_temp, record, sizeof record);
        if (!rc && !radio_call(&(struct sunstone_net_call){.op=SUNSTONE_NET_CALL_WIFI_UPDATE,
                .wifi_update=&(struct os_wifi_update){name, record}})) rc = -EAGAIN;
    }
    wipe(record, sizeof record);
    return rc;
}

/* The network the runner delivered for this session (board.py --wifi), saved as the card file NAME. The storage worker
 * reads and encodes it at EL1 (os_storage_wifi_save), so no byte of it reaches this task, and the command prints
 * nothing about it. The radio keeps its current network; the card's files are read when the OS next starts. */
static int save(const char *path)
{
    int rc = (int)path_op(SSH_FILE_MKDIR, "/sunstone");
    if (!rc || rc == -EEXIST) rc = (int)path_op(SSH_FILE_MKDIR, wifi_directory);
    if (!rc || rc == -EEXIST) rc = os_storage_wifi_save(path, wifi_temp);
    return rc;
}

int shell_wifi(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until)
{
    if (argc == 2 && !strcmp(argv[1], "scan")) return survey(run, until);
    int rc;
    if (argc == 2 && !strcmp(argv[1], "list")) rc = list(run, until);
    else if (argc >= 3 && os_wifi_name_valid(argv[2])) {
        char path[WIFI_PATH_BYTES];
        snprintf(path, sizeof path, "%s/%s", wifi_directory, argv[2]);
        if ((argc == 3 || argc == 4) && !strcmp(argv[1], "join"))
            rc = join(run, argv[2], argc == 4 ? argv[3] : argv[2], path, until);
        else if (argc == 3 && !strcmp(argv[1], "save")) {
            rc = save(path);
            if (rc == -ENOENT) {
                shell_write(run, "No delivered Wi-Fi network to save.\n", until);
                return 1;
            }
        }
        else if (argc == 3 && !strcmp(argv[1], "forget")) {
            rc = (int)path_op(SSH_FILE_REMOVE, path);
            if (!rc && !radio_call(&(struct sunstone_net_call){.op=SUNSTONE_NET_CALL_WIFI_UPDATE,
                    .wifi_update=&(struct os_wifi_update){.name=argv[2]}})) rc = -EAGAIN;
        } else goto usage;
    } else goto usage;

    if (rc == -EAGAIN) shell_write(run, "Card updated. Wi-Fi could not apply the change.\n", until);
    else if (rc) shell_write(run, "Wi-Fi settings operation failed.\n", until);
    return rc ? 1 : 0;

usage:
    shell_write(run, "usage: wifi scan|list|join NAME [SSID]|save NAME|forget NAME\n", until);
    return 2;
}
