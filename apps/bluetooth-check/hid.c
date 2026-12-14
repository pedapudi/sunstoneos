/* SPDX-License-Identifier: Apache-2.0 */
#include "cases.h"
/* The bonds are stored on the card in a session that grants card writes (bond_card.c), and otherwise on a RAM disk
 * (bond_disk.c). */
#include "bond_card.h"
#include "bond_disk.h"
#include "sunstone_bonds.h"
#include <errno.h>
#include <stddef.h>
#include "sunstone_app.h"
#include "sunstone_ble.h"
#include "sunstone_hogp.h"
#include <string.h>

enum { GAP = 1, NAME_DECL, NAME_VALUE, APPEARANCE_DECL, APPEARANCE_VALUE,
       FIXTURE, PROTECTED_DECL, PROTECTED_VALUE };
enum { UUID_BYTES = 16 };
enum { FIRST_LINK, RECONNECTED_LINK, CENTRAL_LINKS };
enum { SCAN_MS = 10240, CONNECT_MS = 6000, CLOSE_RESERVE_US = 5000000 };
static char bond_path[2 + 2 * UUID_BYTES + sizeof(".BIN")] = "/BONDS.BIN";
static int card_bonds;

struct peer_input {
    uint8_t service[UUID_BYTES], characteristic[UUID_BYTES], peripheral[UUID_BYTES];
};
static const struct peer_input *input;

static uint8_t name[1], appearance[2], protected_value[UUID_BYTES];
static uint16_t name_length, appearance_length = sizeof(appearance), protected_length;
#define GAP_VALUE(id, bytes, len) { .kind = SS_BLE_VALUE, .uuid_length = 2, .uuid = { id, 0x2a }, \
    .properties = SS_BLE_PROP_READ, .capacity = sizeof(bytes), .length = &len, .data = bytes }
static struct ss_ble_attribute attributes[] = {
    [GAP - 1] = { .kind = SS_BLE_PRIMARY, .uuid_length = 2, .uuid = { 0, 0x18 } },
    [NAME_DECL - 1] = { .kind = SS_BLE_CHARACTERISTIC },
    [NAME_VALUE - 1] = GAP_VALUE(0, name, name_length),
    [APPEARANCE_DECL - 1] = { .kind = SS_BLE_CHARACTERISTIC },
    [APPEARANCE_VALUE - 1] = GAP_VALUE(1, appearance, appearance_length),
    [FIXTURE - 1] = { .kind = SS_BLE_PRIMARY, .uuid_length = UUID_BYTES },
    [PROTECTED_DECL - 1] = { .kind = SS_BLE_CHARACTERISTIC },
    [PROTECTED_VALUE - 1] = { .kind = SS_BLE_VALUE, .uuid_length = UUID_BYTES,
        .properties = SS_BLE_PROP_READ | SS_BLE_PROP_WRITE,
        .read_security = SS_BLE_ENCRYPTED, .write_security = SS_BLE_ENCRYPTED,
        .capacity = sizeof(protected_value), .length = &protected_length, .data = protected_value },
};

/* One connection at a time. Discovery uses the service UUID filter. The two HID
 * reports and the GATT records from one full ATT response fit the event ring. */
SS_BLE_DECLARE_SECURE_SERVER_NAMED(bt_check_hid_declaration, SS_BLE_CENTRAL | SS_BLE_PERIPHERAL, 1, 16, 0, 64, attributes,
                             SS_BLE_NO_INPUT_NO_OUTPUT, 1);

enum stage {
    STARTING, FIRST_SCAN, FIRST_CONNECT, FIRST_RENDEZVOUS, FIRST_PAIR, FIRST_HID, FIRST_CLOSE,
    BOND_RELOAD, SECOND_SCAN, SECOND_CONNECT, SECOND_RENDEZVOUS, SECOND_ENCRYPT, SECOND_HID, SECOND_CLOSE,
    PERIPHERAL_ADVERTISE, PERIPHERAL_EXCHANGE, PERIPHERAL_CLOSE, COMPLETE,
};
enum error {
    OK, TIMEOUT, CONTROLLER, REQUEST, PROTOCOL, DISCONNECT, STORAGE,
};

