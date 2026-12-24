#include "ssh-bluetooth-settings.h"
#include "ssh-settings.h"

#include "application.h"
#include "storage.h"
#include "a733_counter_time.h"
#include "sunstone_app.h"
#include "sunstone_ble.h"
#include "sunstone_deadline.h"
#include "sunstone_ssh.h"

#include <errno.h>
#include <string.h>

/* Use the scan queue and advertiser counts in the BLE API example. Keep one copy of each
 * discovered advertiser for numbered selection. A compact list of local bonds fits one page. */
enum { SCAN_EVENTS = 64, SCAN_PEERS = 256, BONDS = 4096 / SS_BOND_FILE_RECORD_BYTES, ATT_MTU = 23 };
SS_BLE_DECLARE_SECURE(SS_BLE_CENTRAL, 1, SCAN_EVENTS, SCAN_PEERS, ATT_MTU, SS_BLE_NO_INPUT_NO_OUTPUT, BONDS);

enum {
    SCAN_MS = 10240,     /* Maximum legacy advertising interval, Core Vol 6 Part B 4.4.2.2. */
    SCAN_WINDOW = 160,  /* Listen continuously for 100 ms at each primary advertising channel. */
    SMP_US = 30000000,  /* SMP timeout, Core Vol 3 Part H 3.4. */
    HCI_US = 2000000,   /* Binding's HCI command timeout, apps/os/bluetooth.c. */
    CLOSE_US = HCI_US + 420000, /* Also allow the default supervision timeout after a lost link. */
};

struct peer {
    uint8_t type, address[6];
    int8_t rssi;
};
static struct peer peers[SCAN_PEERS];
static size_t peers_seen;
static bool initialized;

struct bond_file {
    uint8_t *data;
    size_t bytes, allocated;
};

static uint64_t now_us(void)
{
    return a733_counter_time_us(ss_counter_ticks());
}

static void erase(void *ptr, size_t bytes)
{
    volatile uint8_t *p = ptr;
    while (bytes--)
        *p++ = 0;
}

static void release_file(struct bond_file *file)
{
    if (!file->data)
        return;
    erase(file->data, file->allocated);
    (void)ss_memory_release(file->data);
    *file = (struct bond_file){0};
}

static int read_file(struct bond_file *file, size_t extra)
{
    const long fd = os_storage_settings_file_call(&(struct os_file_request){
        .op = OS_FILE_OPEN, .path = SS_BOND_FILE_PATH, .flags = SS_FILE_READ,
    });
    if (fd < 0 && fd != -ENOENT)
        return (int)fd;
    int rc = 0;
    if (fd >= 0) {
        struct os_file_request stat = {.op = OS_FILE_FSTAT, .fd = (int)fd};
        rc = (int)os_storage_settings_file_call(&stat);
        if (!rc && (stat.st.directory || stat.st.size > SIZE_MAX - extra))
            rc = -EINVAL;
        if (!rc)
            file->bytes = (size_t)stat.st.size / SS_BOND_FILE_RECORD_BYTES * SS_BOND_FILE_RECORD_BYTES;
    }
    const size_t size = file->bytes + extra;
    if (!rc && size) {
        void *memory = NULL;
        if (ss_memory_acquire(size, SS_MEMORY_READ | SS_MEMORY_WRITE, &memory) != SS_MEMORY_OK)
            rc = -ENOMEM;
        else {
            file->data = memory;
            file->allocated = size;
        }
    }
    if (!rc && file->bytes) {
        const long got = os_storage_settings_file_call(&(struct os_file_request){
            .op = OS_FILE_READ, .fd = (int)fd, .data = file->data, .bytes = file->bytes,
        });
        if (got < 0 || (size_t)got != file->bytes)
            rc = got < 0 ? (int)got : -EIO;
    }
    if (fd >= 0) {
        const int closed = (int)os_storage_settings_file_call(&(struct os_file_request){.op = OS_FILE_CLOSE, .fd = (int)fd});
        if (!rc)
            rc = closed;
    }
    if (rc)
        release_file(file);
    return rc;
}

