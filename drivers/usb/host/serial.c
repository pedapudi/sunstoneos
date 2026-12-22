/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_usb_serial.h"
#include "usb-host-memory.h"
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#pragma weak os_obs_serial_stats
#endif
#include <string.h>
enum { FREE, DMA, READY, LEASED, RETIRED };
struct slot {
 uint8_t *data;
 uint64_t cookie, lease, dma_token; size_t bytes, offset; unsigned state;
};
struct port {
#ifdef SUNSTONE_SYSINFO
 struct ss_obs_writer observer;
#endif
 struct slot *slots;
 unsigned depth, capacity;
 struct ss_usb_serial_stats stats;
 const struct ss_usb_serial_buffer_ops *ops; void *context;
 uint64_t generation, next_cookie; uint16_t packet;
 bool attached, ftdi, waiting_page;
};
/* One record per device address the host can hold, taken from the host's owner memory at the first port's use, not kept
 * static (apps/os/owner-memory.h). Null until then. */
static struct port *ports;
static inline void publish_stats(struct port *p,unsigned n) {
#ifdef SUNSTONE_SYSINFO
 if(os_obs_serial_stats && p->generation)os_obs_serial_stats(&p->observer,n,p->generation,p->attached,&p->stats);
#else
 (void)p; (void)n;
#endif
}
/* Compatibility clients hold one completed page while the endpoint receives. */
static unsigned receive_depth=1+1;
static bool reserve(struct port *p,unsigned count)
{
 if(count<=p->capacity)return true;
 struct slot *slots=usb_host_zalloc((size_t)count*sizeof(*slots));
 if(!slots)return false;
 if(p->depth)memcpy(slots,p->slots,(size_t)p->depth*sizeof(*slots));
 usb_host_free(p->slots);
 p->slots=slots;p->capacity=count;return true;
}
bool ss_usb_serial_set_retained(unsigned retained)
{
 if(!retained||retained>=A733_XHCI_ISOCH_BUFFERS)return false;
 const unsigned count=retained+1; /* The active IN transfer owns its own page. */
 if(count<receive_depth)return false;
 for(unsigned n=0;ports&&n<SS_USB_SERIAL_PORTS;++n)
  if(ports[n].ops&&!reserve(&ports[n],count))return false;
 for(unsigned n=0;ports&&n<SS_USB_SERIAL_PORTS;++n)
  if(ports[n].ops)ports[n].depth=count;
 receive_depth=count;return true;
}
__attribute__((weak)) void ss_usb_serial_ready(unsigned p) { (void)p; }
__attribute__((weak)) void ss_usb_serial_changed(unsigned p, bool a) { (void)p; (void)a; }
static struct port *get(unsigned p)
{
 if(p>=SS_USB_SERIAL_PORTS)return NULL;
 if(!ports&&!(ports=usb_host_zalloc(SS_USB_SERIAL_PORTS*sizeof(*ports))))return NULL;
 return &ports[p];
}
static void free_slot(struct port *p,unsigned n,struct slot *s) {
 if(p->ops && s->data) { p->ops->release(p->context,n,s->dma_token); s->data=NULL; }
 s->state=FREE;
}
bool ss_usb_serial_backend(unsigned n,const struct ss_usb_serial_buffer_ops *ops,void *ctx) {
 struct port *p=get(n); if(!p || p->attached || !ops || !ops->acquire || !ops->release) return false;
 for(unsigned i=0;i<p->depth;i++) if(p->slots[i].state!=FREE) return false;
 if(!reserve(p,receive_depth))return false;
 p->depth=receive_depth;
 memset(p->slots,0,(size_t)p->depth*sizeof(*p->slots));
 p->ops=ops; p->context=ctx; return true;
}
bool ss_usb_serial_bind(unsigned n,uint8_t *const *buffers,unsigned count) {
 struct port *p=get(n);
 if(!p || !buffers || p->attached || p->ops || !count ||
    (uint64_t)count*sizeof(*p->slots)>SIZE_MAX) return false;
 for(unsigned i=0;i<p->depth;i++) if(p->slots[i].state!=FREE) return false;
 for(unsigned i=0;i<count;i++) {
  if(!buffers[i] || ((uintptr_t)buffers[i]&63)) return false;
  for(unsigned j=0;j<i;j++) {
   uintptr_t a=(uintptr_t)buffers[i], b=(uintptr_t)buffers[j];
   if(a>b ? a-b<SS_USB_SERIAL_BUFFER : b-a<SS_USB_SERIAL_BUFFER) return false;
  }
 }
 if(!reserve(p,count))return false;
 p->depth=count;
 for(unsigned i=0;i<count;i++) p->slots[i].data=buffers[i];
 return true;
}
bool ss_usb_serial_attach(unsigned n, uint64_t gen, uint16_t packet, bool ftdi) {
 struct port *p=get(n);
 if(!p || !p->depth || !gen || !packet || packet>1024 || (packet&(packet-1)) || p->attached || gen<=p->generation) return false;
 for(unsigned i=0;i<p->depth;i++) if(p->slots[i].state!=FREE || (!p->ops && !p->slots[i].data)) return false;
 p->generation=gen; p->packet=packet; p->ftdi=ftdi; p->attached=true;
 publish_stats(p,n); ss_usb_serial_changed(n,true); return true;
}
void ss_usb_serial_detach(unsigned n) {
 struct port *p=get(n); if(!p || !p->attached) return;
 p->attached=false;p->waiting_page=false;
 for(unsigned i=0;i<p->depth;i++) {
  struct slot *s=&p->slots[i];
  if(s->state==DMA) s->state=RETIRED;
  else if(s->state==READY) { p->stats.dropped+=s->bytes-s->offset; free_slot(p,n,s); }
 }
 publish_stats(p,n); ss_usb_serial_changed(n,false);
}
void ss_usb_serial_quiesced(unsigned n) {
 struct port *p=get(n); if(!p || p->attached) return;
 for(unsigned i=0;i<p->depth;i++) if(p->slots[i].state==RETIRED) free_slot(p,n,&p->slots[i]);
}
bool ss_usb_serial_waiting_page(unsigned n)
{struct port *p=get(n);return p&&p->attached&&p->waiting_page;}
uint8_t *ss_usb_serial_rx_buffer(unsigned n,uint64_t *cookie,size_t *capacity) {
 struct port *p=get(n); if(!p || !p->attached || !cookie || !capacity) return NULL;
 for(unsigned i=0;i<p->depth;i++) if(p->slots[i].state==DMA) return NULL;
 p->waiting_page=false;
 for(unsigned i=0;i<p->depth;i++) {
  struct slot *s=&p->slots[i]; if(s->state!=FREE) continue;
  if(p->next_cookie==UINT64_MAX) return NULL;
  if(p->ops) {
   size_t size=0;
   if(p->ops->acquire(p->context,n,&s->data,&size,&s->dma_token) || !s->data) {
    p->waiting_page=true;return NULL;
   }
   if(size<SS_USB_SERIAL_BUFFER) { free_slot(p,n,s); return NULL; }
  }
  s->cookie=++p->next_cookie; s->state=DMA; s->offset=0; s->bytes=0;
  *cookie=s->cookie; *capacity=SS_USB_SERIAL_BUFFER; return s->data;
 }
 p->stats.backpressure++; publish_stats(p,n); return NULL;
}
bool ss_usb_serial_rx_complete(unsigned n,uint64_t cookie,size_t bytes,bool success) {
 struct port *p=get(n); if(!p) return false;
 for(unsigned i=0;i<p->depth;i++) {
  struct slot *s=&p->slots[i]; if(s->cookie!=cookie || (s->state!=DMA && s->state!=RETIRED)) continue;
  if(s->state==RETIRED || !p->attached) { free_slot(p,n,s); p->stats.stale++; publish_stats(p,n); return false; }
  if(!success || bytes>SS_USB_SERIAL_BUFFER) { free_slot(p,n,s); p->stats.errors++; publish_stats(p,n); return false; }
  p->stats.received+=bytes;
  /* A status-only FTDI packet has no view to release. Retire it now so
   * another port's held view cannot leave this endpoint out of slots. */
  if(p->ftdi) {
   const size_t tail=bytes&(p->packet-1u);
   if(p->packet<=2) bytes=0;
   else if(tail<=2) bytes-=tail;
  }
  s->bytes=bytes; s->offset=0; if(bytes) s->state=READY; else free_slot(p,n,s);
  publish_stats(p,n); if(bytes) ss_usb_serial_ready(n); return true;
 }
 p->stats.stale++; publish_stats(p,n); return false;
}
bool ss_usb_serial_peek(unsigned n,struct ss_usb_serial_view *v) {
 struct port *p=get(n); if(!p || !v || !p->attached) return false;
 struct slot *s=NULL;
 for(unsigned i=0;i<p->depth;i++) {
  struct slot *t=&p->slots[i];
  if((t->state==READY || t->state==LEASED) && (!s || t->cookie<s->cookie)) s=t;
 }
 if(!s || s->state==LEASED) return false;
 size_t count=s->bytes-s->offset;
 if(p->ftdi && count>p->packet) count=p->packet;
 const size_t status=p->ftdi?2:0;
 v->data=s->data+s->offset+status; v->size=count-status;
 if(p->next_cookie==UINT64_MAX) return false;
 v->token=s->lease=++p->next_cookie; s->state=LEASED; return true;
}
bool ss_usb_serial_rx_release(unsigned n,uint64_t token) {
 struct port *p=get(n); if(!p) return false;
 for(unsigned i=0;i<p->depth;i++) {
  struct slot *s=&p->slots[i]; if(s->lease!=token || s->state!=LEASED) continue;
  size_t count=s->bytes-s->offset; if(p->ftdi && count>p->packet) count=p->packet;
  p->stats.released+=count; publish_stats(p,n); s->offset+=count;
  if(!p->attached || s->offset==s->bytes) free_slot(p,n,s); else s->state=READY; return true;
 }
 return false;
}
bool ss_usb_serial_stats(unsigned n,struct ss_usb_serial_stats *stats) {
 struct port *p=get(n); if(!p || !stats) return false; *stats=p->stats; return true;
}
