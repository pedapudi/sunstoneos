/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_usb_serial.h"
#include "sunstone_usb_transport.h"
#include "sunstone_usb_service.h"
#include "tusb.h"
#include "usb-host-memory.h"
#include <limits.h>
#include <string.h>
struct config { bool busy, flow; unsigned step; int result; cdc_line_coding_t line; };
struct native_port {
 /* identify: 0 none, 1 serial-number read due, 2 in flight, 3 published. */
 uint8_t address,in,out; bool attached,draining; unsigned identify; uint16_t vid,pid; uint8_t string[128];
 struct config config;
 struct ss_usb_serial_view view;
 uint64_t loan,write_sequence,out_token;
 bool borrowed;
};
static uint64_t attachments,sequence;
static unsigned port_count;
struct serial_storage {
 struct native_port ports[SS_USB_SERIAL_PORTS];
 struct os_usb_serial_port service[SS_USB_SERIAL_PORTS];
};
static struct native_port *ports;
static const struct os_usb_serial_port *service;
static struct sunstone_usb_transport *transport;
static bool stopping;
extern bool sunstone_cdch_rx_start(uint8_t);
static int acquire(void *ctx,unsigned n,uint8_t **p,size_t *size,uint64_t *token) {
 (void)ctx;
 return transport->ops->acquire(transport,ports[n].address,ports[n].in,p,size,token)==1?0:-1;
}
static void release(void *ctx,unsigned n,uint64_t token) {
 (void)ctx;
 (void)transport->ops->release(transport,ports[n].address,ports[n].in,token);
}
static const struct ss_usb_serial_buffer_ops buffer_ops={acquire,release};
int os_usb_serial_native_start(struct sunstone_usb_transport *t) {
 if(stopping || !t || !t->ops || !t->ops->acquire || !t->ops->release || !t->ops->submit || !t->ops->control_ready) return -1;
 if(!ports) {
  struct serial_storage *storage=usb_host_zalloc(sizeof(*storage));
  if(!storage) return -1;
  ports=storage->ports; service=storage->service;
  os_usb_service_serial_ports(storage->service);
 }
 transport=t; return 1;
}
int os_usb_serial_native_depth(unsigned retained) {
 if(stopping || !transport || !ss_usb_serial_set_retained(retained)) return -1;
 for(unsigned n=0;n<SS_USB_SERIAL_PORTS;n++)
  if(ports[n].attached) (void)sunstone_cdch_rx_start((uint8_t)n);
 return 1;
}
bool sunstone_serial_prepare(unsigned n,uint8_t address,uint8_t in,uint8_t out) {
 if(!address || address>127 || stopping || !transport || n>=SS_USB_SERIAL_PORTS || ports[n].draining || ports[n].write_sequence || ports[n].config.busy) return false;
 /* Retired callbacks retain the old address until quiescence and release. */
 if(!ss_usb_serial_backend(n,&buffer_ops,NULL)) return false;
 if(port_count<=n) port_count=n+1;
 /* Quiescence can rebind the index before the owner polls the old control result. */
 ports[n]=(struct native_port){.address=address,.in=in,.out=out,.config.result=-1}; return true;
}
/* An attached port is connected for the application once its identity is published: the host task reads the serial
 * number first (os_usb_serial_native_poll), so the application's first control request never meets that read on the
 * device's control pipe. */
void ss_usb_serial_changed(unsigned n,bool attached) {
 ports[n].attached=attached;
 if(attached) { ports[n].identify=1; return; }
 ports[n].draining=true;
 if(ports[n].identify!=3) { ports[n].identify=0; return; }
 ports[n].identify=0;
 os_usb_service_serial_identity(n,NULL);
 for(unsigned i=0;i<port_count;i++) if(ports[i].identify==3) return;
 os_usb_service_disconnected(OS_USB_SERIAL);
}
/* A USB string descriptor (UTF-16LE after its two-byte header) as UTF-8 in out[size], cut on a character boundary.
 * Surrogate pairs combine; an unpaired surrogate becomes U+FFFD. */