static int install_bonds(const struct bond_file *file)
{
    if (ss_ble_bonds_clear() != 1)
        return -EBUSY;
    for (size_t off = 0; off < file->bytes; off += SS_BOND_FILE_RECORD_BYTES) {
        struct ss_ble_bond_record record;
        const int kind = ss_ble_bond_decode(&record, file->data + off);
        /* This central only pairs and has no local GATT subscriptions to restore. */
        const int imported = kind == 1 && !record.ccc_handle ? ss_ble_bond_import(&record) : 1;
        erase(&record, sizeof record);
        if (kind < 0 || imported != 1) {
            (void)ss_ble_bonds_clear();
            return kind < 0 ? kind : imported == 0 ? -ENOSPC : -EBADMSG;
        }
    }
    return 0;
}

static int restore(void)
{
    struct bond_file file = {0};
    int rc = read_file(&file, 0);
    if (!rc)
        rc = install_bonds(&file);
    release_file(&file);
    return rc;
}

/* The bonds on the card are installed by the first settings command after Bluetooth is ready, so that neither
 * the application's start nor the shell waits for Bluetooth, and again by the next command after a failure. */
static void restore_needed(void)
{
    struct ss_bluetooth_status status;
    if (initialized || !ss_bluetooth_status(&status) || status.state != SS_BLUETOOTH_READY)
        return;
    initialized = !restore();
}

static bool same_identity(const struct ss_ble_bond *a, const struct ss_ble_bond *b)
{
    return a->address_type == b->address_type && !memcmp(a->address, b->address, sizeof a->address);
}

/* Preserve Classic records and other LE identities byte for byte. A fresh key supersedes all
 * earlier records for its identity, including the old key's subscription changes. */
static int change_bonds(const struct ss_ble_bond *identity, const struct ss_ble_bond_record *add)
{
    static const char temp[] = "/sunstone/bt/bonds.tmp";
    int rc = (int)os_storage_settings_file_call(&(struct os_file_request){.op = OS_FILE_MKDIR, .path = "/sunstone"});
    if (rc < 0 && rc != -EEXIST)
        return rc;
    rc = (int)os_storage_settings_file_call(&(struct os_file_request){.op = OS_FILE_MKDIR, .path = "/sunstone/bt"});
    if (rc < 0 && rc != -EEXIST)
        return rc;

    struct bond_file file = {0};
    rc = read_file(&file, add ? SS_BOND_FILE_RECORD_BYTES : 0);
    if (rc)
        return rc;
    size_t kept = 0;
    for (size_t off = 0; off < file.bytes; off += SS_BOND_FILE_RECORD_BYTES) {
        struct ss_ble_bond_record record;
        const int kind = ss_ble_bond_decode(&record, file.data + off);
        const bool remove = kind == 1 && same_identity(&record.bond, identity);
        erase(&record, sizeof record);
        if (kind < 0) {
            rc = kind;
            break;
        }
        if (!remove) {
            memmove(file.data + kept, file.data + off, SS_BOND_FILE_RECORD_BYTES);
            kept += SS_BOND_FILE_RECORD_BYTES;
        }
    }
    if (!rc && add) {
        ss_ble_bond_encode(add, file.data + kept);
        kept += SS_BOND_FILE_RECORD_BYTES;
    }
    if (!rc && !add && kept == file.bytes)
        rc = -ENOENT;
    if (!rc) {
        file.bytes = kept;
        rc = os_storage_file_replace(SS_BOND_FILE_PATH, temp, file.data, file.bytes);
        if (!rc && !add) {
            rc = install_bonds(&file);
            if (rc)
                initialized = false;
        }
    }
    release_file(&file);
    return rc;
}

static bool stopped(const struct ss_ssh_run *run)
{
    return run && ss_ssh_state(run) & (SS_SSH_INTERRUPTED | SS_SSH_GONE);
}

