/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BLUETOOTH_CHECK_CASES_H
#define SUNSTONE_BLUETOOTH_CHECK_CASES_H

#include "sunstone_app.h"

extern const struct ss_ble bt_check_le_declaration;
extern const struct ss_ble bt_check_le_measured_declaration;
extern const struct ss_ble bt_check_hid_declaration;
extern const struct ss_ble bt_check_le_links_declaration;
extern const struct ss_bluetooth_classic bt_check_classic_declaration;
extern const struct ss_bluetooth_classic bt_check_classic_audio_declaration;
extern const struct ss_bluetooth_classic bt_check_classic_hfp_declaration;

/* A case's inputs, read whole by main.c: /input/peer, the peer fixture's record for this run (each case checks its
 * size), and the optional second file the case names (/input/expected for Classic, /input/media for Classic audio;
 * bytes 0 when absent). */
struct bt_check_input {
    const void *peer;
    size_t peer_bytes;
    const void *second;
    size_t second_bytes;
};

/* A case runs until it completes; it then closes its link and finishes with what it measured. Its waits have no
 * deadline of their own beyond each operation's: the run's bound is the runner's stop, which parks the application. */
SS_NORETURN void bt_check_le_restart(void);
SS_NORETURN void bt_check_le_credit(void);
SS_NORETURN void bt_check_le_run(const struct bt_check_input *in, int report_measurement);
SS_NORETURN void bt_check_hid_run(const struct bt_check_input *in);
SS_NORETURN void bt_check_le_links_run(const struct bt_check_input *in);
SS_NORETURN void bt_check_classic_run(const struct bt_check_input *in);
SS_NORETURN void bt_check_classic_audio_run(const struct bt_check_input *in);
SS_NORETURN void bt_check_classic_hfp_run(const struct bt_check_input *in);

#endif
