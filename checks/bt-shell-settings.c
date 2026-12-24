#include "ssh-bluetooth-settings.h"
#include "storage.h"
#include "sunstone_app.h"
#include "sunstone_ble.h"
#include "sunstone_ssh.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static const struct ss_ble_bond_record bond = {
    .bond = {.address = {1, 0, 0, 0, 0, 2}, .level = SS_BLE_ENCRYPTED, .ltk = "syntheticKey"},
};
static const uint8_t scan_uuid[] = {0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa, 0x99, 0x88,
                                    0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0};
static struct ss_ble_scan last_scan;
static uint8_t disk[SS_BOND_FILE_RECORD_BYTES];
static size_t disk_bytes, allocated;
static bool granted, fail_write, fail_read;
/* A radio that finds nothing: the user interrupts the first wait. */
static bool quiet, interrupted;
static const struct ss_ssh_run *watched;
static struct ss_ble_event events[3];
static unsigned taken, queued;
static bool restarting;
struct ss_ssh_run { char out[160]; size_t bytes; };

static void post(struct ss_ble_event event)
{
    assert(queued < sizeof events / sizeof events[0]);
    events[queued++] = event;
}

int ss_ble_event(struct ss_ble_event *event)
{
    if (taken == queued) return 0;
    *event = events[taken++];
    if (taken == queued) taken = queued = 0;
    return 1;
}
int ss_ble_scan(const struct ss_ble_scan *scan)
{
    last_scan = *scan;
    if (quiet) return 1;
    struct ss_ble_event event = {.type = SS_BLE_EVENT_SCAN_REPORT, .rssi = -42};
    memcpy(event.address, bond.bond.address, sizeof event.address);
    if (restarting) return 1;          /* the controller fails: the scan's end is not in time */
    post(event);
    post((struct ss_ble_event){.type = SS_BLE_EVENT_SCAN_DONE});
    return 1;
}
int ss_ble_scan_stop(void)
{
    if (quiet) post((struct ss_ble_event){.type = SS_BLE_EVENT_SCAN_DONE});
    return 1;
}
int ss_ble_connect(uint8_t type, const uint8_t address[6], const struct ss_ble_params *params,
                   uint32_t timeout, unsigned *link)
{
    assert(!type && !params && timeout && !memcmp(address, bond.bond.address, 6));
    *link = 0;
    if (quiet) return 1;
    post((struct ss_ble_event){.type = SS_BLE_EVENT_CONNECTED});
    return 1;
}
int ss_ble_disconnect(unsigned link)
{
    assert(!link);
    post((struct ss_ble_event){.type = SS_BLE_EVENT_DISCONNECTED});
    return 1;
}
int ss_ble_secure(unsigned link, enum ss_ble_security_level level)
{
    assert(!link && level == SS_BLE_ENCRYPTED);
    const bool restored = ss_ble.bond_storage[0].level != 0;
    post((struct ss_ble_event){.type = SS_BLE_EVENT_ENCRYPTED, .restored = restored});
    if (!restored) {
        struct ss_ble_event event = {.type = SS_BLE_EVENT_BONDED, .length = sizeof bond};
        memcpy(event.data, &bond, sizeof bond);
        post(event);
        ss_ble.bond_storage[0] = bond.bond;
    }
    return 1;
}
int ss_ble_param_reply(unsigned link, int accept, const struct ss_ble_params *params)
{
    assert(!link && accept == 1 && !params);
    return 1;
}
int ss_ble_bonds_clear(void)
{
    memset(ss_ble.bond_storage, 0, ss_ble.bonds * sizeof *ss_ble.bond_storage);
    return 1;
}
int ss_ble_bond_import(const struct ss_ble_bond_record *r)
{
    assert(!memcmp(&r->bond, &bond.bond, sizeof bond.bond));
    ss_ble.bond_storage[0] = r->bond;
    return 1;
}

long os_storage_settings_file_call(struct os_file_request *r)
{
    switch (r->op) {
    case OS_FILE_MKDIR: return -EEXIST;
    case OS_FILE_OPEN:
        assert(!strcmp(r->path, SS_BOND_FILE_PATH) && r->flags == SS_FILE_READ);
        if (fail_read) return -EIO;
        return disk_bytes ? 0 : -ENOENT;
    case OS_FILE_FSTAT: r->st.size = disk_bytes; return 0;
    case OS_FILE_READ:
        assert(!r->fd && !r->offset && r->bytes == disk_bytes);
        memcpy(r->data, disk, disk_bytes);
        return (long)disk_bytes;
    case OS_FILE_CLOSE: return 0;
    default: abort();
    }
}
int os_storage_file_replace(const char *path, const char *temp, const void *data, size_t bytes)
{
    assert(!strcmp(path, SS_BOND_FILE_PATH) && !strcmp(temp, SS_BOND_FILE_PATH ".tmp"));
    assert(bytes <= sizeof disk);
    if (fail_write) return -EIO;
    memcpy(disk, data, bytes);
    disk_bytes = bytes;
    return 0;
}
int ss_memory_acquire(uint64_t bytes, unsigned access, void **out)
{
    assert(!allocated && bytes && bytes <= sizeof disk && access == (SS_MEMORY_READ | SS_MEMORY_WRITE));
    *out = malloc(bytes);
    assert(*out);
    allocated = bytes;
    return SS_MEMORY_OK;
}
int ss_memory_release(void *ptr)
{
    for (size_t i = 0; i < allocated; ++i)
        assert(!((const uint8_t *)ptr)[i]);
    allocated = 0;
    free(ptr);
    return SS_MEMORY_OK;
}

