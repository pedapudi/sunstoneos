#!/usr/bin/env python3
"""Adapt the pinned TinyUSB CDC receive path without changing bridge protocols."""
import argparse
import hashlib
from pathlib import Path
PIN = '07a8843a16083fcadc4197eccad6a59d8fea7c6c2e88ec9d75947a1268516dd2'
def prepare(source, output):
    data = source.read_bytes()
    if hashlib.sha256(data).hexdigest() != PIN:
        raise ValueError('CDC source differs from the pinned revision')
    s = data.decode().replace('TUH_EPBUF_DEF(ctrl, 8);','TUH_EPBUF_DEF(ctrl, 16);')
    a = s.index('  } else if (ep_addr == p_cdc->stream.rx.ep_addr) {')
    b = s.index('  } else if (ep_addr == p_cdc->ep_notif)', a)
    s = s[:a] + '''  } else if (ep_addr == p_cdc->stream.rx.ep_addr) {
    sunstone_cdch_rx_done(idx, xferred_bytes, event == XFER_RESULT_SUCCESS);
''' + s[b:]
    # Error completions must release the retained RX slot too.
    s = s.replace('  TU_VERIFY(event == XFER_RESULT_SUCCESS);', '')
    s = s.replace('  if (ep_addr == p_cdc->stream.tx.ep_addr) {',
                  '  if (ep_addr == p_cdc->stream.tx.ep_addr) {\n    TU_VERIFY(event == XFER_RESULT_SUCCESS);')
    s = s.replace('tu_edpt_stream_read_xfer(&p_cdc->stream.rx)', 'sunstone_cdch_rx_start(get_idx_by_ptr(p_cdc))')
    marker = '//--------------------------------------------------------------------+\n// Weak stubs:'
    injected = '''/* SunstoneOS retained RX slots; the original class owns enumeration/control. */
#include "sunstone_usb_serial.h"
#include "sunstone_stack_callbacks.h"
extern bool sunstone_serial_prepare(unsigned,uint8_t,uint8_t,uint8_t);
extern void sunstone_usbh_config_continue(uint8_t,uint8_t);
static uint64_t sunstone_rx_cookie[CFG_TUH_CDC];
static uint64_t sunstone_generation[CFG_TUH_CDC];
bool sunstone_cdch_rx_start(uint8_t idx) {
  cdch_interface_t *p=get_itf(idx);
  size_t count; uint64_t cookie;
  if (!p || !p->mounted || !usbh_edpt_claim(p->daddr,p->stream.rx.ep_addr)) return false;
  uint8_t *buf=ss_usb_serial_rx_buffer(idx,&cookie,&count);
  if (!buf) { usbh_edpt_release(p->daddr,p->stream.rx.ep_addr); return false; }
  sunstone_rx_cookie[idx]=cookie;
  if (!usbh_edpt_xfer(p->daddr,p->stream.rx.ep_addr,buf,(uint16_t)count)) {
    ss_usb_serial_rx_complete(idx,cookie,0,false);
    usbh_edpt_release(p->daddr,p->stream.rx.ep_addr); return false;
  }
  return true;
}
static void sunstone_cdch_rx_done(uint8_t idx,uint32_t count,bool ok) {
  ss_usb_serial_rx_complete(idx,sunstone_rx_cookie[idx],count,ok);
  if(ok) sunstone_cdch_rx_start(idx);
}
'''
    assert marker in s
    s = s.replace(marker, injected + '\n' + marker)
    old = '    tuh_cdc_mount_cb(idx);'
    s = s.replace(old, '''    if (!sunstone_serial_prepare(idx,p_cdc->daddr,p_cdc->stream.rx.ep_addr,p_cdc->stream.tx.ep_addr) ||
        !ss_usb_serial_attach(idx,++sunstone_generation[idx],p_cdc->stream.rx.mps,
#if CFG_TUH_CDC_FTDI
       p_cdc->serial_drid == SERIAL_DRIVER_FTDI
#else
       false
#endif
       )) { p_cdc->mounted=false; return; }
''' + old)
    s = s.replace('      tuh_cdc_umount_cb(idx);',
                  '      ss_usb_serial_detach(idx);\n      tuh_cdc_umount_cb(idx);')
    # Preserve the original interface before a failed setup clears its slot.
    marker = 'static void set_config_complete(cdch_interface_t *p_cdc, bool success) {\n'
    assert marker in s
    s = s.replace(marker, marker +
        '  const uint8_t daddr = p_cdc->daddr;\n'
        '  const uint8_t itf_offset = (p_cdc->serial_drid == SERIAL_DRIVER_ACM) ? 1 : 0;\n'
        '  const uint8_t interface = p_cdc->bInterfaceNumber + itf_offset;\n')
    old = ('  const uint8_t itf_offset = (p_cdc->serial_drid == SERIAL_DRIVER_ACM) ? 1 : 0;\n'
           '  usbh_driver_set_config_complete(p_cdc->daddr, p_cdc->bInterfaceNumber + itf_offset);')
    assert old in s
    s = s.replace(old, '''#if SUNSTONE_USB_HOST_ASYNC_ONLY
  sunstone_usbh_config_continue(daddr, interface);
#else
  usbh_driver_set_config_complete(daddr, interface);
#endif''')
    # The class switches on the immutable table for the enumerated bridge.
    members = ('open', 'process_set_config', 'request_complete', 'set_control_line_state',
               'set_baudrate', 'set_data_format', 'set_line_coding')
    marker = 'bool cdch_init(void) {\n'
    assert marker in s
    s = s.replace(marker, marker + ''.join(
        f'  SS_STACK_ARRAY(tinyusb_cdc.{member}, serial_drivers, {member});\n'
        for member in members))
    for member in members:
        pointer = f'driver->{member}'
        s = s.replace(f'{pointer}(', f'SS_STACK_LOAD(tinyusb_cdc.{member}, {pointer})(')
    s = s.replace('xfer->complete_cb(xfer);',
                  'SS_STACK_LOAD(tinyusb_cdc.user_complete, xfer->complete_cb)(xfer);')
    for callback in ('cdch_process_set_config', 'cdch_set_line_coding_stage1_baudrate_complete',
                     'cdch_set_line_coding_stage2_data_format_complete'):
        s = s.replace(f', {callback},', f', SS_STACK_BIND(tinyusb_host.control_complete, {callback}),')
    s = s.replace('? cdch_internal_control_complete :',
                  '? SS_STACK_BIND(tinyusb_host.control_complete, cdch_internal_control_complete) :')
    s += '\n' + Path(__file__).with_name('serial-control.inc').read_text()
    output.parent.mkdir(parents=True, exist_ok=True)
    if not output.is_file() or output.read_text() != s:      # unchanged output keeps its time: nothing recompiles
        output.write_text(s)
if __name__ == '__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--source',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True)
    a=p.parse_args(); prepare(a.source,a.output)
