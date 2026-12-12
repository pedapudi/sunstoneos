/* SPDX-License-Identifier: Apache-2.0 */
/* Original implementation of Bluetooth Core H4/HCI wire formats.
 * Protocol values and field lengths are checked against separately retained
 * Linux reference structures; no Linux implementation code is included. */
#include "bt_h4.h"
#include "sunstone_stack_callbacks.h"
#include "bt_memory.h"
#include "a733_range.h"
#define H4_ACL 2u
#define H4_SCO 3u
#define H4_EVENT 4u
#define H4_ISO 5u
void bt_h4_fail(struct bt_h4 *q) { if (q) q->state=BT_H4_FAULT; }
static void fault_reason(struct bt_h4 *q,enum bt_h4_fault reason)
{
    if(!q->fault_reason)q->fault_reason=reason;
    bt_h4_fail(q);
}
static int valid(struct bt_h4 *q, uint64_t deadline)
{
    uint64_t now;
    struct a733_uart *u=q->binding.uart;
    if (q->state!=BT_H4_ACTIVE) return 0;
    if(u->state!=A733_UART_READY || u->errors) {fault_reason(q,BT_H4_ERROR_UART);return 0;}
    if (u->plan.base!=q->uart_plan.base || u->plan.lcr!=q->uart_plan.lcr ||
        u->plan.mcr!=q->uart_plan.mcr || u->plan.divisor!=q->uart_plan.divisor ||
        u->plan.actual_baud!=q->uart_plan.actual_baud ||
        (q->deferred_irq && (u->plan.fcr!=q->uart_plan.fcr || u->dma_owned || u->dma_released ||
                            u->mode!=A733_UART_MODE_UART)) ||
        SS_STACK_LOAD(bt_h4_binding.current, q->binding.current)(q->binding.context,q->binding.firmware_generation,
                           q->binding.uart_generation)!=1) {fault_reason(q,BT_H4_ERROR_BINDING);return 0;}
    if(SS_STACK_LOAD(a733_uart_ops.now_us, u->ops.now_us)(u->context,&now)!=1 || now<q->now || now<u->last_now) {
        fault_reason(q,BT_H4_ERROR_CLOCK);return 0;
    }
    if(now>=deadline || (q->partial_deadline && now>=q->partial_deadline) ||
       (q->tx_offset<q->tx_length && now>=q->tx_deadline)) {
        enum bt_h4_fault reason=BT_H4_ERROR_STEP_DEADLINE;
        if(q->partial_deadline && q->partial_deadline<=deadline) {
            deadline=q->partial_deadline;
            reason=BT_H4_ERROR_PARTIAL_DEADLINE;
        }
        if(q->tx_offset<q->tx_length && q->tx_deadline<=deadline)reason=BT_H4_ERROR_TX_DEADLINE;
        fault_reason(q,reason);return 0;
    }
    q->now=now;return 1;
}
/* Validate once when ownership changes, before publishing any record. */
static int receive_valid(const struct bt_h4 *q,const struct bt_h4_binding *b,
                         const struct bt_h4_record *records,unsigned count)
{
    const size_t metadata=(size_t)count*sizeof(*records);
    if(!count || metadata/sizeof(*records)!=count || !a733_span_incl_nonempty(records,metadata) ||
       (uintptr_t)records%_Alignof(struct bt_h4_record) ||
       !bt_range_disjoint_empty(q,sizeof(*q),records,metadata) ||
       !bt_range_disjoint_empty(b,sizeof(*b),records,metadata) ||
       !bt_range_disjoint_empty(b->uart,sizeof(*b->uart),records,metadata))return 0;
    for(unsigned i=0;i<count;++i){
        const struct bt_h4_storage *s=&records[i].storage;
        if(s->capacity<BT_H4_EVENT_BYTES || s->capacity>BT_H4_MAX_PACKET ||
           !a733_span_incl_nonempty(s->bytes,s->capacity) ||
           !bt_range_disjoint_empty(s->bytes,s->capacity,q,sizeof(*q)) ||
           !bt_range_disjoint_empty(s->bytes,s->capacity,b->uart,sizeof(*b->uart)) ||
           !bt_range_disjoint_empty(s->bytes,s->capacity,b,sizeof(*b)) ||
           !bt_range_disjoint_empty(s->bytes,s->capacity,records,metadata))return 0;
        for(unsigned j=0;j<i;++j)
            if(!bt_range_disjoint_empty(s->bytes,s->capacity,records[j].storage.bytes,
                                        records[j].storage.capacity))return 0;
    }
    return 1;
}
static void receive_install(struct bt_h4 *q,struct bt_h4_record *records,unsigned count)
{
    for(unsigned i=0;i<count;++i)records[i]=(struct bt_h4_record){.storage=records[i].storage};
    q->records=records;
    q->count=q->assembling=count;
}
int bt_h4_init(struct bt_h4 *q, const struct bt_h4_binding *b,
               struct bt_h4_record *records, unsigned count, uint64_t deadline)
{
    if (!q || !b || !deadline ||
        q->state!=BT_H4_CLOSED || !b->uart || !b->current || !b->baud ||
        !b->firmware_generation || !b->uart_generation || !b->frame_timeout_us ||
        !bt_range_disjoint_empty(q,sizeof(*q),b,sizeof(*b)) ||
        !bt_range_disjoint_empty(q,sizeof(*q),b->uart,sizeof(*b->uart)) ||
        b->uart->state!=A733_UART_READY || !b->uart->ops.now_us ||
        b->uart->plan.base!=0x02501000u || b->uart->plan.lcr!=3 ||
        b->uart->plan.fifo_bytes!=BT_H4_FIFO_BYTES ||
        b->uart->plan.mcr!=0x22 || b->uart->plan.actual_baud!=b->baud ||
        !receive_valid(q,b,records,count)) return -1;
    *q=(struct bt_h4){0};q->binding=*b;q->uart_plan=b->uart->plan;
    receive_install(q,records,count);
    q->next_serial=1;q->state=BT_H4_ACTIVE;
    return valid(q,deadline) ? 1 : -1;
}
int bt_h4_receive_disjoint(const struct bt_h4 *q,const void *p,size_t n)
{
    if(!q||!bt_range_disjoint_empty(p,n,q->records,(size_t)q->count*sizeof(*q->records)))return 0;
    for(unsigned i=0;i<q->count;++i){
        const struct bt_h4_storage *s=&q->records[i].storage;
        if(!bt_range_disjoint_empty(p,n,s->bytes,s->capacity))return 0;
    }
    return 1;
}
int bt_h4_use_receive(struct bt_h4 *q,struct bt_h4_record *records,unsigned count)
{
    if(!q||q->state!=BT_H4_ACTIVE)return -1;
    if(q->staged||q->assembling!=q->count||q->tx_offset!=q->tx_length)return 0;
    for(unsigned i=0;i<q->count;++i)
        if(q->records[i].owner!=BT_H4_FREE)return 0;
    if(!receive_valid(q,&q->binding,records,count))return -1;
    receive_install(q,records,count);
    return 1;
}
int bt_h4_irq_enable(struct bt_h4 *q,uint64_t deadline)
{
    if(!q || !deadline || q->state!=BT_H4_ACTIVE || q->deferred_irq || q->tx_length ||
       q->staged || q->assembling!=q->count || q->next_serial!=1 ||
       q->binding.uart->dma_owned || q->binding.uart->dma_released ||q->binding.uart->mode!=A733_UART_MODE_UART ||
       q->binding.uart->plan.fcr!=A733_UART_FCR_HALF || (q->binding.uart->ier&15u)!=13u)return -1;
    if(!valid(q,deadline))return -1;
    q->deferred_irq=1;return 1;
}
static int tx_irq(struct bt_h4 *q,unsigned enabled,uint64_t deadline)
{
    if(!q->deferred_irq || !!(q->binding.uart->ier&2u)==enabled)return 1;
    if(a733_uart_tx_irq(q->binding.uart,enabled,deadline)==A733_UART_READY)return 1;
    fault_reason(q,BT_H4_ERROR_UART);return -1;
}
int bt_h4_command(struct bt_h4 *q, uint16_t opcode, const uint8_t *p, size_t n,
                  uint64_t deadline)
{
    if(!q || !opcode || n>255 || !a733_span_incl_or_empty(p,n) || !deadline ||
       !bt_range_disjoint_empty(p,n,q,sizeof(*q)) ||
       !bt_range_disjoint_empty(p,n,q->records,(size_t)q->count*sizeof(*q->records))) return -1;
    if(q->state!=BT_H4_ACTIVE) return -1;
    if(q->tx_offset<q->tx_length) return 0;
    if(!valid(q,deadline)) return -1;
    q->tx[0]=1;q->tx[1]=(uint8_t)opcode;q->tx[2]=(uint8_t)(opcode>>8);q->tx[3]=(uint8_t)n;
    for(size_t i=0;i<n;++i) q->tx[4+i]=p[i];
    q->tx_payload=0;q->tx_header=n+4;
    q->tx_length=n+4;q->tx_offset=0;q->tx_deadline=deadline;return tx_irq(q,1,deadline);
}
int bt_h4_acl(struct bt_h4 *q, uint16_t handle_flags, const uint8_t *p, size_t n,
              uint64_t deadline)
{
    unsigned pb=(handle_flags>>12)&3u;
    if(!q || !n || n>65535 || !a733_span_incl_or_empty(p,n) || !deadline ||
       (handle_flags&0xc000u) || (handle_flags&0xfffu)>0xeffu || pb==3 ||
       !bt_range_disjoint_empty(p,n,q,sizeof(*q))) return -1;
    if(q->state!=BT_H4_ACTIVE) return -1;
    if(!bt_range_disjoint_empty(p,n,q->binding.uart,sizeof(*q->binding.uart))) return -1;
    if(!bt_h4_receive_disjoint(q,p,n))return -1;
    if(q->tx_offset<q->tx_length) return 0;
    if(!valid(q,deadline)) return -1;
    q->tx[0]=2;q->tx[1]=(uint8_t)handle_flags;q->tx[2]=(uint8_t)(handle_flags>>8);
    q->tx[3]=(uint8_t)n;q->tx[4]=(uint8_t)(n>>8);
    q->tx_payload=p;q->tx_header=5;q->tx_length=5+n;q->tx_offset=0;q->tx_deadline=deadline;
    return tx_irq(q,1,deadline);
}
int bt_h4_sco(struct bt_h4 *q,uint16_t handle,const uint8_t *p,size_t n,uint64_t deadline)
{
    if(!q || !n || n>255 || handle>0xeff || !a733_span_incl_or_empty(p,n) || !deadline ||
       !bt_range_disjoint_empty(p,n,q,sizeof(*q)))return -1;
    if(q->state!=BT_H4_ACTIVE)return -1;
    if(!bt_range_disjoint_empty(p,n,q->binding.uart,sizeof(*q->binding.uart)))return -1;
    if(!bt_h4_receive_disjoint(q,p,n))return -1;
    if(q->tx_offset<q->tx_length)return 0;
    if(!valid(q,deadline))return -1;
    q->tx[0]=3;q->tx[1]=(uint8_t)handle;q->tx[2]=(uint8_t)(handle>>8);q->tx[3]=(uint8_t)n;
    q->tx_payload=p;q->tx_header=4;q->tx_length=4+n;q->tx_offset=0;q->tx_deadline=deadline;
    return tx_irq(q,1,deadline);
}
static unsigned free_slot(const struct bt_h4 *q)
{
    for(unsigned i=0;i<q->count;++i) if(q->records[i].owner==BT_H4_FREE) return i;
    return q->count;
}
int bt_h4_irq_ready(const struct bt_h4 *q)
{
    return q && q->state==BT_H4_ACTIVE && q->deferred_irq && !q->staged &&
        (q->assembling<q->count || free_slot(q)<q->count);
}
uint64_t bt_h4_deadline(const struct bt_h4 *q,uint64_t until)
{
    if(!q || q->state!=BT_H4_ACTIVE || !until)return 0;
    if(q->partial_deadline && q->partial_deadline<until)until=q->partial_deadline;
    if(q->tx_offset<q->tx_length && q->tx_deadline<until)until=q->tx_deadline;
    return until;
}
static int parse(struct bt_h4 *q, unsigned budget)
{
    for(unsigned n=0;n<budget && q->stage_offset<q->staged;++n) {
        struct a733_uart_byte byte=q->staging[q->stage_offset];
        if(byte.status) {fault_reason(q,BT_H4_ERROR_LINE);return 0;}
        if(q->assembling==q->count) {
            unsigned i=free_slot(q), h;
            if(i==q->count) break;
            h=byte.value==H4_EVENT ? 2 : byte.value==H4_SCO ? 3 :
              (byte.value==H4_ACL || byte.value==H4_ISO) ? 4 : 0;
            if(!h) {fault_reason(q,BT_H4_ERROR_TYPE);return 0;}
            if(q->next_serial==UINT64_MAX || q->now>UINT64_MAX-q->binding.frame_timeout_us) {
                fault_reason(q,BT_H4_ERROR_RECORD);return 0;
            }
            struct bt_h4_record *r=&q->records[i];
            r->owner=BT_H4_PARTIAL;r->length=0;r->expected=h;r->header=h;
            r->type=byte.value;r->serial=q->next_serial++;r->tag=q->stage_tag;
            q->assembling=i;q->partial_deadline=q->now+q->binding.frame_timeout_us;
            ++q->stage_offset;continue;
        }
        struct bt_h4_record *r=&q->records[q->assembling];
        r->storage.bytes[r->length++]=byte.value;++q->stage_offset;
        if(r->length==r->header) {
            const uint8_t *p=r->storage.bytes;
            size_t len=r->type==H4_EVENT ? p[1] : r->type==H4_SCO ? p[2] :
                       (size_t)p[2]|((size_t)p[3]<<8);
            if(r->type==H4_ISO) len &= 0x3fffu;
            if(len>r->storage.capacity-r->header) {fault_reason(q,BT_H4_ERROR_LENGTH);return 0;}
            r->expected=r->header+len;
        }
        if(r->length==r->expected) {
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
            r->received_ticks=bt_measure_ticks();
#endif
            r->owner=BT_H4_COMPLETE;q->assembling=q->count;q->partial_deadline=0;
        }
    }
    if(q->stage_offset==q->staged) q->stage_offset=q->staged=0;
    return 1;
}
static int tx_eligible(const struct bt_h4 *q)
{
    return q->tx_offset<q->tx_length && !q->staged && q->assembling==q->count &&
        !bt_h4_next(q,BT_H4_COMPLETE) && free_slot(q)<q->count;
}
static int data_tx(const struct bt_h4 *q)
{
    return q->tx_offset<q->tx_length && (q->tx[0]==H4_ACL || q->tx[0]==H4_SCO);
}
static int staged_inside_partial(const struct bt_h4 *q)
{
    if(!q->staged)return 1;
    if(q->assembling>=q->count)return 0;
    const struct bt_h4_record *r=&q->records[q->assembling];
    return r->length>=r->header && q->staged-q->stage_offset<=r->expected-r->length;
}
static void tx_span(const struct bt_h4 *q,const uint8_t **bytes,size_t *remaining)
{
    if(q->tx_offset<q->tx_header){
        *bytes=q->tx+q->tx_offset;*remaining=q->tx_header-q->tx_offset;
    }else{
        *bytes=q->tx_payload+(q->tx_offset-q->tx_header);*remaining=q->tx_length-q->tx_offset;
    }
}
static int interrupt_step(struct bt_h4 *q,unsigned budget,uint64_t tag,uint64_t deadline)
{
    struct a733_uart *u=q->binding.uart;
    struct a733_uart_result result={0};
    /* Drain the below-threshold tail on the same wake, then parse in
     * slices to preserve the upper layers' per-step record bounds. */
    size_t room=!q->staged && (q->assembling<q->count || free_slot(q)<q->count) ? BT_H4_FIFO_BYTES : 0;
    const uint8_t *bytes=NULL;size_t remaining=0;
    const int command_tx=q->tx_offset<q->tx_length && q->tx[0]==1;
    if(command_tx && tx_eligible(q))tx_span(q,&bytes,&remaining);
    int state=A733_UART_READY;
    size_t transmitted=0;
    if(room || !q->staged || (u->ier&2u)){
        BT_MEASURE_BEGIN(measure);
        state=a733_uart_interrupt_rx_first(u,room?q->staging:NULL,room,bytes,remaining,budget,deadline,&result);
        transmitted=result.transmitted;
        q->tx_offset+=result.transmitted;
        if(room){q->staged=result.received;q->stage_offset=0;q->stage_tag=tag;}
        bt_measure_fifo(measure,result.received,result.transmitted);
    }
    if(state!=A733_UART_READY || result.errors){fault_reason(q,BT_H4_ERROR_UART);return -1;}
    if(!valid(q,deadline) || !parse(q,budget) || !valid(q,deadline))return -1;
    /* ACL and SCO data use UART1's independent TX FIFO without waiting for an
     * idle RX line. Parse drained RX first so any already-arrived frame keeps
     * its earlier record serial before TX completion is observed. Once a frame
     * has entered the FIFO with THRE armed, wait for THRE (cause 2) instead of
     * trickling a few bytes on every owner pass while the FIFO drains. */
    if(data_tx(q) && staged_inside_partial(q) && transmitted<BT_H4_FIFO_BYTES &&
       (!q->tx_offset || result.cause==2 || !(u->ier&2u))){
        size_t data_sent=0;
        BT_MEASURE_BEGIN(tx_measure);
        while(q->tx_offset<q->tx_length && transmitted<BT_H4_FIFO_BYTES){
            struct a733_uart_result more={0};
            tx_span(q,&bytes,&remaining);
            state=a733_uart_exchange(u,NULL,0,bytes,remaining,
                                     (unsigned)(BT_H4_FIFO_BYTES-transmitted),deadline,&more);
            data_sent+=more.transmitted;
            transmitted+=more.transmitted;
            q->tx_offset+=more.transmitted;
            result.errors|=more.errors;
            if(state!=A733_UART_READY || result.errors || !more.transmitted)break;
        }
        bt_measure_fifo(tx_measure,0,data_sent);
        (void)data_sent;
        if(state!=A733_UART_READY || result.errors){fault_reason(q,BT_H4_ERROR_UART);return -1;}
        if(!valid(q,deadline))return -1;
    }
    (void)transmitted;
    unsigned arm=0;
    if(data_tx(q)){
        arm=1;
    }else if(tx_eligible(q)){
        int empty=a733_uart_rx_empty(u,deadline);
        if(empty<0){fault_reason(q,BT_H4_ERROR_UART);return -1;}
        arm=(unsigned)empty;
    }
    /* A header can consume its whole span while its payload remains. Arm
     * the next suffix; command TX with RX below the threshold instead waits
     * for its timeout interrupt, so THRE cannot wake a blocked command. */
    return tx_irq(q,arm,deadline);
}
int bt_h4_step(struct bt_h4 *q, unsigned budget, uint64_t tag, uint64_t deadline)
{
    struct a733_uart_result result={0};
    if(!q || !budget || budget>BT_H4_BUDGET || !deadline) return -1;
    if(!valid(q,deadline)) return -1;
    if(q->deferred_irq)return interrupt_step(q,budget,tag,deadline);
    size_t room=!q->staged && (q->assembling<q->count || free_slot(q)<q->count) ? budget : 0;
    unsigned rx_empty=0;
    if(room) {
        BT_MEASURE_BEGIN(measure);
        int state=a733_uart_exchange(q->binding.uart,q->staging,room,
            0,0,budget,deadline,&result);
        bt_measure_fifo(measure,result.received,result.transmitted);
        q->staged=result.received;q->stage_offset=0;q->stage_tag=tag;
        if(state!=A733_UART_READY || result.errors) {fault_reason(q,BT_H4_ERROR_UART);return -1;}
        /* A short receive proves that the UART core observed LSR.DR clear.
         * Exhausting the budget says nothing about the remaining FIFO tail. */
        rx_empty=result.received<room;
    }
    if(!valid(q,deadline) || !parse(q,budget) || !valid(q,deadline)) return -1;
    if(q->tx_offset<q->tx_length && rx_empty && !q->staged &&
       q->assembling==q->count && !bt_h4_next(q,BT_H4_COMPLETE)) {
        const uint8_t *bytes;
        size_t remaining;
        tx_span(q,&bytes,&remaining);
        BT_MEASURE_BEGIN(measure);
        int state=a733_uart_exchange(q->binding.uart,0,0,
            bytes,remaining,budget,deadline,&result);
        bt_measure_fifo(measure,result.received,result.transmitted);
        q->tx_offset+=result.transmitted;
        if(state!=A733_UART_READY || result.errors) {fault_reason(q,BT_H4_ERROR_UART);return -1;}
        if(!valid(q,deadline)) return -1;
    }
    return 1;
}
const struct bt_h4_record *bt_h4_next(const struct bt_h4 *q, enum bt_h4_owner owner)
{
    if(!q || q->state==BT_H4_CLOSED || (owner!=BT_H4_COMPLETE && owner!=BT_H4_OWNED)) return 0;
    const struct bt_h4_record *r=0;
    for(unsigned i=0;i<q->count;++i) if(q->records[i].owner==owner &&
        (!r || q->records[i].serial<r->serial)) r=&q->records[i];
    return r;
}
int bt_h4_own(struct bt_h4 *q, uint64_t serial)
{
    if(!q || q->state!=BT_H4_ACTIVE || !serial) return -1;
    for(unsigned i=0;i<q->count;++i) if(q->records[i].serial==serial && q->records[i].owner==BT_H4_COMPLETE) {
        q->records[i].owner=BT_H4_OWNED;return 1;
    }
    return -1;
}
int bt_h4_release(struct bt_h4 *q, uint64_t serial)
{
    if(!q || q->state!=BT_H4_ACTIVE || !serial) return -1;
    for(unsigned i=0;i<q->count;++i) if(q->records[i].serial==serial &&
        (q->records[i].owner==BT_H4_COMPLETE || q->records[i].owner==BT_H4_OWNED)) {
        q->records[i].owner=BT_H4_FREE;return 1;
    }
    return -1;
}