struct event_wait { struct ss_ble_event *event; struct ss_ssh_run *run; };
static int event_ready(void *context)
{
    const struct event_wait *wait = context;
    return stopped(wait->run) || ss_ble_event(wait->event);
}

/* Recheck after registering the wait so an event between checking the ring and sleeping is delivered. A run ends the
 * wait when its user interrupts it or its channel ends; without one, the radio's own end is awaited. */
static bool next_event(struct ss_ssh_run *run, struct ss_ble_event *event, uint64_t until)
{
    struct ss_bluetooth_status status;
    struct event_wait wait = {event, run};
    for (;;) {
        if (event->type)
            erase(event, sizeof *event);
        if (stopped(run))
            return false;
        if (ss_ble_event(event))
            return true;
        if (now_us() >= until || !ss_bluetooth_status(&status) || status.state != SS_BLUETOOTH_READY)
            return false;
        if (run)
            os_ssh_watch(run, 1);
        const int waited = os_application_wait_ready(until, event_ready, &wait);
        if (run)
            os_ssh_watch(run, 0);
        if (waited == SUNSTONE_DEADLINE_ERROR)
            return false;
        if (event->type)
            return true;
    }
}

static bool output(struct ss_ssh_run *run, const char *text, uint64_t until)
{
    size_t left = strlen(text);
    while (left) {
        const size_t sent = ss_ssh_write(run, text, left);
        text += sent;
        left -= sent;
        if (left && (ss_ssh_state(run) & (SS_SSH_INTERRUPTED | SS_SSH_GONE) ||
                     !ss_ssh_wait(run, SS_SSH_ROOM, until)))
            return false;
    }
    return true;
}

static char *decimal(char *out, unsigned number)
{
    char reverse[10];
    size_t length = 0;
    do {
        reverse[length++] = (char)('0' + number % 10);
        number /= 10;
    } while (number);
    while (length)
        *out++ = reverse[--length];
    return out;
}

static bool usable(const struct ss_ble_event *event)
{
    /* Legacy ADV_IND and ADV_DIRECT_IND. Connect accepts public and random addresses. */
    return event->type == SS_BLE_EVENT_SCAN_REPORT && event->event_type <= 1 && event->address_type <= 1;
}

static unsigned hex(char c)
{
    if (c >= '0' && c <= '9')
        return (unsigned)(c - '0');
    if (c >= 'a' && c <= 'f')
        return (unsigned)(c - 'a') + 10;
    if (c >= 'A' && c <= 'F')
        return (unsigned)(c - 'A') + 10;
    return 16;
}

static bool parse_uuid(const char *text, struct ss_ble_scan *request)
{
    const size_t length = strlen(text);
    if (length == 6 && !strncmp(text, "0x", 2)) {
        text += 2;
        request->uuid_length = 2;
    } else if (length == 36) {
        request->uuid_length = 16;
    } else {
        return false;
    }
    for (unsigned i = 0; i < request->uuid_length; ++i) {
        if ((i == 4 || i == 6 || i == 8 || i == 10) && *text++ != '-')
            return false;
        const unsigned high = hex(*text++), low = hex(*text++);
        if (high >= 16 || low >= 16)
            return false;
        request->uuid[request->uuid_length - 1u - i] = (uint8_t)(high << 4 | low);
    }
    return true;
}

