/* SPDX-License-Identifier: Apache-2.0 */
/* bluetooth-check: the Bluetooth fixture cases. /input/case selects one: four bytes 'B', 'T', 1 and the case number
 * (enum bluetooth_check_case; host.py case_input). Cases with peers read /input/peer and some cases read a second
 * file (cases.h). */
#include "cases.h"
#include "sunstone_ble.h"
#include <stdlib.h>

enum bluetooth_check_case {
    LE = 1, LE_HID, LE_LINKS, CLASSIC, CLASSIC_AUDIO, CLASSIC_HFP, LE_MEASUREMENT, LE_RESTART, LE_CREDIT,
};

const unsigned ss_bluetooth_runtime_declaration = 1;
/* The largest case result: the Classic serial stream's measurement (classic.c struct speed_result, 960 bytes). The
 * cases' result sizes are listed in docs/bluetooth-check.md. */
const uint32_t ss_result_bytes = 960;

void bluetooth_check_init(void);
void bluetooth_check_main(void);

void bluetooth_check_init(void)
{
    /* The same task can run the Classic audio or HID fixture. */
    ss_main_task(2, 32768, SS_CORE(2));
}

/* The file at path read whole into the heap; 0 when it is absent, and an empty file is refused. */
static size_t read_input(const char *path, const void **data)
{
    uint64_t size = 0;
    int directory = 0;
    if (ss_file_stat(path, &size, &directory)) return 0;
    void *buffer = directory || !size || size > SIZE_MAX ? NULL : malloc((size_t)size);
    if (!buffer) ss_fail(0x100);
    const int fd = ss_file_open(path, SS_FILE_READ);
    if (fd < 0) ss_fail(0x100);
    const long got = ss_file_read(fd, 0, buffer, (size_t)size);
    (void)ss_file_close(fd);
    if (got != (long)size) ss_fail(0x100);
    *data = buffer;
    return (size_t)size;
}

void bluetooth_check_main(void)
{
    /* One descriptor at a time: the inputs here, and the LE HID case's bond file (bond_store.c). */
    const uint8_t *selector = NULL;
    if (read_input("/input/case", (const void **)&selector) != 4 ||
        selector[0] != 'B' || selector[1] != 'T' || selector[2] != 1)
        ss_fail(0x100);
    const enum bluetooth_check_case selected = selector[3];
    struct bt_check_input in = {0};
    in.peer_bytes = read_input("/input/peer", &in.peer);
    if (selected == CLASSIC) in.second_bytes = read_input("/input/expected", &in.second);
    if (selected == CLASSIC_AUDIO) in.second_bytes = read_input("/input/media", &in.second);

    const struct ss_ble *le = NULL;
    const struct ss_bluetooth_classic *classic = NULL;
    switch (selected) {
    case LE_CREDIT:
    case LE_RESTART:
    case LE: le = &bt_check_le_declaration; break;
    case LE_MEASUREMENT: le = &bt_check_le_measured_declaration; break;
    case LE_HID: le = &bt_check_hid_declaration; break;
    case LE_LINKS: le = &bt_check_le_links_declaration; break;
    case CLASSIC: classic = &bt_check_classic_declaration; break;
    case CLASSIC_AUDIO: classic = &bt_check_classic_audio_declaration; break;
    case CLASSIC_HFP: classic = &bt_check_classic_hfp_declaration; break;
    default: ss_fail(0x100);
    }
    if (ss_bluetooth_declare(le, classic) != 1)
        ss_fail(0x101);
    switch (selected) {
    case LE_CREDIT: bt_check_le_credit();
    case LE_RESTART: bt_check_le_restart();
    case LE:
    case LE_MEASUREMENT: bt_check_le_run(&in, selected == LE_MEASUREMENT);
    case LE_HID: bt_check_hid_run(&in);
    case LE_LINKS: bt_check_le_links_run(&in);
    case CLASSIC: bt_check_classic_run(&in);
    case CLASSIC_AUDIO: bt_check_classic_audio_run(&in);
    case CLASSIC_HFP: bt_check_classic_hfp_run(&in);
    }
    ss_fail(0x100);
}