static void utf8_from_string(const uint8_t *d,size_t bytes,char *out,size_t size) {
 size_t o=0; out[0]=0;
 if(bytes<2 || d[1]!=TUSB_DESC_STRING) return;
 size_t length=d[0]<bytes?d[0]:bytes;
 for(size_t i=2;i+1<length;i+=2) {
  uint32_t c=(uint32_t)d[i]|(uint32_t)d[i+1]<<8;
  if(c>=0xd800 && c<0xdc00 && i+3<length) {
   uint32_t low=(uint32_t)d[i+2]|(uint32_t)d[i+3]<<8;
   if(low>=0xdc00 && low<0xe000) { c=0x10000+((c-0xd800)<<10)+(low-0xdc00); i+=2; } else c=0xfffd;
  } else if(c>=0xd800 && c<0xe000) c=0xfffd;
  uint8_t u[4]; size_t k;
  if(c<0x80) { u[0]=(uint8_t)c; k=1; }
  else if(c<0x800) { u[0]=(uint8_t)(0xc0|c>>6); u[1]=(uint8_t)(0x80|(c&63)); k=2; }
  else if(c<0x10000) { u[0]=(uint8_t)(0xe0|c>>12); u[1]=(uint8_t)(0x80|(c>>6&63)); u[2]=(uint8_t)(0x80|(c&63)); k=3; }
  else { u[0]=(uint8_t)(0xf0|c>>18); u[1]=(uint8_t)(0x80|(c>>12&63)); u[2]=(uint8_t)(0x80|(c>>6&63)); u[3]=(uint8_t)(0x80|(c&63)); k=4; }
  if(o+k>=size) break;
  memcpy(out+o,u,k); o+=k; out[o]=0;
 }
}
static void publish(unsigned n);
static void identified(unsigned n,bool read) {
 struct native_port *p=&ports[n];
 tuh_itf_info_t itf;
 if(attachments==UINT64_MAX || !tuh_cdc_itf_get_info((uint8_t)n,&itf) || itf.daddr!=p->address) return;
 struct ss_usb_serial_identity id={.vid=p->vid,.pid=p->pid,.interface_number=itf.desc.bInterfaceNumber};
 /* TinyUSB stores a parent link per device. Keep only the physical hub ports. */
 uint8_t address=p->address;
 for(unsigned depth=0;;depth++) {
  tuh_bus_info_t bus;
  if(!tuh_bus_info_get(address,&bus)) return;
  if(!bus.hub_addr) break;
  if(depth>=sizeof(id.hub_ports) || !bus.hub_port) return;
  memmove(id.hub_ports+1,id.hub_ports,depth);
  id.hub_ports[0]=bus.hub_port; address=bus.hub_addr;
 }
 id.attachment=++attachments;
 if(read) utf8_from_string(p->string,sizeof(p->string),id.serial,sizeof(id.serial));
 p->identify=3; os_usb_service_serial_identity(n,&id); os_usb_service_connected(OS_USB_SERIAL); publish(n);
}
static void serial_read(tuh_xfer_t *x) {
 unsigned n=(unsigned)x->user_data;
 if(n>=SS_USB_SERIAL_PORTS || !ports[n].attached || ports[n].identify!=2) return;
 /* A long descriptor can fill the request. A shorter reply must cover
  * bLength so the decoder never borrows bytes from outside the transfer. */
 const size_t bytes=x->actual_len;
 const uint8_t *d=ports[n].string;
 identified(n,x->result==XFER_RESULT_SUCCESS && bytes>=2 && !(d[0]&1) &&
              (bytes==sizeof(ports[n].string) || bytes>=d[0]));
}
/* Host task, each pass: read a newly attached port's IDs and serial number. A read refused because the device's
 * control pipe is busy is tried again on a later pass, which that transfer's completion brings. */
