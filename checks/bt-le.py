#!/usr/bin/env python3
"""The LE links (drivers/bluetooth/bt_le.c) over the HCI model of checks/bt-hci.py, the GATT client
and server (drivers/bluetooth/bt_gatt.c and bt_gatts.c) and the host's scan duplicate filter (drivers/bluetooth/bt_unique.c).

bt-hci.py builds the pinned Linux wire-layout header and runs the HCI model; this check then compiles checks/bt-le.c
against the same header with the UART, H4, HCI, LE, GATT and filter sources under ASan and UBSan, runs it, and compiles
bt_le.c, bt_gatt.c, bt_gatts.c and bt_unique.c for the board's target, freestanding."""
import argparse
import hashlib
import pathlib
import re
import shutil
import subprocess
import sys

GATE_RUNS = [['--source', '{cache}/sources/bluetooth-hci', '--output', '{output}',
              '--zephyr', '{cache}/sources/bluetooth-security-zephyr-v4.2.1']]
CHECK_INPUTS = ['cmake/sunstone-os-core.cmake', 'include/aic8800_firmware.h']
parser = argparse.ArgumentParser()
parser.add_argument('--source', type=pathlib.Path, required=True)
parser.add_argument('--output', type=pathlib.Path, required=True)
parser.add_argument('--zephyr', type=pathlib.Path)
args = parser.parse_args()
root = pathlib.Path(__file__).resolve().parents[1]
args.output.mkdir(parents=True, exist_ok=False)
hci = args.output / 'hci'
subprocess.run([sys.executable, '-B', str(root / 'checks/bt-hci.py'), '--source', str(args.source), '--output', str(hci)],
               cwd=root, check=True, stdout=subprocess.DEVNULL)
zephyr = args.zephyr or args.source.parent / 'bluetooth-security-zephyr-v4.2.1'
types = (zephyr / 'include/zephyr/bluetooth/hci_types.h').read_bytes()
assert hashlib.sha256(types).hexdigest() == 'd93513765c29c3f93d3c83f47204c92804f1fcdd80daac0be63a132bdd5eaf81'
text = types.decode()
wire = [text[:text.index('#ifndef')], '#define BT_OGF_LE 8u',
        '#define BT_OP(ogf, ocf) (((ogf) << 10) | (ocf))', '#define BIT(n) (1u << (n))']
for name in ('OP_LE_READ_LOCAL_FEATURES', 'OP_LE_READ_REMOTE_FEATURES', 'OP_LE_READ_MAX_DATA_LEN',
             'OP_LE_SET_DATA_LEN', 'OP_LE_SET_PHY', 'EVT_LE_REMOTE_FEAT_COMPLETE', 'EVT_LE_DATA_LEN_CHANGE',
             'EVT_LE_PHY_UPDATE_COMPLETE', 'LE_PHY_1M', 'LE_PHY_2M', 'LE_PHY_PREFER_2M',
             'OP_LE_CONN_UPDATE', 'OP_LE_CONN_PARAM_REQ_REPLY', 'EVT_LE_CONN_UPDATE_COMPLETE'):
    wire.append(re.search(r'^#define BT_HCI_' + name + r'\s+[^\n]+', text, re.M)[0])
for name in ('rp_le_read_local_features', 'cp_le_read_remote_features', 'evt_le_remote_feat_complete',
             'rp_le_read_max_data_len', 'cp_le_set_phy', 'evt_le_phy_update_complete',
             'cp_le_set_data_len', 'rp_le_set_data_len', 'evt_le_data_len_change', 'evt_le_conn_update_complete'):
    wire.append(re.search(r'struct bt_hci_' + name + r' \{.*?\} __packed;', text, re.S)[0])
wire.append(re.search(r'struct hci_cp_le_conn_update \{.*?\} __packed;', text, re.S)[0])
(hci / 'bt-le-ref.h').write_text('\n'.join(wire) + '\n')
cc = shutil.which('clang-21')
assert cc


def run(command):
    return subprocess.check_output(command, cwd=root, stderr=subprocess.STDOUT, text=True)