int ss_bluetooth_status(struct ss_bluetooth_status *status)
{
    status->state = restarting ? SS_BLUETOOTH_STARTING : SS_BLUETOOTH_READY;
    return granted;
}
uint64_t a733_counter_model_frequency(void) { return 24000000; }
uint64_t ss_counter_ticks(void) { return 240; }
void ss_wait_until(uint64_t until) { (void)until; abort(); }
int os_application_wait_ready(uint64_t until, int (*ready)(void *), void *context)
{
    assert(until);
    if (ready(context)) return 0;
    assert(quiet && watched && !interrupted);
    interrupted = true;
    return 0;
}
size_t ss_ssh_write(struct ss_ssh_run *r, const void *data, size_t n)
{
    assert(r->bytes + n < sizeof r->out);
    memcpy(r->out + r->bytes, data, n);
    r->bytes += n;
    return n;
}
unsigned ss_ssh_state(const struct ss_ssh_run *r) { (void)r; return interrupted ? SS_SSH_INTERRUPTED : 0; }
void os_ssh_watch(struct ss_ssh_run *r, int on) { watched = on ? r : NULL; }
int ss_ssh_wait(struct ss_ssh_run *r, unsigned what, uint64_t until)
{
    (void)r; (void)what; (void)until; abort();
}

#define UNTIL 70000000u
static void command(const char *action, const char *arg, int status, const char *output)
{
    struct ss_ssh_run r = {0};
    const char *argv[] = {"bt", action, arg};
    assert(shell_bluetooth(&r, arg ? 3 : 2, argv, UNTIL) == status);
    assert(!strcmp(r.out, output));
}

int main(void)
{
    static const char uuid[] = "00112233-4455-6677-8899-aabbccddeeff";
    command("list", NULL, 1, "Bluetooth settings are unavailable.\n");   /* Bluetooth not ready: nothing restored yet */
    ss_ble_bond_encode(&bond, disk);
    disk_bytes = sizeof disk;
    granted = true;
    /* A card that fails once does not end the settings: the next command installs the bonds. */
    fail_read = true;
    command("list", NULL, 1, "Bluetooth settings are unavailable.\n");
    fail_read = false;
    command("list", NULL, 0, "1\n");   /* the first command once Bluetooth is ready installs the card's bond */
    command("pair", uuid, 0, "Bond restored.\n");
    assert(last_scan.uuid_length == sizeof scan_uuid && !memcmp(last_scan.uuid, scan_uuid, sizeof scan_uuid));
    command("pair", "0x180D", 0, "Bond restored.\n");
    assert(last_scan.uuid_length == 2 && last_scan.uuid[0] == 0x0d && last_scan.uuid[1] == 0x18);
    command("pair", "0x180Z", 1, "Bluetooth operation failed.\n");
    command("pair", "1812", 1, "Bluetooth operation failed.\n");
    fail_write = true;
    command("forget", "1", 1, "Bluetooth operation failed.\n");
    command("list", NULL, 0, "1\n");
    fail_write = false;
    command("forget", "1", 0, "Bond forgotten.\n");
    assert(!disk_bytes);
    command("list", NULL, 0, "");
    command("scan", NULL, 0, "1\t-42 dBm\n");
    command("pair", "1/2", 1, "Bluetooth operation failed.\n");
    fail_write = true;
    command("pair", "1", 1, "Bluetooth operation failed.\n");
    command("list", NULL, 0, "");
    assert(!disk_bytes);
    fail_write = false;
    command("pair", uuid, 0, "Bond saved.\n");
    command("list", NULL, 0, "1\n");
    assert(disk_bytes == sizeof disk);
    /* An interrupt ends a scan and a connection at once, and leaves the radio free for the next command. */
    quiet = true;
    command("scan", NULL, 130, "");
    interrupted = false;
    quiet = false;
    command("scan", NULL, 0, "1\t-42 dBm\n");
    quiet = true;
    command("pair", "1", 130, "");
    interrupted = quiet = false;
    command("pair", "0001", 0, "Bond restored.\n");
    assert(!last_scan.uuid_length);
    /* A restart ends a scan. The next command after it finds the settings again. */
    restarting = true;
    command("scan", NULL, 1, "Bluetooth operation failed.\n");
    command("list", NULL, 1, "Bluetooth settings are unavailable.\n");
    restarting = false;
    memset(ss_ble.bond_storage, 0, ss_ble.bonds * sizeof *ss_ble.bond_storage);
    command("list", NULL, 0, "1\n");
}
