/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_usb_serial.h"
#include "sunstone_usb_transport.h"
#include "sunstone_usb_service.h"
#include "tusb.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
extern bool sunstone_serial_prepare(unsigned,uint8_t,uint8_t,uint8_t);
enum { PAGES=8, RETAINED=6 };
static _Alignas(64) uint8_t pages[PAGES][4096];
static bool used[PAGES],shared_pool_busy; static unsigned releases, writes, connected, disconnected,refills;
static sunstone_usb_complete completion; static void *completion_ctx;
static unsigned target,submitted_to,cancelled;
static uint8_t *submitted; static struct ss_usb_serial_buffer published;
static int acquire(struct sunstone_usb_transport *t,uint8_t a,uint8_t e,uint8_t **p,size_t *c,uint64_t *token) {
 (void)t;(void)a;(void)e; if(shared_pool_busy)return 0;
 for(unsigned i=0;i<PAGES;i++) if(!used[i]) { used[i]=true; *p=pages[i]; *c=4096; *token=i+1; return 1; } return 0;
}
static int release(struct sunstone_usb_transport *t,uint8_t a,uint8_t e,uint64_t token) {
 (void)t;(void)a;(void)e; assert(token && token<=PAGES && used[token-1]); used[token-1]=false; releases++; return 1;
}
static int submit(struct sunstone_usb_transport *t,uint8_t a,uint8_t e,uint8_t *p,size_t c,sunstone_usb_complete cb,void *ctx) {
 (void)t;assert(e==2&&c);submitted_to=a;submitted=p; completion=cb; completion_ctx=ctx; return 1;
}
bool sunstone_cdch_rx_start(uint8_t n) { (void)n; ++refills;return true; }
void sunstone_cdch_control_quiesced(uint8_t n) { (void)n; }
bool sunstone_cdch_flow(uint8_t n,bool enabled,tuh_xfer_cb_t cb,uintptr_t u) { (void)n;(void)enabled;(void)cb;(void)u; return false; }
bool tuh_cdc_set_line_coding(uint8_t n,const cdc_line_coding_t *l,tuh_xfer_cb_t cb,uintptr_t u) { (void)n;(void)l;(void)cb;(void)u; return false; }
/* The ESP32-S3 USB-Serial/JTAG's device facts (entry 1796803878482733172-7472131e): 303a:1001, iSerialNumber 3. */
static unsigned serial_index=3,control_busy,string_calls,identities;
static uint16_t lines_sent=0xffff; static tuh_xfer_cb_t pending_cb; static uintptr_t pending_user; static uint8_t *string_buffer;
static struct ss_usb_serial_identity published_identity;
static bool control_ready(struct sunstone_usb_transport *t,uint8_t a) { (void)t;(void)a;return pending_cb==NULL; }
bool tuh_descriptor_get_device_local(uint8_t a,tusb_desc_device_t *d) {
 assert(a>=1&&a<=4); memset(d,0,sizeof(*d)); d->idVendor=0x303a; d->idProduct=0x1001; d->iSerialNumber=(uint8_t)serial_index; return true;
}
bool tuh_descriptor_get_string(uint8_t a,uint8_t index,uint16_t language,void *buffer,uint16_t len,tuh_xfer_cb_t cb,uintptr_t u) {
 assert(a==1 && index==serial_index && language==0x0409 && len>=64); ++string_calls;
 if(control_busy) return false;
 string_buffer=buffer; pending_cb=cb; pending_user=u; return true;
}
bool tuh_cdc_set_control_line_state(uint8_t n,uint16_t l,tuh_xfer_cb_t cb,uintptr_t u) {
 assert(n==target); if(control_busy) return false; lines_sent=l; pending_cb=cb; pending_user=u; return true;
}
static void complete(xfer_result_t result,unsigned bytes) {
 tuh_xfer_t x={.result=result,.actual_len=bytes,.user_data=pending_user}; tuh_xfer_cb_t cb=pending_cb; pending_cb=NULL; cb(&x);
}
static struct os_usb_serial_port *service;
void os_usb_service_serial_ports(struct os_usb_serial_port *ports) {
 assert(ports&&!service);
 for(unsigned n=0;n<SS_USB_SERIAL_PORTS;n++)assert(!ports[n].id.attachment);
 service=ports;
}
void os_usb_service_serial_identity(unsigned n,const struct ss_usb_serial_identity *v) {
 ++identities; service[n].id=v?*v:(struct ss_usb_serial_identity){0};
 if(!n)published_identity=service[n].id;
}
bool tuh_cdc_itf_get_info(uint8_t n,tuh_itf_info_t *itf) {
 *itf=(tuh_itf_info_t){.daddr=(uint8_t)(n+1),.desc.bInterfaceNumber=2};return true;
}
bool tuh_bus_info_get(uint8_t a,tuh_bus_info_t *bus) {
 *bus=(tuh_bus_info_t){0};
 if(a<=4){bus->hub_addr=5;bus->hub_port=(uint8_t)(5-a);}
 if(a==5){bus->hub_addr=6;bus->hub_port=3;}
 return true;
}
static int cancel(struct sunstone_usb_transport *t,uint8_t a,uint8_t e,const bool *busy) {
 assert(!busy);
 (void)t;assert(e==2);cancelled=a;return 1;
}
void os_usb_service_connected(unsigned d) { assert(d==OS_USB_SERIAL); connected++; }
void os_usb_service_disconnected(unsigned d) { assert(d==OS_USB_SERIAL); disconnected++; }
int os_usb_service_serial(const struct ss_usb_serial_buffer *b) {
 for(unsigned n=0;n<4;n++)if(service[n].id.attachment==b->attachment){
  if(!n)published=*b;
  service[n].value=*b;return 1;
 }
 return -1;
}
void os_usb_service_write_complete(unsigned n,uint64_t seq,int result,size_t actual) {
 assert(n==(seq<9?0:seq-9));
 assert((seq==7 && result==1 && actual==62)||(seq==8 && result==-1 && actual==0)||
        (seq>=9&&seq<=12&&result==(seq==11?2:1)&&actual==(seq==11?0:1))); writes++;
}
/* Identity, then control lines, on the first attachment: the port connects only after its serial number is read; a read
 * refused for a busy control pipe is tried again; UTF-16 becomes UTF-8; SET_CONTROL_LINE_STATE carries the lines alone. */
