/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_stack_callbacks.h"
#include "sunstone_usb_serial.h"
#include "sunstone_usb_transport.h"
#include "sunstone_usb_service.h"
#include "tusb.h"
#include "usb-host-memory.h"
#include <limits.h>
#include <string.h>
/* identify: 0 none, 1 the serial-number read is due, 2 it is in flight, 3 the identity is published. */
struct native_port { uint8_t address,in,out; bool attached; unsigned identify; uint16_t vid,pid; uint8_t string[128]; struct ss_usb_serial_identity id; };
static uint64_t attachments;
/* One record per device address the host can hold (SS_USB_SERIAL_PORTS): taken from the host's owner memory, the OS's ledger,
 * when the host starts the serial path, not kept static (apps/os/owner-memory.h). Null until then. */
static struct native_port *ports;
static struct sunstone_usb_transport *transport;
static struct { unsigned port; uint64_t token, core_token; const uint8_t *data; size_t bytes; bool deferred; } loan;
static uint64_t sequence;
static bool stopping;
static struct { bool busy; unsigned port; uint64_t sequence; uint64_t token; bool borrowed; } tx;
struct config { bool busy, flow; unsigned step; int result; cdc_line_coding_t line; };
static struct config configs[SS_USB_SERIAL_PORTS];
static unsigned config_port=SS_USB_SERIAL_PORTS;
extern bool sunstone_cdch_rx_start(uint8_t);
static int acquire(void *ctx,unsigned n,uint8_t **p,size_t *size,uint64_t *token) {
 (void)ctx;
 return SS_STACK_LOAD(sunstone_usb_transport_ops.acquire, transport->ops->acquire)(transport,ports[n].address,ports[n].in,p,size,token)==1?0:-1;
}
static void release(void *ctx,unsigned n,uint64_t token) {
 (void)ctx;
 (void)SS_STACK_LOAD(sunstone_usb_transport_ops.release, transport->ops->release)(transport,ports[n].address,ports[n].in,token);
}
static const struct ss_usb_serial_buffer_ops buffer_ops={acquire,release};
int os_usb_serial_native_start(struct sunstone_usb_transport *t) {
 if(!t || !t->ops || !t->ops->acquire || !t->ops->release || !t->ops->submit) return -1;
 if(!ports && !(ports=usb_host_zalloc(SS_USB_SERIAL_PORTS*sizeof(*ports)))) return -1;
 transport=t; return 1;
}
int os_usb_serial_native_depth(unsigned retained) {
 if(stopping || !transport || !ss_usb_serial_set_retained(retained)) return -1;
 for(unsigned n=0;n<SS_USB_SERIAL_PORTS;n++)
  if(ports[n].attached) (void)sunstone_cdch_rx_start((uint8_t)n);
 return 1;
}
bool sunstone_serial_prepare(unsigned n,uint8_t address,uint8_t in,uint8_t out) {
 if(stopping || !transport || n>=SS_USB_SERIAL_PORTS || (tx.busy && tx.port==n) || configs[n].busy || !transport->ops->acquire || !transport->ops->release) return false;
 /* Retired callbacks retain the old address until quiescence and release. */
 SS_STACK_TABLE(ss_usb_serial_buffer_ops.acquire, buffer_ops, acquire);
 SS_STACK_TABLE(ss_usb_serial_buffer_ops.release, buffer_ops, release);
 if(!ss_usb_serial_backend(n,&buffer_ops,NULL)) return false;
 ports[n]=(struct native_port){.address=address,.in=in,.out=out}; return true;
}
/* An attached port is connected for the application once its identity is published: the host task reads the serial
 * number first (os_usb_serial_native_poll), so the application's first control request never meets that read on the
 * device's control pipe. */