cmake = (root / 'cmake/sunstone-os-core.cmake').read_text()
baud_match = re.search(r'set\(SUNSTONE_A733_BLUETOOTH_UART_BAUD\s+"([0-9]+)"', cmake)
assert baud_match, 'SUNSTONE_A733_BLUETOOTH_UART_BAUD default missing in cmake/sunstone-os-core.cmake'
default_baud = int(baud_match.group(1))
baud_block = cmake[baud_match.start():cmake.index('SUNSTONE_A733_BLUETOOTH_UART_BAUD=${bt_uart_baud}', baud_match.start())]
assert 'SUNSTONE_A733_OS_RADIO_SCAN' not in baud_block, 'Bluetooth UART rate selection must not require SUNSTONE_A733_OS_RADIO_SCAN'
fw_header = (root / 'include/aic8800_firmware.h').read_text()
fw_baud = int(re.search(r'#define\s+AIC8800_BT_UART_DEFAULT_BAUD\s+([0-9]+)u', fw_header).group(1))
assert default_baud == fw_baud, f'OS default baud {default_baud} differs from firmware default {fw_baud}'

log = ''
for name, extra in (('bt-le-model', []), ('bt-le-measured', ['-DSUNSTONE_A733_BLUETOOTH_MEASURE=1',
                                                        'apps/os/bluetooth-measure.c'])):
    model = args.output / name
    log += run([cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
                f'-DBT_TEST_UART_BAUD={default_baud}u', '-Iinclude',
                '-Ichecks', '-I' + str(hci), *extra, 'drivers/uart/a733_uart.c', 'drivers/bluetooth/bt_h4.c',
                'drivers/bluetooth/bt_hci.c', 'drivers/bluetooth/bt_le.c', 'drivers/bluetooth/bt_gatt.c',
                'drivers/bluetooth/bt_gatts.c', 'drivers/bluetooth/bt_unique.c', 'drivers/bluetooth/bt_acl.c', 'checks/bt-le.c', '-o', str(model)])
    log += run([str(model)])
# Planted mutation: reverting the default rate to 1.5 Mbaud must fail the rate check.
mutant = args.output / 'bt-le-rate-mutant'
run([cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g',
     '-DBT_TEST_UART_BAUD=1500000u', '-DSUNSTONE_A733_BLUETOOTH_MEASURE=1',
     '-Iinclude', '-Ichecks', '-I' + str(hci), 'apps/os/bluetooth-measure.c',
     'drivers/uart/a733_uart.c', 'drivers/bluetooth/bt_h4.c', 'drivers/bluetooth/bt_hci.c',
     'drivers/bluetooth/bt_le.c', 'drivers/bluetooth/bt_gatt.c', 'drivers/bluetooth/bt_gatts.c',
     'drivers/bluetooth/bt_unique.c', 'drivers/bluetooth/bt_acl.c', 'checks/bt-le.c', '-o', str(mutant)])
mutant_run = subprocess.run([str(mutant)], cwd=root, capture_output=True, text=True)
(args.output / 'rate-mutation-failure.log').write_text(mutant_run.stdout + mutant_run.stderr)
assert mutant_run.returncode != 0, '1.5 Mbaud default mutation unexpectedly passed in bt-le'
log += run([cc, '--target=aarch64-none-elf', '-std=c11', '-Wall', '-Wextra', '-Werror', '-ffreestanding', '-fno-builtin',
            '-O2', '-Iinclude', '-c', 'drivers/bluetooth/bt_le.c', '-o', str(args.output / 'bt_le.o')])
for name in ('bt_unique', 'bt_gatt', 'bt_gatts'):
    log += run([cc, '--target=aarch64-none-elf', '-std=c11', '-Wall', '-Wextra', '-Werror', '-ffreestanding', '-fno-builtin',
                '-O2', '-Iinclude', '-c', f'drivers/bluetooth/{name}.c', '-o', str(args.output / f'{name}.o')])
(args.output / 'model.log').write_text(log)
print(log, end='')
print('LE link and GATT client and server models under ASan/UBSan and native compilation passed.')