static bool scan(struct ss_ssh_run *run, struct peer *match, const char *uuid, uint64_t until)
{
    const uint64_t now = now_us();
    if (now >= until || until - now < (uint64_t)SCAN_MS * 1000u + 3u * HCI_US)
        return false;
    struct ss_ble_scan request = {.interval = SCAN_WINDOW, .window = SCAN_WINDOW, .duration_ms = SCAN_MS,
                                  .unique = 1, .min_rssi = -128};
    if (uuid && !parse_uuid(uuid, &request))
        return false;
    if (ss_ble_scan(&request) != 1)
        return false;
    struct ss_ble_event event = {0};
    const uint64_t done_by = now + (uint64_t)SCAN_MS * 1000u + 3u * HCI_US;
    bool found = false;
    if (!uuid)
        peers_seen = 0;
    for (;;) {
        if (!next_event(run, &event, done_by)) {
            if (!stopped(run))
                break;
            (void)ss_ble_scan_stop();
            run = NULL;
            continue;
        }
        if (event.type == SS_BLE_EVENT_SCAN_DONE)
            return run && !event.status && (!uuid || found);
        if (!usable(&event))
            continue;
        struct peer item = {.type = event.address_type, .rssi = event.rssi};
        memcpy(item.address, event.address, sizeof item.address);
        if (uuid && !found) {
            *match = item;
            found = true;
            (void)ss_ble_scan_stop();
        } else if (!uuid && peers_seen < SCAN_PEERS) {
            peers[peers_seen++] = item;
        }
    }
    /* Without SCAN_DONE the owner has not released the scan slot. */
    initialized = false;
    return false;
}

static size_t ordinal(const char *s, size_t limit)
{
    size_t parsed = 0;
    for (; *s; ++s) {
        const unsigned digit = (unsigned)(*s - '0');
        if (digit > 9 || parsed > limit / 10)
            return 0;
        parsed = parsed * 10 + digit;
    }
    return parsed <= limit ? parsed : 0;
}

static bool close_link(unsigned link, uint64_t until)
{
    (void)ss_ble_disconnect(link);
    struct ss_ble_event event = {0};
    while (next_event(NULL, &event, until)) {
        const bool closed = event.link == link && (event.type == SS_BLE_EVENT_DISCONNECTED ||
            (event.type == SS_BLE_EVENT_CONNECTED && event.status));
        erase(&event, sizeof event);
        if (closed)
            return true;
    }
    return false;
}

static const char *pair(struct ss_ssh_run *run, const struct peer *peer, uint64_t until)
{
    const uint64_t now = now_us();
    if (now >= until || until - now < (uint64_t)SCAN_MS * 1000u + SMP_US + CLOSE_US)
        return NULL;
    unsigned link;
    if (ss_ble_connect(peer->type, peer->address, NULL, SCAN_MS, &link) != 1)
        return NULL;

    struct ss_ble_bond_record record = {0};
    struct ss_ble_event event = {0};
    bool ended = false, encrypted = false, restored = false, bonded = false;
    const uint64_t connect_by = now + (uint64_t)SCAN_MS * 1000u;
    const uint64_t secure_by = connect_by + SMP_US;
    uint64_t deadline = connect_by;
    while (next_event(run, &event, deadline)) {
        if (event.link != link)
            continue;
        if (event.type == SS_BLE_EVENT_DISCONNECTED ||
            (event.type == SS_BLE_EVENT_CONNECTED && event.status)) {
            ended = true;
            break;
        }
        if (event.type == SS_BLE_EVENT_CONNECTED) {
            if (ss_ble_secure(link, SS_BLE_ENCRYPTED) != 1)
                break;
            deadline = secure_by;
        } else if (event.type == SS_BLE_EVENT_PARAM_REQUEST) {
            (void)ss_ble_param_reply(link, 1, NULL);
        } else if (event.type == SS_BLE_EVENT_ENCRYPTED) {
            if (event.status)
                break;
            encrypted = true;
            restored = event.restored;
        } else if (event.type == SS_BLE_EVENT_BONDED) {
            if (event.status || event.length != sizeof record)
                break;
            memcpy(&record, event.data, sizeof record);
            bonded = true;
        }
        if (encrypted && (restored || bonded))
            break;
    }
    erase(&event, sizeof event);
    const uint64_t close_by = now_us() + CLOSE_US;
    const bool closed = ended || close_link(link, close_by < until ? close_by : until);
    const char *result = NULL;
    if (closed && encrypted && (restored || (bonded && !change_bonds(&record.bond, &record))))
        result = restored ? "Bond restored.\n" : "Bond saved.\n";
    else if (!closed || restore())
        initialized = false;
    erase(&record, sizeof record);
    return result;
}