struct central_result {
    uint32_t connected, security, restored, bonds, report_maps, keyboard, mouse, disconnect_reason;
    uint64_t elapsed_us;
};
struct hid_result {
    uint32_t stage, error;
    int32_t detail;
    uint32_t bond_reloaded;
    uint32_t peripheral_connected, peripheral_security, peripheral_bonds, protected_writes;
    uint64_t elapsed_us, peripheral_us;
    struct central_result central[CENTRAL_LINKS];
    /* The card's bonds only: a session without them finishes with the result up to phase. */
    uint64_t phase, file_bytes, data_written, metadata_written, interval_us;
};
_Static_assert(sizeof(struct peer_input) == 48, "BlueZ fixture input size");
_Static_assert(sizeof(struct hid_result) == 168, "host.py SD result size");
_Static_assert(offsetof(struct hid_result, phase) == 128, "host.py result size");

static struct hid_result result;
static struct ss_ble_event event;
static struct ss_hogp hid;
static struct ss_hogp_service hid_services[1];
static struct ss_hogp_report hid_reports[2];
static unsigned link;
static uint64_t deadline;
static struct central_result *central;

static uint64_t now(void)
{
    return ss_counter_ticks() / 24;
}

static int failed(enum error error, int detail)
{
    result.error = error;
    result.detail = detail;
    return 0;
}

static int wait(void)
{
    if (ss_live() < 0) return failed(CONTROLLER, -1);
    if (now() >= deadline) return failed(TIMEOUT, 0);
    ss_progress();
    ss_wait_until(deadline);
    return 1;
}

static int ready(int starting)
{
    struct ss_bluetooth_status status;
    if (ss_bluetooth_status(&status) != 1)
        return failed(CONTROLLER, -1);
    if (status.state == SS_BLUETOOTH_READY) return 1;
    if (starting && status.state == SS_BLUETOOTH_STARTING) return 0;
    return -1;
}

static int security_event(void)
{
    if (event.link != link) return 0;
    if (event.type == SS_BLE_EVENT_ENCRYPTED) {
        if (event.status || event.security != SS_BLE_ENCRYPTED ||
            event.restored != (central == &result.central[RECONNECTED_LINK])) {
            failed(PROTOCOL, event.status ? event.status : (event.security << 8) | event.restored);
            return -1;
        }
        if (central) {
            central->security = event.security;
            central->restored = event.restored;
        } else {
            result.peripheral_security = event.security;
        }
        return 1;
    }
    if (event.type != SS_BLE_EVENT_BONDED) return 0;
    if (event.status || event.length != sizeof(struct ss_ble_bond_record)) {
        failed(PROTOCOL, event.status ? event.status : event.length);
        return -1;
    }
    if (central == &result.central[RECONNECTED_LINK]) {
        failed(PROTOCOL, SS_BLE_EVENT_BONDED);
        return -1;
    }
    if (central) {
        struct ss_ble_bond_record record;
        memcpy(&record, event.data, sizeof(record));
        int r = ss_ble_bond_save(&bond_files, bond_path, &record);
        memset(&record, 0, sizeof(record));
        if (r) {
            failed(STORAGE, r);
            return -1;
        }
        ++central->bonds;
    } else {
        ++result.peripheral_bonds;
    }
    memset(event.data, 0, event.length);
    return 1;
}

