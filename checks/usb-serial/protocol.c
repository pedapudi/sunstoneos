/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include "cdc-native.c"
#include "sunstone_usb_service.h"
#include "sunstone_usb_transport.h"
#include "os.h"
static tusb_control_request_t captured;
static uint8_t payload[32];
static tuh_xfer_t pending;
static bool control_busy;
static bool control_ready(struct sunstone_usb_transport *t,uint8_t a) { (void)t;(void)a;return !control_busy; }
static unsigned completions,failures;
static void failed(tuh_xfer_t *x) { assert(x->result==XFER_RESULT_FAILED); failures++; }
static uint8_t config_address, config_interface;
void usbh_driver_set_config_complete(uint8_t a,uint8_t i) { config_address=a; config_interface=i; }
static uint16_t vid,pid; static unsigned opened;
bool tuh_vid_pid_get(uint8_t addr,uint16_t *v,uint16_t *p) { (void)addr; *v=vid; *p=pid; return true; }
bool tuh_edpt_open(uint8_t addr,const tusb_desc_endpoint_t *ep) { (void)addr; assert(ep->wMaxPacketSize); opened++; return true; }
bool tuh_descriptor_get_device_local(uint8_t addr,tusb_desc_device_t *d) { (void)addr; memset(d,0,sizeof(*d)); d->bcdDevice=0x600; d->idVendor=vid; d->idProduct=pid; return true; }
static void recorded_descriptors(void) {
 const struct { uint16_t vid,pid; uint8_t subclass,protocol,count,in,out,packet; } facts[]={
  {0x10c4,0xea60,0,0,2,0x81,0x01,64},
  {0x1a86,0x7523,1,2,3,0x82,0x02,32},
  {0x0403,0x6001,255,255,2,0x81,0x02,64}
 };
 for(unsigned i=0;i<3;i++) {
  memset(cdch_data,0,sizeof(cdch_data)); vid=facts[i].vid; pid=facts[i].pid; opened=0;
  uint8_t desc[]={9,4,0,0,facts[i].count,255,facts[i].subclass,facts[i].protocol,0,
   7,5,facts[i].in,2,facts[i].packet,0,0,7,5,facts[i].out,2,facts[i].packet,0,0,
   7,5,0x81,3,8,0,1};
  unsigned size=9+facts[i].count*7;
  assert(cdch_open(0,1,(const tusb_desc_interface_t *)desc,(uint16_t)size)==size);
  assert(opened==facts[i].count);
 }
 memset(cdch_data,0,sizeof(cdch_data));
}
static void done(tuh_xfer_t *x) { assert(x->result==XFER_RESULT_SUCCESS); assert(x->user_data==123); completions++; }
static void complete(void) { tuh_xfer_t x=pending; tusb_control_request_t setup=captured; x.setup=&setup; x.result=XFER_RESULT_SUCCESS; x.actual_len=captured.wLength; x.complete_cb(&x); }
bool tuh_control_xfer(tuh_xfer_t *x) {
 pending=*x; captured=*x->setup; assert(captured.wLength<=sizeof(payload));
 if(captured.wLength && x->buffer) memcpy(payload,x->buffer,captured.wLength);
 return true;
}
/* Four identical ACM functions. Keep the TinyUSB class, native page broker and
 * application service in the path. Model the endpoints below the class. */
enum { PORTS=4, IN=0x81, OUT=2 };
static struct {
 _Alignas(64) uint8_t page[2][SS_USB_SERIAL_BUFFER];
 bool used[2];
 uint8_t *armed;
 uint64_t attachment;
} device[PORTS+1];
static struct {
 uint8_t address,*data;
 sunstone_usb_complete done;
 void *context;
 bool cancelled;
} transfer;
int os_application_live(void) { return 1; }
int os_stop_requested(void) { return 0; }
int os_service_open(enum os_service s) { assert(s==OS_SERVICE_USB_HOST);return 1; }
int os_service_failed(enum os_service s) { assert(s==OS_SERVICE_USB_HOST);return 0; }