static char *put(char *out, const char *s)
{
    const size_t n = strlen(s);
    memcpy(out, s, n);
    return out + n;
}

/* The controller's state, what it last failed at, and what the shell holds: bonded devices and the last scan's. */
static int controller(struct ss_ssh_run *run, uint64_t until)
{
    static const char *const states[] = {"starting", "ready", "failed: the module or its firmware files are absent, or the first start failed"};
    struct ss_bluetooth_status status;
    if (!ss_bluetooth_status(&status)) {
        (void)output(run, "Bluetooth is not in this image.\n", until);
        return 1;
    }
    unsigned bonds = 0;
    for (size_t i = 0; i < ss_ble.bonds; ++i)
        bonds += ss_ble.bond_storage[i].level != 0;
    char line[256], *p = put(line, "bt0  ");
    p = put(p, status.state < 3 ? states[status.state] : "unknown");
    if (status.fault) {
        p = put(p, "\n  last fault  step ");
        p = decimal(p, status.fault);
        p = put(p, ", code ");
        p = decimal(p, status.fault_detail);
    }
    p = put(p, "\n  restarts    ");
    p = decimal(p, status.restarts);
    p = put(p, "\n  bonded      ");
    p = decimal(p, bonds);
    p = put(p, " (bt list)\n  last scan   ");
    p = decimal(p, (unsigned)peers_seen);
    p = put(p, " devices (bt scan)\n");
    *p = 0;
    return output(run, line, until) ? 0 : 1;
}

int shell_bluetooth(struct ss_ssh_run *run, int argc, const char *const *argv, uint64_t until)
{
    restore_needed();
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "status")))
        return controller(run, until);
    if (!initialized) {
        (void)output(run, "Bluetooth settings are unavailable.\n", until);
        return 1;
    }
    if (argc == 2 && !strcmp(argv[1], "scan")) {
        if (scan(run, NULL, NULL, until)) {
            for (size_t i = 0; i < peers_seen; ++i) {
                char row[32];
                char *p = decimal(row, (unsigned)i + 1);
                *p++ = '\t';
                const int signal = peers[i].rssi;
                if (signal < 0)
                    *p++ = '-';
                p = decimal(p, (unsigned)(signal < 0 ? -signal : signal));
                memcpy(p, " dBm\n", sizeof " dBm\n");
                if (!output(run, row, until))
                    return 1;
            }
            return 0;
        }
    } else if (argc == 2 && !strcmp(argv[1], "list")) {
        for (size_t i = 0; i < ss_ble.bonds; ++i) {
            if (!ss_ble.bond_storage[i].level)
                continue;
            char row[24];
            char *p = decimal(row, (unsigned)i + 1);
            *p++ = '\n';
            *p = 0;
            if (!output(run, row, until))
                return 1;
        }
        return 0;
    } else if (argc == 3 && !strcmp(argv[1], "forget")) {
        const size_t index = ordinal(argv[2], ss_ble.bonds);
        if (index && ss_ble.bond_storage[index - 1].level && !change_bonds(&ss_ble.bond_storage[index - 1], NULL))
            return output(run, "Bond forgotten.\n", until) ? 0 : 1;
    } else if (argc == 3 && !strcmp(argv[1], "pair")) {
        struct peer peer;
        const size_t index = ordinal(argv[2], peers_seen);
        if (index || scan(run, &peer, argv[2], until)) {
            const char *result = pair(run, index ? &peers[index - 1] : &peer, until);
            if (result)
                return output(run, result, until) ? 0 : 1;
        }
    } else {
        return 2;
    }
    if (stopped(run))
        return 130;                 /* as a shell's command does at SIGINT */
    (void)output(run, "Bluetooth operation failed.\n", until);
    return 1;
}