static void identity_and_lines(void) {
 assert(connected==0 && identities==0);
 control_busy=1; os_usb_serial_native_poll(); assert(string_calls==1 && connected==0 && !pending_cb);
 control_busy=0; os_usb_serial_native_poll(); assert(string_calls==2 && connected==0 && pending_cb);
 os_usb_serial_native_poll(); assert(string_calls==2); /* In flight: no second read. */
 static const uint8_t s[]={22,TUSB_DESC_STRING,'F',0,'4',0,':',0,'1',0,'2',0,0xe9,0,0x3d,0xd8,0x00,0xde,'x',0,0x00,0xdc};
 memcpy(string_buffer,s,sizeof(s)); complete(XFER_RESULT_SUCCESS,sizeof(s));
 assert(connected==1 && published_identity.attachment==1 && published_identity.vid==0x303a && published_identity.pid==0x1001);
 /* U+00E9, U+1F600 from its surrogate pair, then an unpaired low surrogate as U+FFFD. */
 assert(!strcmp(published_identity.serial,"F4:12\xc3\xa9\xf0\x9f\x98\x80x\xef\xbf\xbd"));
 assert(os_usb_serial_native_control(target,4)==-1);
 assert(os_usb_serial_native_control(target,SS_USB_SERIAL_RTS)==1 && lines_sent==2 && os_usb_serial_native_configured(target)==0);
 assert(os_usb_serial_native_control(target,SS_USB_SERIAL_DTR)==-1); /* One request at a time. */
 complete(XFER_RESULT_SUCCESS,0); assert(os_usb_serial_native_configured(target)==1);
 assert(os_usb_serial_native_control(target,0)==1 && lines_sent==0); complete(XFER_RESULT_STALLED,0);
 assert(os_usb_serial_native_configured(target)==-1);
}
static void receive(unsigned n,uint8_t mark) {
 uint64_t cookie;size_t bytes;
 uint8_t *p=ss_usb_serial_rx_buffer(n,&cookie,&bytes);assert(p);
 p[0]=mark;assert(ss_usb_serial_rx_complete(n,cookie,1,true));
}
static void four_ports(void) {
 const unsigned order[]={2,3,1};
 for(unsigned i=0;i<3;i++){
  const unsigned n=order[i];
  assert(sunstone_serial_prepare(n,(uint8_t)(n+1),0x81,2)&&ss_usb_serial_attach(n,1,64,false));
  os_usb_serial_native_poll();
  assert(service[n].id.attachment==3+i&&service[n].id.interface_number==2&&!service[n].id.serial[0]);
  assert(service[n].id.hub_ports[0]==3&&service[n].id.hub_ports[1]==4-n&&!service[n].id.hub_ports[2]);
 }
 receive(0,10);receive(0,20);
 for(unsigned n=1;n<4;n++)receive(n,(uint8_t)(10+n));
 sunstone_usb_complete delayed=NULL;void *delayed_ctx=NULL;
 for(unsigned n=0;n<4;n++){
  struct ss_usb_serial_buffer b=service[n].value;
  assert(b.attachment==service[n].id.attachment&&b.data[0]==10+n);
  target=n;
  assert(os_usb_serial_native_control(n,1)==1);
  if(!n)assert(os_usb_serial_native_control(1,2)==0&&pending_user==0);
  complete(XFER_RESULT_SUCCESS,0);
  assert(os_usb_serial_native_write(n,9+n,b.data,1)==1&&submitted_to==n+1&&submitted==b.data);
  os_usb_serial_native_release(b.token);
  if(n==0){
   delayed=completion;delayed_ctx=completion_ctx;
  }else if(n==2){
   os_usb_serial_native_cancel(n,0);assert(cancelled==3);
   completion(completion_ctx,3,0);
  }else completion(completion_ctx,0,1);
 }
 assert(published.data[0]==10);
 delayed(delayed_ctx,0,1);
 assert(published.attachment==service[0].id.attachment&&published.data[0]==20);
 os_usb_serial_native_release(published.token);
 target=0;
 /* Two departing ports have active DMA. Only address 2 has completed Disable Slot. */
 uint64_t cookie;size_t cap;
 assert(ss_usb_serial_rx_buffer(1,&cookie,&cap)&&ss_usb_serial_rx_buffer(2,&cookie,&cap));
 unsigned before=releases;
 for(unsigned n=1;n<4;n++)ss_usb_serial_detach(n);
 os_usb_serial_native_quiesce((bool[128]){[1]=true,[3]=true});
 assert(releases==before+1&&!sunstone_serial_prepare(2,3,0x81,2));
 os_usb_serial_native_quiesce((bool[128]){[1]=true});
 assert(releases==before+2);
 assert(disconnected==1&&service[0].id.attachment==2);
}
int main(void) {
 const struct sunstone_usb_transport_ops ops={.acquire=acquire,.release=release,.submit=submit,.cancel=cancel,.control_ready=control_ready};
 struct sunstone_usb_transport t={.ops=&ops,.generation=1};
 assert(os_usb_serial_native_start(&t)==1&&service);
 assert(os_usb_serial_native_start(&t)==1); /* The same owner keeps the catalog. */
 assert(!sunstone_serial_prepare(0,128,0x81,2));
 assert(sunstone_serial_prepare(0,1,0x81,2));
 assert(ss_usb_serial_attach(0,1,64,true)); identity_and_lines();
 uint64_t cookie; size_t cap; uint8_t *p=ss_usb_serial_rx_buffer(0,&cookie,&cap); assert(p==pages[0]);
 /* The declaration arrives with a transfer in flight. Its cookie survives
  * growth, and the descriptor-derived endpoint resumes using the same page. */
 assert(os_usb_serial_native_depth(A733_XHCI_ISOCH_BUFFERS)==-1);
 assert(os_usb_serial_native_depth(RETAINED)==1);
 memset(p,0xa5,64); assert(ss_usb_serial_rx_complete(0,cookie,64,true));
 assert(published.data==p+2 && published.bytes==62);
 assert(os_usb_serial_native_write(target,7,published.data,published.bytes)==1); assert(submitted==p+2);
 os_usb_serial_native_release(published.token); assert(releases==0); /* OUT still owns this loan. */
 completion(completion_ctx,0,62); assert(writes==1 && releases==1);
 /* Keep one application view while every other slot completes in order. */
 for(unsigned i=0;i<=RETAINED;++i){
  p=ss_usb_serial_rx_buffer(0,&cookie,&cap);assert(p);
  p[2]=(uint8_t)i;assert(ss_usb_serial_rx_complete(0,cookie,64,true));
 }
 assert(!ss_usb_serial_rx_buffer(0,&cookie,&cap));
 for(unsigned i=0;i<=RETAINED;++i){
  assert(published.data[0]==i&&published.bytes==62);
  os_usb_serial_native_release(published.token);
 }
 const unsigned prior=RETAINED+2;
 assert(releases==prior);
 /* Other endpoints may hold every shared page while this port has room. */
 shared_pool_busy=true;
 assert(!ss_usb_serial_rx_buffer(0,&cookie,&cap)&&ss_usb_serial_waiting_page(0));
 shared_pool_busy=false;
 const unsigned prior_refills=refills;
 os_usb_serial_native_poll();
 assert(refills==prior_refills+1);
 uint64_t old=published.token;
 p=ss_usb_serial_rx_buffer(0,&cookie,&cap); assert(p&&!ss_usb_serial_waiting_page(0));
 ss_usb_serial_detach(0); assert(disconnected==1 && releases==prior && !published_identity.attachment);
 assert(!sunstone_serial_prepare(0,1,0x81,2));
 os_usb_serial_native_quiesce((bool[128]){0}); assert(releases==prior+1);
 assert(sunstone_serial_prepare(0,1,0x81,2)); assert(ss_usb_serial_attach(0,2,64,false));
 /* A short reply leaves only the low byte of a UTF-16 code unit. The new
  * attachment remains usable, but its serial number must not become "A". */
 os_usb_serial_native_poll();
 const uint8_t short_string[]={4,TUSB_DESC_STRING,0x41};
 memcpy(string_buffer,short_string,sizeof(short_string));
 complete(XFER_RESULT_SUCCESS,sizeof(short_string));
 serial_index=0;
 assert(connected==2 && published_identity.attachment==2 && !published_identity.serial[0] && published_identity.pid==0x1001);
 p=ss_usb_serial_rx_buffer(0,&cookie,&cap); assert(p); assert(ss_usb_serial_rx_complete(0,cookie,4,true));
 assert(published.token>old); os_usb_serial_native_release(old); assert(releases==prior+1);
 os_usb_serial_native_release(published.token); assert(releases==prior+2);
 four_ports();
 unsigned after_multi=releases;
 p=ss_usb_serial_rx_buffer(0,&cookie,&cap);assert(p);
 assert(ss_usb_serial_rx_complete(0,cookie,4,true));
 assert(os_usb_serial_native_write(target,8,published.data,published.bytes)==1);
 os_usb_serial_native_release(published.token);assert(releases==after_multi); /* OUT still borrows RX. */
 unsigned before=refills;
 os_usb_serial_native_stopped(); /* The host supplies its controller halt proof. */
 assert(writes==6&&releases==after_multi+1&&refills==before);
 assert(!service[0].id.attachment&&os_usb_serial_native_start(&t)==-1);
 assert(!sunstone_serial_prepare(0,1,0x81,2));
 assert(os_usb_serial_native_write(target,9,published.data,published.bytes)<0);
 os_usb_serial_native_stopped();assert(releases==after_multi+1&&refills==before);
 puts("serial native NC lease broker, borrowed echo, deferred release and quiescence: PASS");
}