static int next(void)
{
    for (;;) {
        if (!ss_ble_event(&event)) {
            if (ready(0) != 1) {
                struct ss_bluetooth_status status = {0};
                (void)ss_bluetooth_status(&status);
                return failed(CONTROLLER, (int)status.fault_detail);
            }
            if (!wait()) return 0;
            continue;
        }
        if (event.type == SS_BLE_EVENT_PARAM_REQUEST) {
            int r = ss_ble_param_reply(event.link, 1, NULL);
            if (r != 1) return failed(REQUEST, r);
            continue;
        }
        if (card_bonds && central && event.link == link && event.type == SS_BLE_EVENT_PARAMS_UPDATED && !event.status)
            result.interval_us = 1250u * event.params.interval_min;
        int handled = security_event();
        if (handled < 0) return 0;
        /* A security event itself can satisfy a stage's completion condition. */
        return 1;
    }
}

static int scan_and_connect(int reconnect)
{
    /* The General Discovery interval and window are equal for continuous scan. */
    struct ss_ble_scan scan = { .uuid_length = UUID_BYTES, .min_rssi = -128,
                               .interval = 0x12, .window = 0x12, .duration_ms = SCAN_MS };
    memcpy(scan.uuid, input->service, UUID_BYTES);
    /* The peer switches discovery UUIDs after rebuilding its GATT application. */
    if (reconnect) scan.uuid[0] ^= 1;
    int r = ss_ble_scan(&scan);
    if (r != 1) return failed(REQUEST, r);
    uint8_t address[6], type = 0;
    int found = 0;
    while (next()) {
        if (event.type == SS_BLE_EVENT_SCAN_DONE) {
            if (event.status || !found) return failed(PROTOCOL, event.status);
            break;
        }
        /* ADV_IND is connectable. Keep the address only through the connect call. */
        if (!found && event.type == SS_BLE_EVENT_SCAN_REPORT && event.event_type == 0 && event.address_type <= 1) {
            found = 1;
            type = event.address_type;
            memcpy(address, event.address, sizeof(address));
            r = ss_ble_scan_stop();
            if (r != 1) return failed(REQUEST, r);
        }
    }
    if (result.error) return 0;
    ++result.stage;
    /* Core 5.4 Vol 6 Part B 4.5.1 allows 6 x 1.25 ms. A peer can
     * request a different interval through the SDK parameter exchange. */
    const struct ss_ble_params hid_params = { .interval_min = 6, .interval_max = 6, .supervision = 0x2a };
    r = ss_ble_connect(type, address, &hid_params, CONNECT_MS, &link);
    memset(address, 0, sizeof(address));
    if (r != 1) return failed(REQUEST, r);
    while (next()) {
        if (event.type != SS_BLE_EVENT_CONNECTED || event.link != link) continue;
        if (event.status) return failed(PROTOCOL, event.status);
        central->connected = 1;
        if (card_bonds) result.interval_us = 1250u * event.params.interval_min;
        return 1;
    }
    return 0;
}

static int gatt(const struct ss_ble_gatt_op *operation, uint16_t *start, uint16_t *end)
{
    int r = ss_ble_gatt(link, operation);
    if (r != 1) return failed(REQUEST, r);
    while (next()) {
        if (event.link != link) continue;
        switch (event.type) {
        case SS_BLE_EVENT_GATT_SERVICE:
            *start = event.handle;
            *end = event.end_handle;
            break;
        case SS_BLE_EVENT_GATT_CHARACTERISTIC:
            if (event.uuid_length == UUID_BYTES && !memcmp(event.uuid, input->characteristic, UUID_BYTES) &&
                (event.properties & SS_BLE_PROP_WRITE))
                *start = event.value_handle;
            break;
        case SS_BLE_EVENT_GATT_DONE:
            return !event.status || failed(PROTOCOL, event.status);
        case SS_BLE_EVENT_DISCONNECTED:
            return failed(DISCONNECT, event.status);
        }
    }
    return 0;
}