bool usbh_edpt_claim(uint8_t a,uint8_t e) {
 assert(a&&a<=PORTS&&e==IN);return !device[a].armed;
}
bool usbh_edpt_release(uint8_t a,uint8_t e) {
 assert(a&&a<=PORTS&&e==IN&&!device[a].armed);return true;
}
bool usbh_edpt_xfer_with_callback(uint8_t a,uint8_t e,uint8_t *b,uint16_t l,tuh_xfer_cb_t cb,uintptr_t u) {
 assert(a&&a<=PORTS&&e==IN&&l==SS_USB_SERIAL_BUFFER&&!cb&&!u);
 assert(!device[a].armed&&b!=transfer.data);device[a].armed=b;return true;
}
bool tuh_bus_info_get(uint8_t a,tuh_bus_info_t *bus) {
 *bus=(tuh_bus_info_t){0};
 if(a<=PORTS){bus->hub_addr=PORTS+1;bus->hub_port=(uint8_t)(PORTS+1-a);}
 return true;
}
bool tuh_descriptor_get_string(uint8_t a,uint8_t i,uint16_t l,void *b,uint16_t n,tuh_xfer_cb_t cb,uintptr_t u) {
 (void)a;(void)i;(void)l;(void)b;(void)n;(void)cb;(void)u;assert(0);return false;
}
/* Forwarding a received packet to another device must copy before RX rearms. */
static uint8_t forwarded[SS_USB_SERIAL_BUFFER];
static const uint8_t *source;
static int acquire(struct sunstone_usb_transport *t,uint8_t a,uint8_t e,uint8_t **data,size_t *size,uint64_t *token) {
 (void)t;
 if(e==OUT) {
  assert(a==1&&source);*data=forwarded;*size=sizeof(forwarded);*token=1;return 1;
 }
 assert(a&&a<=PORTS&&e==IN);
 for(unsigned i=0;i<2;i++)if(!device[a].used[i]){
  device[a].used[i]=true;*data=device[a].page[i];*size=SS_USB_SERIAL_BUFFER;*token=i+1;return 1;
 }
 return 0;
}
static int release(struct sunstone_usb_transport *t,uint8_t a,uint8_t e,uint64_t token) {
 (void)t;
 if(e==OUT){assert(a==1&&token==1&&transfer.data==NULL);source=NULL;return 1;}
 assert(e==IN&&token&&token<=2&&device[a].used[token-1]);
 uint8_t *page=device[a].page[token-1];
 if(page==source)assert(transfer.done&&transfer.data==forwarded);
 assert(page!=transfer.data&&page!=device[a].armed);device[a].used[token-1]=false;return 1;
}
static int submit(struct sunstone_usb_transport *t,uint8_t a,uint8_t e,uint8_t *data,size_t bytes,sunstone_usb_complete cb,void *ctx) {
 (void)t;assert(!transfer.done&&e==OUT&&bytes==2);
 if(source)assert(data==forwarded&&data[0]==3&&data[1]==8);
 else assert(data[0]==a);
 transfer.address=a;transfer.data=data;transfer.done=cb;transfer.context=ctx;transfer.cancelled=false;return 1;
}
static int cancel(struct sunstone_usb_transport *t,uint8_t a,uint8_t e,const bool *busy) {
 assert(!busy);
 (void)t;assert(transfer.done&&a==transfer.address&&e==OUT);transfer.cancelled=true;return 1;
}
static void service_release(void *ctx,unsigned type,uint64_t token) {
 (void)ctx;assert(type==OS_USB_SERIAL);os_usb_serial_native_release(token);
}
static uint64_t last;
static void enumerate(uint8_t a) {
 static const uint8_t desc[]={
  9,4,0,0,0,2,2,1,0, 4,0x24,2,2, 9,4,1,0,2,10,0,0,0,
  7,5,OUT,2,64,0,0, 7,5,IN,2,64,0,0
 };
 assert(cdch_open(0,a,(const tusb_desc_interface_t *)desc,sizeof(desc))==sizeof(desc));
 config_address=0;
 assert(cdch_set_config(a,0)&&config_address==a&&config_interface==1);
}
static void identify(uint8_t a) {
 assert(device[a].armed);
 os_usb_serial_native_poll();
 struct ss_usb_serial_identity id;
 assert(ss_usb_serial_next(last,&id)==1&&id.attachment>last&&!id.serial[0]);
 assert(id.vid==vid&&id.pid==pid&&id.hub_ports[0]==PORTS+1-a&&!id.hub_ports[1]);
 device[a].attachment=last=id.attachment;
}
static void attach(uint8_t a) { enumerate(a);identify(a); }
static void receive(uint8_t a,uint8_t mark) {
 uint8_t *p=device[a].armed;assert(p);
 p[0]=a;p[1]=mark;device[a].armed=NULL;
 assert(cdch_xfer_cb(a,IN,XFER_RESULT_SUCCESS,2));
}
static void read_view(uint8_t a,uint8_t mark,uint64_t seq) {
 struct ss_usb_serial_buffer v;
 assert(ss_usb_serial_acquire(&v)==1&&v.attachment==device[a].attachment);
 assert(v.bytes==2&&v.data[0]==a&&v.data[1]==mark);
 if(seq)assert(ss_usb_serial_write_to(v.attachment,seq,v.data,v.bytes)==1);
 assert(ss_usb_serial_release(v.token)==1);
 os_usb_service_dispatch();
 if(seq)assert(transfer.done&&transfer.address==a&&transfer.data==v.data);
}
static void finish(uint64_t seq,unsigned status) {
 sunstone_usb_complete cb=transfer.done;
 assert(cb&&transfer.cancelled==(status==3));
 transfer.done=NULL;transfer.data=NULL;cb(transfer.context,status,status?0:2);
 size_t bytes;
 assert(ss_usb_serial_write_result(seq,&bytes)==(status?2:1)&&bytes==(status?0:2));
}
static void drain(uint8_t a) {
 device[a].armed=NULL;
 os_usb_serial_native_quiesce((bool[128]){0});
 assert(!device[a].used[0]&&!device[a].used[1]);
}
static void streams(void) {
 const struct sunstone_usb_transport_ops ops={.acquire=acquire,.release=release,.submit=submit,.cancel=cancel,.control_ready=control_ready};
 struct sunstone_usb_transport t={.ops=&ops,.generation=1};
 const struct os_usb_service_ops service={.release=service_release,.write=os_usb_serial_native_write,
  .control=os_usb_serial_native_control,.configured=os_usb_serial_native_configured,.cancel=os_usb_serial_native_cancel};
 os_usb_service_init(&service,NULL);
 assert(cdch_init()&&os_usb_serial_native_start(&t)==1);
 vid=0x303a;pid=0x1001;
 const uint8_t order[]={3,1,4,2};
 for(unsigned i=0;i<PORTS;i++)attach(order[i]);
 /* A command waiting for TinyUSB must still be cancellable locally. */
 control_busy=true;
 assert(ss_usb_serial_control_on(device[1].attachment,1,3)==1);os_usb_service_dispatch();
 assert(ss_usb_serial_config_cancel(1)==1);os_usb_service_dispatch();
 assert(ss_usb_serial_config_result(1)==2);
 assert(ss_usb_serial_control_on(device[1].attachment,2,1)==1);os_usb_service_dispatch();
 control_busy=false;os_usb_service_dispatch();complete();os_usb_service_dispatch();
 assert(ss_usb_serial_config_result(2)==1);
 receive(3,1);receive(3,2);
 for(unsigned i=1;i<PORTS;i++)receive(order[i],1);
 for(unsigned i=0;i<PORTS;i++){
  read_view(order[i],1,i+1);finish(i+1,0);
 }
 /* A delayed echo holds its page. The other three streams remain readable
  * through cancellation, including a release while the stop is pending. */
 read_view(3,2,5);
 receive(3,3);
 receive(1,2);receive(4,2);receive(2,2);
 read_view(1,2,0);read_view(4,2,0);
 assert(ss_usb_serial_write_cancel(5)==1);os_usb_service_dispatch();
 read_view(2,2,0);
 assert(transfer.cancelled&&transfer.data[0]==3&&transfer.data[1]==2);
 finish(5,3);
 read_view(3,3,6);
 /* The device leaves before the controller acknowledges a second cancel.
  * Keep both the OUT loan and its result pending until the slot drains. */
 assert(ss_usb_serial_write_cancel(6)==1);os_usb_service_dispatch();
 assert(transfer.cancelled);
 uint64_t old=device[3].attachment;
 cdch_close(3);
 size_t bytes;
 assert(ss_usb_serial_write_result(6,&bytes)==0);
 receive(1,3);read_view(1,3,0);
 assert(transfer.data[0]==3&&transfer.data[1]==3);
 transfer.done=NULL;transfer.data=NULL;drain(3);
 assert(ss_usb_serial_write_result(6,&bytes)==-1&&bytes==0);
 receive(4,3);receive(2,3);
 attach(3);
 assert(ss_usb_serial_write_to(old,7,order,1)==-1);
 receive(3,4);
 read_view(4,3,7);finish(7,0);
 read_view(2,3,8);finish(8,0);
 read_view(3,4,9);finish(9,0);
 for(uint8_t a=1;a<=PORTS;a++){cdch_close(a);drain(a);}
 /* Reuse the same addresses with class slots allocated in reverse order. */
 for(unsigned i=PORTS;i;i--)attach(order[i-1]);
 for(unsigned i=0;i<PORTS;i++){
  receive(order[i],5);
  read_view(order[i],5,10+i);finish(10+i,0);
 }
 for(uint8_t a=1;a<=PORTS;a++){cdch_close(a);drain(a);}
 /* The next hub child reuses the class index while the application
  * still reads its predecessor. Only the last mounted child may resume. */
 attach(3);receive(3,6);
 struct ss_usb_serial_buffer held;
 assert(ss_usb_serial_acquire(&held)==1&&held.attachment==device[3].attachment);
 cdch_close(3);device[3].armed=NULL;os_usb_serial_native_quiesce((bool[128]){0});
 enumerate(1);assert(!device[1].armed);cdch_close(1);
 enumerate(4);assert(!device[4].armed);
 assert(held.data[0]==3&&held.data[1]==6&&ss_usb_serial_release(held.token)==1);
 os_usb_service_dispatch();
 assert(!device[3].used[0]&&!device[3].used[1]&&!device[1].armed);
 identify(4);
 assert(ss_usb_serial_write_to(held.attachment,14,order,1)==-1);
 receive(4,7);read_view(4,7,14);finish(14,0);
 cdch_close(4);drain(4);
 attach(3);attach(1);receive(3,8);
 assert(ss_usb_serial_acquire(&held)==1);source=held.data;
 assert(ss_usb_serial_write_to(device[1].attachment,15,source,held.bytes)==1);
 assert(ss_usb_serial_release(held.token)==1);
 os_usb_service_dispatch();finish(15,0);assert(!source);
 cdch_close(3);drain(3);cdch_close(1);drain(1);
 assert(cdch_deinit());
 puts("PASS four ACM streams, delayed echo, cancellation and address reuse");
}
int main(void) {
 recorded_descriptors();
 cdch_interface_t *p=&cdch_data[0]; p->daddr=1; p->bInterfaceNumber=2;
 const uint32_t rates[]={230400,460800,1000000};
 for(unsigned i=0;i<3;i++) {
  p->requested_line.coding.bit_rate=rates[i]; p->requested_line.coding.data_bits=8;
  assert(cp210x_set_baudrate(p,NULL,0)); assert(captured.bRequest==0x1e && captured.wIndex==2 && captured.wLength==4);
  uint32_t wire; memcpy(&wire,payload,4); assert(wire==rates[i]);
  p->ftdi.chip_type=FTDI_FT232R; p->ftdi.channel=0;
  assert(ftdi_set_baudrate(p,NULL,0)); assert(captured.bRequest==3);
  static const uint16_t values[]={13,0x4006,3};
  assert(captured.wValue==values[i]);
  assert(ch34x_set_baudrate(p,NULL,0)); assert(captured.bRequest==0x9a && captured.wValue==0x1312);
  static const uint16_t ch_div[]={0xe683,0xf383,0xfa83}; assert(captured.wIndex==ch_div[i]);
  p->pl2303.type=PL2303_TYPE_HX;
  assert(pl2303_set_line_coding(p,NULL,0)); assert(captured.bRequest==0x20 && captured.wLength==7);
  memcpy(&wire,payload,4); assert(wire==(i==2?0x80000180u:rates[i]));
 }
 p->serial_drid=SERIAL_DRIVER_FTDI; p->ftdi.channel=2;
 assert(sunstone_cdch_flow(0,true,done,123)); assert(captured.bRequest==2 && captured.wIndex==0x102); complete();
 p->serial_drid=SERIAL_DRIVER_CH34X;
 assert(sunstone_cdch_flow(0,true,done,123)); assert(captured.bRequest==0x9a && captured.wValue==0x2727 && captured.wIndex==0x101); complete();
 p->serial_drid=SERIAL_DRIVER_CP210X;
 assert(sunstone_cdch_flow(0,true,done,123)); assert(captured.bmRequestType==0xc1 && captured.bRequest==0x14 && captured.wLength==16);
 memset(pending.buffer,0,16); pending.buffer[8]=99; complete();
 assert(captured.bRequest==0x13 && payload[0]==9 && payload[4]==0x80 && payload[8]==99); complete();
 p->serial_drid=SERIAL_DRIVER_PL2303; p->pl2303.type=PL2303_TYPE_HX; p->pl2303.quirks=0;
 assert(sunstone_cdch_flow(0,true,done,123)); pending.buffer[0]=3; complete();
 assert(captured.bRequest==1 && captured.wValue==0 && captured.wIndex==0x63); complete();
 assert(completions==4);
 p->serial_drid=SERIAL_DRIVER_CP210X;
 assert(sunstone_cdch_flow(0,true,failed,0));
 tuh_xfer_t short_read=pending; short_read.result=XFER_RESULT_SUCCESS; short_read.actual_len=3; short_read.complete_cb(&short_read);
 assert(failures==1 && captured.bRequest==0x14); /* Never program a partial flow structure. */
 p->requested_line.coding.bit_rate=1000000; p->ftdi.chip_type=FTDI_FT2232C; p->ftdi.channel=2;
 assert(ftdi_set_baudrate(p,NULL,0)); assert(captured.wValue==3 && captured.wIndex==2);
 /* The FTDI baud transfer succeeds, but the driver rejects six data bits. */
 p->serial_drid=SERIAL_DRIVER_FTDI;
 const cdc_line_coding_t unsupported={115200,0,0,6};
 assert(tuh_cdc_set_line_coding(0,&unsupported,failed,0)&&captured.bRequest==3);
 complete();assert(failures==2);
 set_config_complete(p,false);
 assert(!p->daddr && !p->bInterfaceNumber);
 assert(config_address==1 && config_interface==2);
 streams();
 puts("serial upstream baud, bridge flow wire values and failed enumeration progress: PASS");
}
