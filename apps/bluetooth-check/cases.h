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

SS_NORETURN void bt_check_le_run(const struct ss_grant *grant, int report_measurement);
SS_NORETURN void bt_check_hid_run(const struct ss_grant *grant);
SS_NORETURN void bt_check_le_links_run(const struct ss_grant *grant);
SS_NORETURN void bt_check_classic_run(const struct ss_grant *grant);
SS_NORETURN void bt_check_classic_audio_run(const struct ss_grant *grant);
SS_NORETURN void bt_check_classic_hfp_run(const struct ss_grant *grant);

#endif