void ss_usb_serial_changed(unsigned n,bool attached) {
 ports[n].attached=attached;
 if(attached) { ports[n].identify=1; return; }
 bool any=false; for(unsigned i=0;i<SS_USB_SERIAL_PORTS;i++) any|=ports[i].attached;
 if(ports[n].identify==3 || !any) os_usb_service_serial_identity(NULL);
 ports[n].identify=0;
 if(!any) os_usb_service_disconnected(SS_DEVICE_USB_SERIAL);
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
static void publish(void);
static void identified(unsigned n,bool read) {
 struct native_port *p=&ports[n];
 struct ss_usb_serial_identity id={.attachment=++attachments,.vid=p->vid,.pid=p->pid};
 if(read) utf8_from_string(p->string,sizeof(p->string),id.serial,sizeof(id.serial));
 p->identify=3; p->id=id; os_usb_service_serial_identity(&id); os_usb_service_connected(SS_DEVICE_USB_SERIAL); publish();
}
static void serial_read(tuh_xfer_t *x) {
 unsigned n=(unsigned)x->user_data;
 if(n>=SS_USB_SERIAL_PORTS || !ports[n].attached || ports[n].identify!=2) return;
 /* A device that refuses the read in language 0x0409 keeps an empty serial number. */
 identified(n,x->result==XFER_RESULT_SUCCESS);
}
/* Host task, each pass: read a newly attached port's IDs and serial number. A read refused because the device's
 * control pipe is busy is tried again on a later pass, which that transfer's completion brings. */
void os_usb_serial_native_poll(void) {
 if(stopping || !ports) return;
 for(unsigned n=0;n<SS_USB_SERIAL_PORTS;n++) {
  struct native_port *p=&ports[n]; tusb_desc_device_t d; uint32_t h[5];
  if(ss_usb_serial_waiting_page(n)) (void)sunstone_cdch_rx_start((uint8_t)n);
  /* An identified port's halt record follows the host's: republish the identity when it changes. */
  if(p->attached && p->identify==3 && transport && transport->ops->halts && SS_STACK_LOAD(sunstone_usb_transport_ops.halts, transport->ops->halts)(transport,p->address,h)==1 &&
     (h[0]!=p->id.halts || h[4]!=p->id.clears)) {
   p->id.halts=h[0]; p->id.halt_code=h[1]; p->id.halt_endpoint=h[2]; p->id.halt_state=h[3]; p->id.clears=h[4];
   os_usb_service_serial_identity(&p->id);
  }
  if(!p->attached || p->identify!=1 || !tuh_descriptor_get_device_local(p->address,&d)) continue;
  p->vid=d.idVendor; p->pid=d.idProduct;
  if(!d.iSerialNumber) { identified(n,false); continue; }
  memset(p->string,0,sizeof(p->string)); p->identify=2;
  if(!tuh_descriptor_get_string(p->address,d.iSerialNumber,0x0409,p->string,sizeof(p->string),SS_STACK_BIND(tinyusb_host.control_complete, serial_read),n)) p->identify=1;
 }
}
static void publish(void) {
 if(stopping || !ports || loan.token) return;
 for(unsigned n=0;n<SS_USB_SERIAL_PORTS;n++) {
  struct ss_usb_serial_view v;
  /* Data that arrives before the port is identified waits in the class ring until it connects. */
  if(ports[n].identify!=3 || !ss_usb_serial_peek(n,&v)) continue;
  if(sequence==UINT64_MAX) { ss_usb_serial_rx_release(n,v.token); return; }
  loan.port=n; loan.core_token=v.token; loan.token=++sequence; loan.data=v.data; loan.bytes=v.size; loan.deferred=false;
  struct ss_usb_serial_buffer b={loan.token,sequence,v.data,v.size};
  if(os_usb_service_serial(&b)!=1) {
   ss_usb_serial_rx_release(n,v.token); loan.token=0;
  }
  return;
 }
}
void ss_usb_serial_ready(unsigned n) { (void)n; publish(); }
unsigned os_usb_serial_native_state(void) { return ports ? (ports[0].attached ? 1u : 0u) | (ports[0].identify & 3u) << 1 : 0u; }
void os_usb_serial_native_release(uint64_t token) {
 if(!loan.token || loan.token!=token) return;
 if(tx.busy && tx.borrowed) { loan.deferred=true; return; }
 unsigned n=loan.port;
 ss_usb_serial_rx_release(n,loan.core_token); loan.token=0;
 if(!stopping) { (void)sunstone_cdch_rx_start((uint8_t)n); publish(); }
}
static void write_done(void *ctx,unsigned status,size_t bytes) {
 (void)ctx;
 if(!tx.busy) return;
 if(!tx.borrowed) (void)SS_STACK_LOAD(sunstone_usb_transport_ops.release, transport->ops->release)(transport,ports[tx.port].address,ports[tx.port].out,tx.token);
 uint64_t seq=tx.sequence; tx.busy=false;
 os_usb_service_write_complete(seq,status==0?1:status==3?2:-1,bytes);
 if(loan.deferred) os_usb_serial_native_release(loan.token);
}
int os_usb_serial_native_write(uint64_t seq,const void *data,size_t bytes) {
 if(stopping || !transport || !data || !bytes || bytes>SS_USB_SERIAL_BUFFER) return -1;
 if(tx.busy) return 0;
 for(unsigned n=0;n<SS_USB_SERIAL_PORTS;n++) if(ports[n].attached) {
  if(loan.token && loan.port==n && (uintptr_t)data>=(uintptr_t)loan.data &&
     (uintptr_t)data-(uintptr_t)loan.data<=loan.bytes && bytes<=loan.bytes-((uintptr_t)data-(uintptr_t)loan.data)) {
   tx.busy=true; tx.borrowed=true; tx.port=n; tx.sequence=seq;
   int result=transport->ops->submit_direct?SS_STACK_LOAD(sunstone_usb_transport_ops.submit_direct, transport->ops->submit_direct)(transport,ports[n].address,ports[n].out,(uint8_t *)(uintptr_t)data,bytes,SS_STACK_BIND(sunstone_usb_transport.complete, write_done),NULL):
       SS_STACK_LOAD(sunstone_usb_transport_ops.submit, transport->ops->submit)(transport,ports[n].address,ports[n].out,(uint8_t *)(uintptr_t)data,bytes,SS_STACK_BIND(sunstone_usb_transport.complete, write_done),NULL);
   if(result!=1) { tx.busy=false; return result<0?-1:0; }
   return 1;
  }
  uint8_t *buffer; size_t capacity; uint64_t token;
  if(SS_STACK_LOAD(sunstone_usb_transport_ops.acquire, transport->ops->acquire)(transport,ports[n].address,ports[n].out,&buffer,&capacity,&token)!=1) return -1;
  if(bytes>capacity) { SS_STACK_LOAD(sunstone_usb_transport_ops.release, transport->ops->release)(transport,ports[n].address,ports[n].out,token); return -1; }
  /* Transport owns the NC page. TX staging is one bounded copy from caller memory. */
  memcpy(buffer,data,bytes);
  tx.busy=true; tx.borrowed=false; tx.port=n; tx.sequence=seq; tx.token=token;
  int result=transport->ops->submit_direct?SS_STACK_LOAD(sunstone_usb_transport_ops.submit_direct, transport->ops->submit_direct)(transport,ports[n].address,ports[n].out,buffer,bytes,SS_STACK_BIND(sunstone_usb_transport.complete, write_done),NULL):
      SS_STACK_LOAD(sunstone_usb_transport_ops.submit, transport->ops->submit)(transport,ports[n].address,ports[n].out,buffer,bytes,SS_STACK_BIND(sunstone_usb_transport.complete, write_done),NULL);
  if(result!=1) {
   tx.busy=false; SS_STACK_LOAD(sunstone_usb_transport_ops.release, transport->ops->release)(transport,ports[n].address,ports[n].out,token); return result<0?-1:0;
  }
  return 1;
 }
 return -1;
}
void tuh_cdc_mount_cb(uint8_t idx) { (void)idx; }
void tuh_cdc_umount_cb(uint8_t idx) { (void)idx; }
extern bool sunstone_cdch_flow(uint8_t,bool,tuh_xfer_cb_t,uintptr_t);
static void configured(tuh_xfer_t *x) {
 unsigned n=(unsigned)x->user_data; if(n>=SS_USB_SERIAL_PORTS || !configs[n].busy) return;
 struct config *c=&configs[n];
 if(x->result!=XFER_RESULT_SUCCESS || !ports[n].attached) {
  /* A request cancelled for the application's timeout ends through TinyUSB's abort, one that passed TinyUSB's own
   * control timeout as TIMEOUT: both are cancels, not failures of the port. */
  c->busy=false; c->result=(x->result==XFER_RESULT_ABORTED||x->result==XFER_RESULT_TIMEOUT) && ports[n].attached ? 2 : -1;
  return;
 }
 bool ok;
 if(c->step++==0) ok=tuh_cdc_set_control_line_state((uint8_t)n,3,SS_STACK_BIND(tinyusb_cdc.user_complete, configured),n);
 else if(c->step==2) {
  /* The ACM completion can be immediate. The step already advanced
   * to 2, so a reentered configured() cannot start another flow call. */
  SS_STACK_BOUND_CALLS(configured, sunstone_cdch_flow, 1);
  ok=sunstone_cdch_flow((uint8_t)n,c->flow,SS_STACK_BIND(tinyusb_cdc.flow_complete, configured),n);
 } else { c->busy=false; c->result=1; return; }
 if(!ok) { c->busy=false; c->result=-1; }
}
int os_usb_serial_native_config(unsigned n,uint32_t baud,unsigned bits,unsigned parity,unsigned stop,bool flow) {
 if(stopping || n>=SS_USB_SERIAL_PORTS || !ports[n].attached || configs[n].busy || !baud || bits<5 || bits>8 || parity>4 || stop>2) return -1;
 struct config *c=&configs[n];
 *c=(struct config){.busy=true,.flow=flow,.line={baud,(uint8_t)stop,(uint8_t)parity,(uint8_t)bits}};
 if(!tuh_cdc_set_line_coding((uint8_t)n,&c->line,SS_STACK_BIND(tinyusb_cdc.user_complete, configured),n)) { c->busy=false; c->result=-1; return -1; }
 return 1;
}
/* SET_CONTROL_LINE_STATE alone: the configured() chain then completes after this one transfer. */
int os_usb_serial_native_control(unsigned lines) {
 if(stopping || !transport || lines>3) return -1;
 for(unsigned n=0;n<SS_USB_SERIAL_PORTS;n++) if(ports[n].attached && ports[n].identify==3) {
  struct config *c=&configs[n]; if(c->busy) return -1;
  config_port=n; *c=(struct config){.busy=true,.step=3};
  if(!tuh_cdc_set_control_line_state((uint8_t)n,(uint16_t)lines,SS_STACK_BIND(tinyusb_cdc.user_complete, configured),n)) { c->busy=false; c->result=-1; return -1; }
  return 1;
 }
 return -1;
}
void os_usb_serial_native_cancel(unsigned config) {
 if(stopping || !transport || !transport->ops->cancel) return;
 if(!config && tx.busy) (void)SS_STACK_LOAD(sunstone_usb_transport_ops.cancel, transport->ops->cancel)(transport,ports[tx.port].address,ports[tx.port].out);
 if(config && config_port<SS_USB_SERIAL_PORTS && configs[config_port].busy)
  (void)SS_STACK_LOAD(sunstone_usb_transport_ops.cancel, transport->ops->cancel)(transport,ports[config_port].address,0);
}
int os_usb_serial_native_config_result(unsigned n) {
 if(n>=SS_USB_SERIAL_PORTS) return -1;
 return configs[n].busy?0:configs[n].result;
}

int os_usb_serial_native_configure(const struct ss_usb_serial_line *line) {
 if(!line || !transport) return -1;
 for(unsigned n=0;n<SS_USB_SERIAL_PORTS;n++) if(ports[n].attached) {
  config_port=n;
  return os_usb_serial_native_config(n,line->baud,line->bits,line->parity,line->stop,line->rtscts!=0);
 }
 return -1;
}
int os_usb_serial_native_configured(void) { return os_usb_serial_native_config_result(config_port); }

extern void sunstone_cdch_control_quiesced(uint8_t);
void os_usb_serial_native_quiesced(unsigned n) {
 if(!ports || n>=SS_USB_SERIAL_PORTS || ports[n].attached) return;
 if(tx.busy && tx.port==n) write_done(NULL,2,0);
 configs[n].busy=false; configs[n].result=-1;
 sunstone_cdch_control_quiesced((uint8_t)n); ss_usb_serial_quiesced(n);
}
void os_usb_serial_native_quiesce(uint8_t address) {
 if(!ports) return;
 for(unsigned n=0;n<SS_USB_SERIAL_PORTS;n++) if(ports[n].address==address) os_usb_serial_native_quiesced(n);
}
/* Original host task, only after the controller halt proof. Detaching the
 * software class and completing canceled OUT work permits ordinary token
 * release, while stopping prevents that release from refilling RX. */
void os_usb_serial_native_stopped(void) {
 if(stopping || !transport) return;
 stopping=true;
 for(unsigned n=0;n<SS_USB_SERIAL_PORTS;n++) {
  if(ports[n].attached) ss_usb_serial_detach(n);
  os_usb_serial_native_quiesced(n);
 }
}