void os_usb_serial_native_poll(void) {
 if(stopping || !ports) return;
 for(unsigned n=0;n<port_count;n++) {
  struct native_port *p=&ports[n]; tusb_desc_device_t d; uint32_t h[5];
  if(ss_usb_serial_waiting_page(n)) (void)sunstone_cdch_rx_start((uint8_t)n);
  /* An identified port's halt record follows the host's: republish the identity when it changes. */
  if(p->attached && p->identify==3 && transport && transport->ops->halts && transport->ops->halts(transport,p->address,h)==1 &&
     (h[0]!=service[n].id.halts || h[4]!=service[n].id.clears)) {
   struct ss_usb_serial_identity id=service[n].id;
   id.halts=h[0]; id.halt_code=h[1]; id.halt_endpoint=h[2]; id.halt_state=h[3]; id.clears=h[4];
   os_usb_service_serial_identity(n,&id);
  }
  if(!p->attached || p->identify!=1 || !tuh_descriptor_get_device_local(p->address,&d)) continue;
  p->vid=d.idVendor; p->pid=d.idProduct;
  if(!d.iSerialNumber) { identified(n,false); continue; }
  if(!transport->ops->control_ready(transport,p->address)) continue;
  p->identify=2;
  if(!tuh_descriptor_get_string(p->address,d.iSerialNumber,0x0409,p->string,sizeof(p->string),serial_read,n)) p->identify=1;
 }
}
static void publish(unsigned n) {
 struct native_port *p=&ports[n];
 /* The class keeps data queued behind this port's oldest lease. */
 if(stopping || p->identify!=3 || p->loan || p->borrowed || sequence==UINT64_MAX || !ss_usb_serial_peek(n,&p->view)) return;
 p->loan=++sequence;
 struct ss_usb_serial_buffer b={p->loan,sequence,p->view.data,p->view.size,service[n].id.attachment};
 if(os_usb_service_serial(&b)!=1) {
  ss_usb_serial_rx_release(n,p->view.token); p->loan=0;
 }
}
void ss_usb_serial_ready(unsigned n) { publish(n); }
unsigned os_usb_serial_native_state(void) { return ports ? (ports[0].attached ? 1u : 0u) | (ports[0].identify & 3u) << 1 : 0u; }
static void release_view(unsigned n) {
 ss_usb_serial_rx_release(n,ports[n].view.token);
 if(!stopping) { (void)sunstone_cdch_rx_start((uint8_t)n); publish(n); }
}
void os_usb_serial_native_release(uint64_t token) {
 if(!token) return;
 for(unsigned n=0;n<port_count;n++) if(ports[n].loan==token) {
  ports[n].loan=0;
  /* An echo and its reader share a class lease. The last user releases it. */
  if(!ports[n].borrowed) release_view(n);
  return;
 }
}
static void write_done(void *ctx,unsigned status,size_t bytes) {
 struct native_port *p=ctx;
 if(!p->write_sequence) return;
 const unsigned n=(unsigned)(p-ports);
 uint64_t seq=p->write_sequence; p->write_sequence=0;
 if(p->borrowed) {
  p->borrowed=false;
  if(!p->loan) release_view(n);
 } else (void)transport->ops->release(transport,p->address,p->out,p->out_token);
 os_usb_service_write_complete(n,seq,status==0?1:status==3?2:-1,bytes);
}
int os_usb_serial_native_write(unsigned n,uint64_t seq,const void *data,size_t bytes) {
 if(stopping || !transport || !seq || !data || !bytes || bytes>SS_USB_SERIAL_BUFFER || n>=port_count || !ports[n].attached) return -1;
 struct native_port *p=&ports[n];
 if(p->write_sequence) return 0;
 const uintptr_t offset=(uintptr_t)data-(uintptr_t)p->view.data;
 p->borrowed=p->loan && offset<=p->view.size && bytes<=p->view.size-offset;
 uint8_t *buffer=(uint8_t *)(uintptr_t)data;
 size_t capacity;
 if(!p->borrowed) {
  if(transport->ops->acquire(transport,p->address,p->out,&buffer,&capacity,&p->out_token)!=1) return -1;
  if(bytes>capacity) { transport->ops->release(transport,p->address,p->out,p->out_token); return -1; }
  memcpy(buffer,data,bytes);
 }
 p->write_sequence=seq;
 int result=(transport->ops->submit_direct?transport->ops->submit_direct:transport->ops->submit)
     (transport,p->address,p->out,buffer,bytes,write_done,p);
 if(result==1) return 1;
 p->write_sequence=0;
 if(!p->borrowed) transport->ops->release(transport,p->address,p->out,p->out_token);
 p->borrowed=false;
 return result<0?-1:0;
}
void tuh_cdc_mount_cb(uint8_t idx) { (void)idx; }
void tuh_cdc_umount_cb(uint8_t idx) { (void)idx; }
extern bool sunstone_cdch_flow(uint8_t,bool,tuh_xfer_cb_t,uintptr_t);
static void configured(tuh_xfer_t *x) {
 unsigned n=(unsigned)x->user_data; if(n>=SS_USB_SERIAL_PORTS || !ports[n].config.busy) return;
 struct config *c=&ports[n].config;
 if(x->result!=XFER_RESULT_SUCCESS || !ports[n].attached) {
  /* A request cancelled for the application's timeout ends through TinyUSB's abort, one that passed TinyUSB's own
   * control timeout as TIMEOUT: both are cancels, not failures of the port. */
  c->busy=false; c->result=(x->result==XFER_RESULT_ABORTED||x->result==XFER_RESULT_TIMEOUT) && ports[n].attached ? 2 : -1;
  return;
 }
 bool ok;
 if(c->step++==0) ok=tuh_cdc_set_control_line_state((uint8_t)n,3,configured,n);
 else if(c->step==2) {
  /* The ACM completion can be immediate. The step already advanced
   * to 2, so a reentered configured() cannot start another flow call. */
  ok=sunstone_cdch_flow((uint8_t)n,c->flow,configured,n);
 } else { c->busy=false; c->result=1; return; }
 if(!ok) { c->busy=false; c->result=-1; }
}
int os_usb_serial_native_configure(unsigned n,const struct ss_usb_serial_line *line) {
 if(stopping || n>=port_count || !ports[n].attached || ports[n].config.busy || !line || !line->baud ||
    line->bits<5 || line->bits>8 || line->parity>4 || line->stop>2) return -1;
 if(!transport->ops->control_ready(transport,ports[n].address)) return 0;
 struct config *c=&ports[n].config;
 *c=(struct config){.busy=true,.flow=line->rtscts!=0,.line={line->baud,line->stop,line->parity,line->bits}};
 if(!tuh_cdc_set_line_coding((uint8_t)n,&c->line,configured,n)) { c->busy=false; c->result=-1; return -1; }
 return 1;
}
/* SET_CONTROL_LINE_STATE alone: the configured() chain then completes after this one transfer. */
int os_usb_serial_native_control(unsigned n,unsigned lines) {
 if(stopping || !transport || lines>3) return -1;
 if(n>=port_count || !ports[n].attached || ports[n].config.busy) return -1;
 if(!transport->ops->control_ready(transport,ports[n].address)) return 0;
 struct config *c=&ports[n].config;
 *c=(struct config){.busy=true,.step=3};
 if(!tuh_cdc_set_control_line_state((uint8_t)n,(uint16_t)lines,configured,n)) { c->busy=false; c->result=-1; return -1; }
 return 1;
}
void os_usb_serial_native_cancel(unsigned n,unsigned config) {
 if(stopping || !transport || !transport->ops->cancel || n>=port_count) return;
 struct native_port *p=&ports[n];
 if(config?p->config.busy:p->write_sequence!=0)
  (void)transport->ops->cancel(transport,p->address,config?0:p->out,config?&p->config.busy:NULL);
}
int os_usb_serial_native_configured(unsigned n) {
 if(n>=port_count) return -1;
 return ports[n].config.busy?0:ports[n].config.result;
}

extern void sunstone_cdch_control_quiesced(uint8_t);
static void quiesced(unsigned n) {
 if(ports[n].write_sequence) write_done(&ports[n],2,0);
 ports[n].config.busy=false; ports[n].config.result=-1;
 sunstone_cdch_control_quiesced((uint8_t)n); ss_usb_serial_quiesced(n);
 ports[n].draining=false;
 if(!stopping) (void)sunstone_cdch_rx_start((uint8_t)n);
}
void os_usb_serial_native_quiesce(const bool live[128]) {
 for(unsigned n=0;n<port_count;n++) if(ports[n].draining && !live[ports[n].address]) quiesced(n);
}
/* Original host task, only after the controller halt proof. Detaching the
 * software class and completing canceled OUT work permits ordinary token
 * release, while stopping prevents that release from refilling RX. */
void os_usb_serial_native_stopped(void) {
 if(stopping || !transport) return;
 stopping=true;
 for(unsigned n=0;n<port_count;n++) {
  if(ports[n].attached) ss_usb_serial_detach(n);
  quiesced(n);
 }
}
