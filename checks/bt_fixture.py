"""Extract the Bluetooth models' wire declarations from pinned Linux and BlueZ sources."""
import hashlib
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
PINS = json.loads((ROOT / 'sources.lock.json').read_text())


def pinned(path, key, manifest):
    record = PINS[key]
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != record['sha256']:
        raise ValueError(f'{path} does not match {key} in sources.lock.json')
    manifest.setdefault('sources', {})[key] = record
    return data


def declarations(text, macros='', structs=''):
    for name in macros.split():
        yield re.search(r'^#define\s+' + name + r'\s+0x[0-9a-fA-F]+', text, re.M)[0]
    for name in structs.split():
        yield re.search(r'struct ' + name + r' \{.*?\} __packed;', text, re.S)[0]


def write(output, filename, lines):
    (output / filename).write_text('\n'.join(lines) + '\n')


def controller(output, text, profile):
    notice = text[:text.index('#ifndef __HCI_H')]
    macros = 'HCI_COMMAND_PKT HCI_ACLDATA_PKT HCI_SCODATA_PKT HCI_EVENT_PKT HCI_ISODATA_PKT'
    structs = ''
    if profile in ('hfp', 'sco'):
        macros += ' HCI_EV_CONN_REQUEST HCI_OP_ACCEPT_CONN_REQ'
        structs = 'hci_ev_conn_request '
    macros += """ HCI_OP_RESET HCI_OP_READ_LOCAL_VERSION HCI_OP_READ_LOCAL_COMMANDS
        HCI_OP_READ_LOCAL_FEATURES HCI_OP_READ_BUFFER_SIZE HCI_OP_READ_BD_ADDR
        HCI_EV_CMD_COMPLETE HCI_EV_CMD_STATUS HCI_EV_DISCONN_COMPLETE"""
    structs += """hci_command_hdr hci_event_hdr hci_acl_hdr hci_sco_hdr hci_iso_hdr
        hci_ev_cmd_complete hci_ev_cmd_status hci_rp_read_local_version hci_rp_read_local_commands
        hci_rp_read_local_features hci_rp_read_buffer_size hci_rp_read_bd_addr"""
    if profile != 'hci':
        macros += ' HCI_OP_CREATE_CONN HCI_OP_DISCONNECT HCI_EV_CONN_COMPLETE HCI_EV_NUM_COMP_PKTS'
        structs += ' hci_cp_create_conn hci_cp_disconnect hci_ev_conn_complete hci_ev_disconn_complete hci_comp_pkts_info'
    if profile in ('incoming', 'return'):
        macros += ' HCI_EV_CONN_REQUEST HCI_OP_ACCEPT_CONN_REQ HCI_OP_REJECT_CONN_REQ'
        structs += ' hci_ev_conn_request hci_cp_accept_conn_req hci_cp_reject_conn_req'
    if profile == 'return':
        macros += ' HCI_OP_CREATE_CONN_CANCEL HCI_OP_WRITE_SCAN_ENABLE'
        structs += ' hci_cp_create_conn_cancel'
    write(output, 'bt-ref.h', [
        notice, '#include <stdint.h>', 'typedef uint8_t __u8; typedef uint16_t __le16;',
        'typedef struct { uint8_t b[6]; } bdaddr_t;', '#define __packed __attribute__((packed))',
        *declarations(text, macros, structs)])
    if profile == 'sco':
        write(output, 'sco-ref.h', [notice, 'typedef uint32_t __le32;',
              *declarations(text, structs='hci_coding_format hci_cp_enhanced_setup_sync_conn')])


def discovery(output, text, profile):
    lines = [text[:text.index('#ifndef __SDP_H')]]
    if profile == 'avdtp':
        lines.extend(declarations(text, 'SDP_SVC_SEARCH_ATTR_REQ SDP_SVC_SEARCH_ATTR_RSP SDP_UINT16 SDP_UUID16 SDP_SEQ8'))
    else:
        macros = 'SDP_PSM'
        if profile == 'server':
            macros += ' SDP_SVC_SEARCH_REQ SDP_SVC_SEARCH_RSP SDP_SVC_ATTR_REQ SDP_SVC_ATTR_RSP'
        lines.extend(declarations(text, macros + """ HANDSFREE_SVCLASS_ID L2CAP_UUID RFCOMM_UUID
            SDP_SVC_SEARCH_ATTR_REQ SDP_SVC_SEARCH_ATTR_RSP SDP_ERROR_RSP SDP_UINT8 SDP_UINT16
            SDP_UINT32 SDP_UUID16 SDP_UUID32 SDP_UUID128 SDP_SEQ8 SDP_ALT8 SDP_TEXT_STR16
            SDP_ATTR_RECORD_HANDLE SDP_ATTR_SVCLASS_ID_LIST SDP_ATTR_PROTO_DESC_LIST
            SDP_ATTR_PFILE_DESC_LIST SDP_ATTR_SUPPORTED_FEATURES"""))
        lines.append(re.search(r'typedef struct \{\s*uint8_t\s+pdu_id;.*?sdp_pdu_hdr_t;', text, re.S)[0])
    write(output, 'sdp-ref.h', lines)


def prepare(args, files, *, hci='acl', sdp='client', snapshot=False):
    """Only checks that compile inside inputs/ need a copy of the local files."""
    manifest = {}
    for name in [*files, 'checks/bt_fixture.py']:
        data = (ROOT / name).read_bytes()
        manifest[name] = hashlib.sha256(data).hexdigest()
        if snapshot:
            dest = args.output / 'inputs' / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(data)

    def source(directory, key):
        relative = PINS[key]['archive'].split('/', 1)[1]
        return pinned(directory / relative, key, manifest).decode()

    controller(args.output, source(args.source, 'bluetooth-hci-include-net-bluetooth-hci-h'), hci)
    if 'l2cap_source' in args:
        text = source(args.l2cap_source, 'board-bluetooth-l2cap-h')
        write(args.output, 'l2cap-ref.h', [text[:text.index('#ifndef __L2CAP_H')], *declarations(text,
            """L2CAP_CONN_REQ L2CAP_CONN_RSP L2CAP_CONF_REQ L2CAP_CONF_RSP L2CAP_DISCONN_REQ
               L2CAP_DISCONN_RSP L2CAP_CID_SIGNALING L2CAP_PSM_SDP L2CAP_PSM_RFCOMM L2CAP_ECHO_REQ""",
            """l2cap_hdr l2cap_cmd_hdr l2cap_conn_req l2cap_conn_rsp l2cap_conf_req
               l2cap_conf_rsp l2cap_disconn_req""")])
    if 'sdp_source' in args:
        discovery(args.output, source(args.sdp_source, 'bluetooth-sdp-lib-sdp-h'), sdp)
    if 'rfcomm_source' in args:
        text = source(args.rfcomm_source, 'bluetooth-rfcomm-include-net-bluetooth-rfcomm-h')
        core = source(args.rfcomm_source, 'bluetooth-rfcomm-net-bluetooth-rfcomm-core-c')
        write(args.output, 'rfcomm-ref.h', [
            text[:text.index('#include')], 'typedef uint8_t u8;',
            *declarations(text, """RFCOMM_SABM RFCOMM_DISC RFCOMM_UA RFCOMM_DM RFCOMM_UIH
                             RFCOMM_PN RFCOMM_MSC RFCOMM_RPN RFCOMM_TEST""", 'rfcomm_pn rfcomm_rpn rfcomm_msc'),
            core[:core.index('#include')],
            re.search(r'static unsigned char rfcomm_crc_table\[256\] = \{.*?\};', core, re.S)[0]])
    return manifest