static int rendezvous(void)
{
    uint16_t start = 0, end = 0;
    struct ss_ble_gatt_op operation = { .kind = SS_BLE_DISCOVER_SERVICES, .start = 1, .end = UINT16_MAX,
                                        .uuid_length = UUID_BYTES };
    memcpy(operation.uuid, input->service, UUID_BYTES);
    if (!gatt(&operation, &start, &end)) return 0;
    if (!start || end <= start) return failed(PROTOCOL, SS_BLE_EVENT_GATT_SERVICE);
    operation = (struct ss_ble_gatt_op){ .kind = SS_BLE_DISCOVER_CHARACTERISTICS, .start = start, .end = end };
    start = 0;
    if (!gatt(&operation, &start, &end)) return 0;
    if (!start) return failed(PROTOCOL, SS_BLE_EVENT_GATT_CHARACTERISTIC);
    operation = (struct ss_ble_gatt_op){ .kind = SS_BLE_WRITE, .handle = start,
                                        .length = UUID_BYTES, .data = input->peripheral };
    return gatt(&operation, &start, &end);
}

static int encrypt(int reconnect)
{
    if (reconnect && !result.bond_reloaded)
        return failed(PROTOCOL, SS_BLE_EVENT_ENCRYPTED);
    if (reconnect && !central->security) {
        int r = ss_ble_secure(link, SS_BLE_ENCRYPTED);
        if (r < 0) return failed(REQUEST, r);
    }
    while (!central->security || (!reconnect && !central->bonds)) {
        if (!next()) return 0;
        if (event.link == link && event.type == SS_BLE_EVENT_DISCONNECTED)
            return failed(DISCONNECT, event.status);
    }
    return 1;
}

static int receive_reports(void)
{
    static const uint8_t keyboard[8] = { 0, 0, 4 };
    static const uint8_t mouse[3] = { 1, 2, 0xfd };
    int is_ready = 0;
    int r = ss_hogp_start(&hid, link, hid_services, 1, hid_reports, 2);
    if (r != 1) return failed(REQUEST, r);
    while (!is_ready || !central->report_maps || !central->keyboard || !central->mouse) {
        if (!next()) return 0;
        struct ss_hogp_event report;
        switch (ss_hogp_event(&hid, &event, &report)) {
        case SS_HOGP_MAP:
            if (!report.length) return failed(PROTOCOL, SS_HOGP_MAP);
            ++central->report_maps;
            break;
        case SS_HOGP_READY:
            is_ready = 1;
            break;
        case SS_HOGP_INPUT:
            if (event.security != SS_BLE_ENCRYPTED || report.dropped)
                return failed(PROTOCOL, SS_HOGP_INPUT);
            if (report.report_id == 1 && report.length == sizeof(keyboard) &&
                !memcmp(report.data, keyboard, sizeof(keyboard)))
                ++central->keyboard;
            else if (report.report_id == 2 && report.length == sizeof(mouse) &&
                     !memcmp(report.data, mouse, sizeof(mouse)))
                ++central->mouse;
            else
                return failed(PROTOCOL, SS_HOGP_INPUT);
            break;
        case SS_HOGP_DISCONNECTED:
            return failed(DISCONNECT, report.status);
        case SS_HOGP_ERROR:
            return failed(PROTOCOL, report.status);
        default:
            break;
        }
    }
    return 1;
}

static int disconnect(int local)
{
    if (local) {
        int r = ss_ble_disconnect(link);
        if (r != 1) return failed(REQUEST, r);
    }
    while (next()) {
        if (event.link != link || event.type != SS_BLE_EVENT_DISCONNECTED) continue;
        if (central) {
            struct ss_hogp_event report;
            (void)ss_hogp_event(&hid, &event, &report);
            central->disconnect_reason = event.status;
        }
        return event.status == (local ? 0x16 : 0x13) || failed(DISCONNECT, event.status);
    }
    return 0;
}

static int round_trip(unsigned index)
{
    uint64_t started = now();
    central = &result.central[index];
    result.stage = index == FIRST_LINK ? FIRST_SCAN : SECOND_SCAN;
    int ok = scan_and_connect(index == RECONNECTED_LINK) &&
             (++result.stage, rendezvous()) &&
             (++result.stage, encrypt(index == RECONNECTED_LINK)) &&
             (++result.stage, receive_reports()) &&
             (++result.stage, disconnect(1));
    central->elapsed_us = now() - started;
    central = NULL;
    return ok;
}

