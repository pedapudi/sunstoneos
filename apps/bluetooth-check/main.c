/* SPDX-License-Identifier: Apache-2.0 */
#include "cases.h"
#include "sunstone_ble.h"

enum bluetooth_check_case {
    LE = 1, LE_HID, LE_LINKS, CLASSIC, CLASSIC_AUDIO, CLASSIC_HFP, LE_MEASUREMENT,
};

const unsigned ss_bluetooth_runtime_declaration = 1;

void bluetooth_check_init(void);
void bluetooth_check_main(const struct ss_grant *grant);

void bluetooth_check_init(void)
{
    /* The same task can run the Classic audio or HID fixture. */
    ss_main_task(2, 16384, SS_CORE(2));
}

void bluetooth_check_main(const struct ss_grant *grant)
{
    /* In a session that grants card writes, the LE HID case stores its bonds on the card, and the approved write bounds
     * remain the runner's first input. */
    const int card_bonds = grant && (grant->devices & SS_DEVICE_CARD_WRITE);
    const unsigned selector_index = card_bonds ? 1 : 0;
    if (!grant || !grant->finish_by_us || !(grant->devices & SS_DEVICE_BLUETOOTH) ||
        grant->region_count <= selector_index || grant->regions[selector_index].bytes != 4)
        ss_fail(0x100);
    const uint8_t *selector = grant->regions[selector_index].base;
    if (selector[0] != 'B' || selector[1] != 'T' || selector[2] != 1)
        ss_fail(0x100);
    const enum bluetooth_check_case selected = selector[3];

    struct ss_grant fixture = *grant;
    --fixture.region_count;
    const struct ss_span inputs[] = {grant->regions[0], grant->regions[grant->region_count > 2 ? 2 : 0]};
    if (card_bonds) {
        if (selected != LE_HID || grant->region_count != 3)
            ss_fail(0x100);
        fixture.regions = inputs;
    } else {
        ++fixture.regions;
    }

    const struct ss_ble *le = NULL;
    const struct ss_bluetooth_classic *classic = NULL;
    switch (selected) {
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
    case LE:
    case LE_MEASUREMENT: bt_check_le_run(&fixture, selected == LE_MEASUREMENT);
    case LE_HID: bt_check_hid_run(&fixture);
    case LE_LINKS: bt_check_le_links_run(&fixture);
    case CLASSIC: bt_check_classic_run(&fixture);
    case CLASSIC_AUDIO: bt_check_classic_audio_run(&fixture);
    case CLASSIC_HFP: bt_check_classic_hfp_run(&fixture);
    }
    ss_fail(0x100);
}
