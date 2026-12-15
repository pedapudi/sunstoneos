#!/usr/bin/env python3
"""Prepare a private pinned TinyUSB host tree with bounded SuperSpeed BOT and keyboard enumeration."""
import argparse,hashlib,subprocess
from pathlib import Path
PINS={'class/hid/hid_host.c': '5c0add1606bfd97ef9cf739c713a1875dc8dbeb434d8a3d7c27b074ccaf34c3e', 'common/tusb_types.h': '60debb8a21b42e32f8664ac53913e9711470293ab79f1c312000df9112aacf8c', 'tusb.c': '02c521aa1a3b97ffdb7a6b29d77e18353c368f16187ade6b311b1706f519db15', 'host/usbh.c': '8b87d1b3a90962ec02d8b643c43a3385452e5976094f453ad4a19e0216fd711d', 'class/msc/msc_host.c': 'd4a31430507766f022047572b6162a57d9a4286782a262010b8f014361463e1a'}
def replace(s,a,b):
    assert a in s,a[:80]
    return s.replace(a,b)
def prepare(source,out):
    """The tree is built in memory and each file written only when its bytes differ from the output's, so a configure of
    an unchanged tree rewrites nothing and the build recompiles nothing (a copy of the whole tree followed by edits in
    place rewrote every file on every configure)."""
    for name,digest in PINS.items():assert hashlib.sha256((source/name).read_bytes()).hexdigest()==digest,name+" differs from pinned TinyUSB"
    files={p.relative_to(source).as_posix():p.read_bytes() for p in sorted(source.rglob('*')) if p.is_file()}
    def change(name,fn):
        files[name]=fn((source/name).read_text()).encode()
    change('common/tusb_types.h',lambda s:replace(s,'TUSB_SPEED_HIGH = 2,','TUSB_SPEED_HIGH = 2,\n  TUSB_SPEED_SUPER = 3,'))
    change('tusb.c',lambda s:replace(replace(s,'{"Full", "Low", "High"}','{"Full", "Low", "High", "Super"}'),'if (speed == TUSB_SPEED_HIGH) {\n        // Bulk highspeed', 'if (speed == TUSB_SPEED_SUPER) {\n        TU_ASSERT(max_packet_size == 1024);\n      } else if (speed == TUSB_SPEED_HIGH) {\n        // Bulk highspeed'))
    def msc(s):
        s=replace(s,'#include "tusb_option.h"','#include "tusb_option.h"\n#include "usb-host-memory.h"')
        s=replace(s,'} capacity[CFG_TUH_MSC_MAXLUN];','} *capacity;')
        s=replace(s,'  return p_msc->capacity[lun].block_',
                    '  TU_VERIFY(p_msc->capacity && lun < p_msc->max_lun, 0);\n  return p_msc->capacity[lun].block_')
        s=replace(s,'  const uint32_t block_size = p_msc->capacity[lun].block_size;',
                    '  TU_VERIFY(p_msc->capacity && lun < p_msc->max_lun);\n'
                    '  const uint32_t block_size = p_msc->capacity[lun].block_size;\n  TU_VERIFY(block_size);')
        s=replace(s,'  tu_memclr(p_msc, sizeof(msch_interface_t));',
                    '  usb_host_free(p_msc->capacity);\n  tu_memclr(p_msc, sizeof(msch_interface_t));')
        s=replace(s,'  // MAXLUN\'s response is minus 1 by specs, STALL means 1',"""  // BOT 1.0 section 3.2: the reply names the last LUN. A STALL means LUN 0.
  TU_VERIFY(xfer->result==XFER_RESULT_STALLED ||
      (xfer->result==XFER_RESULT_SUCCESS && xfer->actual_len==1 && usbh_get_enum_buf()[0]<=15),);""")
        s=replace(s,'  // TODO multiple LUN support',
                    '  p_msc->capacity=usb_host_zalloc(p_msc->max_lun*sizeof(*p_msc->capacity));\n  TU_VERIFY(p_msc->capacity,);')
        s=replace(s,'static bool config_test_unit_ready_complete(uint8_t dev_addr, tuh_msc_complete_data_t const* cb_data) {',
                    """static bool config_next_lun(uint8_t dev_addr, uint8_t lun) {
  msch_interface_t* p_msc = get_itf(dev_addr);
  if (++lun < p_msc->max_lun)
    return tuh_msc_test_unit_ready(dev_addr,lun,config_test_unit_ready_complete,0);
  p_msc->mounted = true;
  tuh_msc_mount_cb(dev_addr);
  usbh_driver_set_config_complete(dev_addr, p_msc->itf_num);
  return true;
}

static bool config_test_unit_ready_complete(uint8_t dev_addr, tuh_msc_complete_data_t const* cb_data) {""")
        s=replace(s,'    // TODO limit number of retries',
                    '    // The adapter bounds selection by the attachment deadline.')
        s=replace(s,'  TU_ASSERT(csw->status == 0);\n  TU_ASSERT(tuh_msc_test_unit_ready',
                    """  if (csw->status != 0) return config_next_lun(dev_addr,cbw->lun);
  const uint8_t *sense=cb_data->scsi_data;
  // A vacant slot has no capacity. Retry UNIT ATTENTION and temporary
  // NOT READY under the attachment deadline.
  const unsigned key=sense[2]&15;
  if (key!=SCSI_SENSE_UNIT_ATTENTION && !(key==SCSI_SENSE_NOT_READY && sense[12]==4 && sense[13]==1))
    return config_next_lun(dev_addr,cbw->lun);
  TU_ASSERT(tuh_msc_test_unit_ready""")
        s=replace(s,'  TU_ASSERT(csw->status == 0);\n  msch_interface_t* p_msc',
                    '  if (csw->status != 0) return config_next_lun(dev_addr,cbw->lun);\n  msch_interface_t* p_msc')
        s=replace(s,"""  // Mark enumeration is complete
  p_msc->mounted = true;
  tuh_msc_mount_cb(dev_addr);

  // notify usbh that driver enumeration is complete
  usbh_driver_set_config_complete(dev_addr, p_msc->itf_num);

  return true;""","""  return config_next_lun(dev_addr,cbw->lun);""")
        s=replace(s,'bool msch_xfer_cb(uint8_t dev_addr,','''extern bool a733_tinyusb_bot_recover(uint8_t daddr);
/* Called only after the board adapter completes its bounded reset sequence. */
bool a733_tinyusb_msc_retry(uint8_t daddr) {
  msch_interface_t *p_msc=get_itf(daddr);
  msch_epbuf_t *epbuf=get_epbuf(daddr);
  p_msc->stage=MSC_STAGE_CMD;
  p_msc->data_xferred=0;
  return usbh_edpt_xfer(daddr,p_msc->ep_out,(uint8_t *)&epbuf->cbw,sizeof(msc_cbw_t));
}
bool msch_xfer_cb(uint8_t dev_addr,''')
        s=replace(s,'  switch (p_msc->stage) {','''  if(event==XFER_RESULT_STALLED)return a733_tinyusb_bot_recover(dev_addr);
  switch (p_msc->stage) {''')
        s=replace(s,'(uint16_t)(sizeof(tusb_desc_interface_t) + desc_itf->bNumEndpoints * sizeof(tusb_desc_endpoint_t));','(uint16_t)(sizeof(tusb_desc_interface_t) + desc_itf->bNumEndpoints * (sizeof(tusb_desc_endpoint_t) + (tuh_speed_get(dev_addr)==TUSB_SPEED_SUPER?6:0)));')
        return replace(s,'ep_desc = (tusb_desc_endpoint_t const*) tu_desc_next(ep_desc);','''ep_desc = (tusb_desc_endpoint_t const*) tu_desc_next(ep_desc);
    if(tuh_speed_get(dev_addr)==TUSB_SPEED_SUPER){
      const uint8_t *comp=(const uint8_t *)ep_desc;
      TU_ASSERT(comp[0]==6 && comp[1]==0x30,0);
      ep_desc=(const tusb_desc_endpoint_t *)(comp+6);
    }''')
    change('class/msc/msc_host.c',msc)
    def hid(s):
        s=replace(s,'  uint16_t epin_size;',"""#if SUNSTONE_USB_HOST_GENERIC
  uint8_t *input;
#endif
  uint16_t epin_size;""")
        s=replace(s,'bool tuh_hid_receive_report(uint8_t daddr, uint8_t idx) {',"""#if SUNSTONE_USB_HOST_GENERIC
/* Native Report protocol receives into the owning interface's parsed length. */
bool a733_tinyusb_hid_receive(uint8_t daddr, uint8_t idx, uint8_t *buffer, uint16_t bytes) {
  hidh_interface_t *hid=get_hid_itf(daddr,idx);
  TU_VERIFY(hid && hid->ep_in && buffer && bytes);
  TU_VERIFY(usbh_edpt_claim(daddr,hid->ep_in));
  if(!usbh_edpt_xfer(daddr,hid->ep_in,buffer,bytes)){
    usbh_edpt_release(daddr,hid->ep_in);
    return false;
  }
  hid->input=buffer;
  return true;
}
#endif

bool tuh_hid_receive_report(uint8_t daddr, uint8_t idx) {""")
        s=replace(s,'    TU_LOG3_MEM(epbuf->epin, xferred_bytes, 2);',"""#if SUNSTONE_USB_HOST_GENERIC
    if(p_hid->input){
      // The owner rearms after terminal completion. Failed bytes are not input.
      tuh_hid_report_received_cb(daddr,idx,p_hid->input,
          result==XFER_RESULT_SUCCESS?(uint16_t)xferred_bytes:0);
      return true;
    }
#endif
    TU_LOG3_MEM(epbuf->epin, xferred_bytes, 2);""")
        s=replace(s,'const uint16_t desc_len    = tu_le16toh(xfer->setup->wLength);',
                    'const uint16_t desc_len = xfer->actual_len == tu_le16toh(xfer->setup->wLength) ? (uint16_t)xfer->actual_len : 0;')
        s=replace(s,'desc_itf->bNumEndpoints * sizeof(tusb_desc_endpoint_t));',
          'desc_itf->bNumEndpoints * (sizeof(tusb_desc_endpoint_t) + (tuh_speed_get(daddr)==TUSB_SPEED_SUPER?6:0)));')
        s=replace(s,'    p_desc = tu_desc_next(p_desc);\n  }\n\n  // Assume bNumDescriptors','''    p_desc = tu_desc_next(p_desc);
    if(tuh_speed_get(daddr)==TUSB_SPEED_SUPER){
      TU_ASSERT(desc_itf->bNumEndpoints==1 && p_desc[0]==6 && p_desc[1]==0x30 &&
        p_desc[2]==0 && p_desc[3]==0 && tu_unaligned_read16(p_desc+4)==p_hid->epin_size,0);
      p_desc+=6;
    }
  }

  // Assume bNumDescriptors''')
        return s
    change('class/hid/hid_host.c',hid)
    def host(s):
        s=replace(s,'#define TOTAL_DEVICES   (CFG_TUH_DEVICE_MAX + CFG_TUH_HUB)', '''#if SUNSTONE_USB_HOST_GENERIC
// A hub and a function use the same USB address space.
#define TOTAL_DEVICES CFG_TUH_DEVICE_MAX
#define HUB_INDEX_START 0
extern unsigned a733_tinyusb_slot_count(void);
#else
#define TOTAL_DEVICES (CFG_TUH_DEVICE_MAX + CFG_TUH_HUB)
#define HUB_INDEX_START CFG_TUH_DEVICE_MAX
#endif''')
        s=replace(s,'  return (CFG_TUH_HUB > 0) && (daddr > CFG_TUH_DEVICE_MAX); //-V560', '''#if SUNSTONE_USB_HOST_GENERIC
  const usbh_device_t *dev=get_device(daddr);
  return dev && dev->desc_device.bDeviceClass==TUSB_CLASS_HUB;
#else
  return (CFG_TUH_HUB > 0) && (daddr > CFG_TUH_DEVICE_MAX); //-V560
#endif''')
        s=replace(s,'dev_id - CFG_TUH_DEVICE_MAX', 'dev_id - HUB_INDEX_START')
        s=replace(s,'h_id + 1 + CFG_TUH_DEVICE_MAX', 'h_id + 1 + HUB_INDEX_START')
        s=replace(s,'      TU_ASSERT(new_addr != 0,);', '''      if (!new_addr) {
        is_enum_failed = true;
        break;
      }''')
        s=replace(s,'      new_dev->bus_info = *dev0_bus;',
                    '      new_dev->bus_info = *dev0_bus;\n      new_dev->desc_device.bDeviceClass = desc_device->bDeviceClass;')
        s=replace(s,'  uint8_t start;\n  uint8_t end;\n\n  if ( is_hub ) {', '''#if SUNSTONE_USB_HOST_GENERIC
  const uint8_t start=0;
  const unsigned slots=a733_tinyusb_slot_count();
  const uint8_t end=slots<TOTAL_DEVICES?slots:TOTAL_DEVICES;
#else
  uint8_t start;
  uint8_t end;

  if ( is_hub ) {''')
        s=replace(s,'    end   = start + CFG_TUH_DEVICE_MAX;\n  }', '    end   = start + CFG_TUH_DEVICE_MAX;\n  }\n#endif')
        s=replace(s,'bool tuh_task_event_ready(void) {','''/* Owner-serialized metadata for the native one-shot deadline waiter. */
uint32_t a733_tinyusb_next_timeout_ms(uint32_t now_ms) {
  uint32_t next=UINT32_MAX;
  if (!tuh_inited()) return next;
  if (_usbh_data.call_after.func) {
    int32_t remaining=(int32_t)(_usbh_data.call_after.at_ms-now_ms);
    next=remaining>0?(uint32_t)remaining:0;
  }
  if (_usbh_data.ctrl_xfer_info.stage!=CONTROL_STAGE_IDLE) {
    int32_t remaining=(int32_t)(_usbh_data.ctrl_xfer_info.timeout_at_ms-now_ms);
    uint32_t timeout=remaining>0?(uint32_t)remaining:0;
    if(timeout<next) next=timeout;
  }
  return next;
}
bool tuh_task_event_ready(void) {''')
        s=replace(s,'uint8_t max_packet_size)', 'uint16_t max_packet_size)')
        s=replace(s,'usbh_edpt_control_open(0, 8)', 'usbh_edpt_control_open(0, dev0_bus->speed==TUSB_SPEED_SUPER?512:8)')
        s=replace(s,'usbh_edpt_control_open(new_addr, new_dev->desc_device.bMaxPacketSize0)', 'usbh_edpt_control_open(new_addr, new_dev->bus_info.speed==TUSB_SPEED_SUPER?512:new_dev->desc_device.bMaxPacketSize0)')
        s=replace(s,'desc_device->bMaxPacketSize0 >= 8)', '(dev0_bus->speed==TUSB_SPEED_SUPER?desc_device->bMaxPacketSize0==9:desc_device->bMaxPacketSize0>=8))')
        s=replace(s,'  ENUM_SET_CONFIG,','  ENUM_SS_BOS_HEADER, ENUM_SS_BOS_FULL, ENUM_SS_ISOCH, ENUM_SS_SEL,\n  ENUM_SET_CONFIG,')
        s=replace(s,'static void    process_enumeration(tuh_xfer_t *xfer);','static void    process_enumeration(tuh_xfer_t *xfer);\nextern bool a733_tinyusb_ss_enumerate(uint8_t,unsigned,uint8_t *,tuh_xfer_cb_t,uintptr_t);\nextern bool a733_tinyusb_ss_direct(uint8_t);')
        a='''is_enum_failed = !tuh_descriptor_get_string_langid(daddr, _usbh_epbuf.ctrl, 2,
                                                         process_enumeration, ENUM_GET_STRING_LANGUAGE_ID);'''
        s=replace(s,a,'''if(dev->bus_info.speed==TUSB_SPEED_SUPER)
        is_enum_failed=!a733_tinyusb_ss_enumerate(daddr,0,_usbh_epbuf.ctrl,process_enumeration,ENUM_SS_BOS_HEADER);
      else '''+a)
        s=replace(s,'dev0_bus->speed = (port_status.status.high_speed)  ? TUSB_SPEED_HIGH',
          'dev0_bus->speed = tuh_speed_get(dev0_bus->hub_addr)==TUSB_SPEED_SUPER?TUSB_SPEED_SUPER:(port_status.status.high_speed)  ? TUSB_SPEED_HIGH')
        return replace(s,'    case ENUM_GET_STRING_LANGUAGE_ID: {','''    case ENUM_SS_BOS_HEADER:
      is_enum_failed=!a733_tinyusb_ss_enumerate(daddr,1,_usbh_epbuf.ctrl,process_enumeration,ENUM_SS_BOS_FULL);break;
    case ENUM_SS_BOS_FULL:
      is_enum_failed=!a733_tinyusb_ss_enumerate(daddr,2,_usbh_epbuf.ctrl,process_enumeration,ENUM_SS_ISOCH);break;
    case ENUM_SS_ISOCH:
      if(a733_tinyusb_ss_direct(daddr))
        is_enum_failed=!a733_tinyusb_ss_enumerate(daddr,3,_usbh_epbuf.ctrl,process_enumeration,ENUM_SS_SEL);
      else is_enum_failed=!tuh_descriptor_get_string_langid(daddr,_usbh_epbuf.ctrl,2,process_enumeration,ENUM_GET_STRING_LANGUAGE_ID);
      break;
    case ENUM_SS_SEL:
      is_enum_failed=!tuh_descriptor_get_string_langid(daddr,_usbh_epbuf.ctrl,2,process_enumeration,ENUM_GET_STRING_LANGUAGE_ID);break;
    case ENUM_GET_STRING_LANGUAGE_ID: {''')
    change('host/usbh.c',host)
    for name, patch in (('host/usbh.c', 'stack-usbh.patch'), ('host/usbh.c', 'stack-control.patch'),
                        ('host/usbh.c', 'stack-enumeration.patch'),
                        ('osal/osal_none.h', 'stack-osal-none.patch'), ('class/msc/msc_host.c', 'stack-msc.patch'),
                        ('class/hid/hid_host.c', 'stack-hid.patch')):
        # patch reads its input from a file: the stage holds the one being patched, outside the output tree.
        stage=out.with_name(out.name+'-stage')/name
        stage.parent.mkdir(parents=True,exist_ok=True);stage.write_bytes(files[name])
        overlay=Path(__file__).with_name(patch)
        command=['patch','--silent','--batch','--fuzz=0','--reject-file=-','--output','-',str(stage),str(overlay)]
        files[name]=subprocess.check_output(command)
    for name,data in files.items():
        path=out/name
        if not path.is_file() or path.read_bytes()!=data:
            path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(data)
if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--source',type=Path,required=True);p.add_argument('--output',type=Path,required=True);a=p.parse_args();prepare(a.source,a.output)