static int peripheral(void)
{
    result.stage = PERIPHERAL_ADVERTISE;
    int r = ss_ble_gatt_set(PROTECTED_VALUE, input->peripheral, UUID_BYTES);
    if (r != 1) return failed(REQUEST, r);
    do {
        if (!next()) return 0;
    } while (event.type != SS_BLE_EVENT_VALUE_SET || event.handle != PROTECTED_VALUE);
    /* LE flags followed by a complete list containing the session's service UUID. */
    struct ss_ble_advertising adv = { .interval_min = 160, .interval_max = 160, .connectable = 1,
                                      .length = 21, .data = { 2, 0x01, 0x06, 17, 0x07 } };
    memcpy(adv.data + 5, input->peripheral, UUID_BYTES);
    r = ss_ble_advertise(&adv);
    if (r != 1) return failed(REQUEST, r);
    result.stage = PERIPHERAL_EXCHANGE;
    while (!result.protected_writes || !result.peripheral_security || !result.peripheral_bonds) {
        if (!next()) return 0;
        switch (event.type) {
        case SS_BLE_EVENT_ADV_STARTED:
        case SS_BLE_EVENT_ADV_DONE:
            if (event.status) return failed(PROTOCOL, event.status);
            break;
        case SS_BLE_EVENT_CONNECTED:
            if (event.status || event.event_type != SS_BLE_PERIPHERAL)
                return failed(PROTOCOL, event.status);
            link = event.link;
            result.peripheral_connected = 1;
            break;
        case SS_BLE_EVENT_WRITTEN:
            if (event.link != link || event.handle != PROTECTED_VALUE || event.length != UUID_BYTES ||
                memcmp(event.data, input->peripheral, UUID_BYTES))
                return failed(PROTOCOL, SS_BLE_EVENT_WRITTEN);
            ++result.protected_writes;
            break;
        case SS_BLE_EVENT_DISCONNECTED:
            return failed(DISCONNECT, event.status);
        }
    }
    result.stage = PERIPHERAL_CLOSE;
    /* The peer closes after it receives the ATT Write Response. */
    return disconnect(0);
}

enum card_phase { PAIR_ON_SD = 1, RESTORE_FROM_SD };

struct card_input {
    struct peer_input peer;
    uint8_t phase;
};
_Static_assert(sizeof(struct card_input) == 49, "BlueZ SD fixture input size");

static void set_bond_path(void)
{
    static const char hex[] = "0123456789ABCDEF";
    bond_path[0] = '/';
    bond_path[1] = 'B';
    for (unsigned i = 0; i < UUID_BYTES; ++i) {
        const unsigned byte = input->peripheral[i];
        bond_path[2 + 2 * i] = hex[byte >> 4];
        bond_path[3 + 2 * i] = hex[byte & 15u];
    }
    memcpy(bond_path + 2 + 2 * UUID_BYTES, ".BIN", sizeof(".BIN"));
}

static int stored_bond(void)
{
    struct ss_stat stat;
    const int r = ss_stat(&bond_files, bond_path, &stat);
    if (r)
        return r;
    if (stat.is_directory || stat.size != SS_BOND_FILE_RECORD_BYTES)
        return -EBADMSG;
    result.file_bytes = stat.size;
    return 0;
}

static int card_run(const struct ss_span *bounds, int restore)
{
    set_bond_path();
    if (restore)
        result.stage = BOND_RELOAD;
    int r = bond_card_start(bounds->base, bounds->bytes, restore);
    if (r)
        return failed(STORAGE, r);
    if (restore) {
        r = stored_bond();
        /* The SDK clears the live table before importing. The restore link
         * can only accept encryption proved with a key from this boot's read. */
        if (!r)
            r = ss_ble_bond_load(&bond_files, bond_path);
        if (r)
            return failed(STORAGE, r);
        result.bond_reloaded = 1;
        return round_trip(RECONNECTED_LINK);
    }

    struct ss_stat stat;
    r = ss_stat(&bond_files, bond_path, &stat);
    if (r != -ENOENT)
        return failed(STORAGE, r ? r : -EEXIST);
    if (!round_trip(FIRST_LINK))
        return 0;
    r = stored_bond();
    return !r || failed(STORAGE, r);
}

void bt_check_hid_run(const struct ss_grant *grant)
{
    const uint64_t started = now();
    if (!grant || grant->finish_by_us <= started + CLOSE_RESERVE_US ||
        !(grant->devices & SS_DEVICE_BLUETOOTH)) ss_fail(1);
    card_bonds = (grant->devices & SS_DEVICE_CARD_WRITE) != 0;
    const struct card_input *card = NULL;
    if (card_bonds) {
        if (grant->region_count < 2 || grant->regions[1].bytes != sizeof(struct card_input)) ss_fail(1);
        card = grant->regions[1].base;
        if (card->phase != PAIR_ON_SD && card->phase != RESTORE_FROM_SD) ss_fail(1);
        input = &card->peer;
        result.phase = card->phase;
    } else {
        if (!grant->region_count || grant->regions[0].bytes != sizeof(*input)) ss_fail(1);
        input = grant->regions[0].base;
    }
    deadline = grant->finish_by_us - CLOSE_RESERVE_US;

    int state, r;
    struct fwr_wear wear = {0};
    while (!(state = ready(1))) {
        if (result.error || !wait()) goto finish;
    }
    if (state < 0) {
        struct ss_bluetooth_status status = {0};
        (void)ss_bluetooth_status(&status);
        failed(CONTROLLER, (int)status.fault_detail);
        goto finish;
    }
    /* The owner has validated table shape. Publish the run-specific UUIDs before
     * requesting the first link, so the owner cannot serve a partially assigned UUID. */
    memcpy(attributes[FIXTURE - 1].uuid, input->peripheral, UUID_BYTES);
    memcpy(attributes[PROTECTED_VALUE - 1].uuid, input->characteristic, UUID_BYTES);

    if (card) {
        if (card_run(&grant->regions[0], card->phase == RESTORE_FROM_SD))
            result.stage = COMPLETE;
        goto finish;
    }
    r = bond_disk_start();
    if (r) { failed(STORAGE, r); goto finish; }
    if (!round_trip(FIRST_LINK)) goto finish;

    result.stage = BOND_RELOAD;
    r = ss_ble_bonds_clear();
    if (r != 1) { failed(STORAGE, r); goto finish; }
    memset(&hid, 0, sizeof(hid));
    memset(hid_services, 0, sizeof(hid_services));
    memset(hid_reports, 0, sizeof(hid_reports));
    if (!(r = bond_disk_remount()))
        r = ss_ble_bond_load(&bond_files, bond_path);
    if (r) { failed(STORAGE, r); goto finish; }
    result.bond_reloaded = 1;
    if (!round_trip(RECONNECTED_LINK)) goto finish;

    r = ss_ble_bonds_clear();
    if (r != 1) { failed(STORAGE, r); goto finish; }
    const uint64_t peripheral_started = now();
    int ok = peripheral();
    result.peripheral_us = now() - peripheral_started;
    if (ok) result.stage = COMPLETE;

finish:
    if (card) {
        r = bond_card_close(&wear);
        result.data_written = wear.data_bytes;
        result.metadata_written = wear.metadata_bytes;
        if (!r && card->phase == RESTORE_FROM_SD && wear.bytes_written)
            r = -EIO;
    } else {
        r = bond_disk_close();
    }
    if (r && !result.error) failed(STORAGE, r);
    memset(&event, 0, sizeof(event));
    result.elapsed_us = now() - started;
    ss_finish(&result, card ? sizeof(result) : offsetof(struct hid_result, phase));
}
