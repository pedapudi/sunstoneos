/* SPDX-License-Identifier: MIT
 * Client queue layout, padding and KICK semantics adapted from pvr_cccb.c,
 * pvr_cccb.h and pvr_rogue_fwif.h. Copyright (c) 2023 Imagination Technologies Ltd.
 * See LICENSE.pvr for retained terms.
 */
#include "sunstone_stack_callbacks.h"
#include "pvr_cccb.h"
#include "pvr_internal.h"
#include <string.h>

static int outside(const struct pvr_cccb *s, const void *p, size_t n)
{
    return a733_ranges_disjoint_nonempty(s,sizeof(*s),p,n) &&
        a733_ranges_disjoint_nonempty(s->queue,sizeof(*s->queue),p,n);
}
#define put32 pvr_put32
#define get32 pvr_get32
static int type_valid(uint32_t type)
{
    uint32_t id=type&0x7fff;
    return (id>=201 && id<=211 && type==(PVR_CCB_MAGIC|PVR_CCCB_TASK|id)) ||
           (id>=212 && id<=219 && type==(PVR_CCB_MAGIC|id));
}

int pvr_cccb_init(struct pvr_cccb *s, const struct pvr_cccb_ops *ops, void *ctx,
                  struct pvr_ccb *q, uint32_t size, uint32_t fw, uint64_t deadline)
{
    if (!a733_ranges_disjoint_nonempty(s,sizeof(*s),q,sizeof(*q)) ||
        !a733_ranges_disjoint_nonempty(s,sizeof(*s),ops,sizeof(*ops)) || s->phase!=PVR_CCCB_NEW ||
        !q->epoch || (q->phase!=PVR_CCB_PREPARED && q->phase!=PVR_CCB_ACTIVE) ||
        !ops->now || !ops->read || !ops->write || !ops->barrier ||
        size<256 || size>PVR_CCCB_MAX_BYTES || (size&(size-1)) || !fw || (fw&7) ||
        deadline<=q->last_now) return 0;
    struct pvr_cccb value={0};
    value.ops=*ops; value.context=ctx; value.queue=q; value.epoch=q->epoch;
    value.size=size; value.firmware_context=fw; value.deadline=deadline;
    value.last_now=q->last_now; value.phase=PVR_CCCB_FORMAT;
    *s=value; return 1;
}

static uint32_t command_bytes(struct pvr_cccb *s, const struct pvr_cccb_command *cmd,
                   unsigned count, const uint32_t *cleanup, unsigned cleanups,
                   uint64_t deadline, enum pvr_cccb_phase phase)
{
    if (!a733_span_excl_nonempty(s,sizeof(*s)) || s->phase!=phase || !count ||
        count>PVR_CCCB_MAX_COMMANDS || cleanups>PVR_CCCB_MAX_CLEANUPS ||
        !outside(s,cmd,count*sizeof(*cmd)) ||
        (cleanups && !outside(s,cleanup,cleanups*sizeof(*cleanup))) ||
        s->queue->phase!=PVR_CCB_ACTIVE || s->queue->epoch!=s->epoch ||
        deadline<=s->last_now || deadline<=s->queue->last_now || (phase==PVR_CCCB_IDLE && s->serial==UINT64_MAX))
        return 0;
    uint32_t total=0;
    for (unsigned i=0;i<count;++i) {
        if (!type_valid(cmd[i].type) || (cmd[i].bytes&7) ||
            cmd[i].bytes>s->size/2 ||
            (cmd[i].bytes && !outside(s,cmd[i].payload,cmd[i].bytes))) return 0;
        total+=PVR_CCCB_HEADER_BYTES+cmd[i].bytes;
    }
    if (total+PVR_CCCB_HEADER_BYTES>s->size/2) return 0;
    for (unsigned i=0;i<cleanups;++i) if (!cleanup[i] || (cleanup[i]&3)) return 0;
    return total;
}

static void prepare_commands(struct pvr_cccb *s, const struct pvr_cccb_command *cmd,
    unsigned count, uint32_t bytes, const uint32_t *cleanup, unsigned cleanups,
    uint64_t deadline)
{
    if (s->phase==PVR_CCCB_IDLE) {
        memset(s->kick,0,sizeof(s->kick));
        put32(s->kick,PVR_CCB_MAGIC|101u);
        put32(s->kick+8,s->firmware_context);
        put32(s->kick+16,s->size-1);
        put32(s->kick+20,cleanups);
        for (unsigned i=0;i<cleanups;++i) put32(s->kick+24+4*i,cleanup[i]);
        ++s->serial;
    }
    memcpy(s->commands,cmd,count*sizeof(*cmd));
    s->count=count; s->total=bytes; s->index=0; s->payload_offset=0;
    s->writing_payload=0; s->status=0; s->deadline=deadline;
    s->phase=PVR_CCCB_SPACE;
}

int pvr_cccb_begin(struct pvr_cccb *s, const struct pvr_cccb_command *cmd,
    unsigned count, const uint32_t *cleanup, unsigned cleanups, uint64_t deadline)
{
    uint32_t bytes=command_bytes(s,cmd,count,cleanup,cleanups,deadline,PVR_CCCB_IDLE);
    if (!bytes) return 0;
    prepare_commands(s,cmd,count,bytes,cleanup,cleanups,deadline);
    return 1;
}

static enum pvr_cccb_result fail(struct pvr_cccb *s, unsigned error)
{
    s->error=error; s->phase=PVR_CCCB_FAILED;
    (void)pvr_ccb_abort(s->queue); return PVR_CCCB_FAULT;
}
static int clock_now(struct pvr_cccb *s, uint64_t *now)
{
    if (SS_STACK_CALL(pvr_cccb_ops.now, s->ops.now)(s->context,now)!=1) { fail(s,PVR_CCCB_IO); return 0; }
    if (*now<s->last_now || *now<s->queue->last_now) {
        fail(s,PVR_CCCB_CLOCK); return 0;
    }
    s->last_now=*now;
    if (*now>=s->deadline) { fail(s,PVR_CCCB_TIMEOUT); return 0; }
    return 1;
}
static int read32(struct pvr_cccb *s, uint32_t off, uint32_t *value)
{
    unsigned char b[4];
    if (SS_STACK_CALL(pvr_cccb_ops.read, s->ops.read)(s->context,PVR_CCCB_CONTROL,off,b,4)!=1) return 0;
    *value=get32(b); return 1;
}
static int refresh_read_cursor(struct pvr_cccb *s)
{
    uint32_t mask, read;
    if (SS_STACK_CALL(pvr_cccb_ops.barrier, s->ops.barrier)(s->context,PVR_CCB_ACQUIRE)!=1 ||
        !read32(s,12,&mask) || !read32(s,4,&read)) { fail(s,PVR_CCCB_IO); return 0; }
    if (mask!=s->size-1 || read>mask || (read&7) ||
        ((read-s->read)&mask)>((s->write-s->read)&mask)) {
        fail(s,PVR_CCCB_CURSOR); return 0;
    }
    s->read=read;
    return 1;
}
static int fits(const struct pvr_cccb *s,uint32_t at)
{
    uint32_t mask=s->size-1, remaining=s->size-at, required=s->total;
    if (required+PVR_CCCB_HEADER_BYTES>remaining) required+=remaining;
    return ((s->read-at+mask)&mask)>=required;
}
static int space(struct pvr_cccb *s)
{
    if (!refresh_read_cursor(s)) return 0;
    if (fits(s,s->write)) {
        s->cursor=s->write;
        s->phase=PVR_CCCB_WRITE;
    }
    return 1;
}
static int write_step(struct pvr_cccb *s)
{
    const struct pvr_cccb_command *cmd=&s->commands[s->index];
    uint32_t bytes;
    const void *data;
    unsigned char header[PVR_CCCB_HEADER_BYTES]={0};
    if (!s->writing_payload) {
        uint32_t remaining=s->size-s->cursor;
        if (remaining<cmd->bytes+2*PVR_CCCB_HEADER_BYTES) {
            put32(header,PVR_CCB_MAGIC|221u);
            put32(header+4,remaining-PVR_CCCB_HEADER_BYTES);
            if (SS_STACK_CALL(pvr_cccb_ops.write, s->ops.write)(s->context,PVR_CCCB_COMMANDS,s->cursor,header,sizeof(header))!=1)
                return 0;
            s->cursor=0; return 1;
        }
        put32(header,cmd->type); put32(header+4,cmd->bytes);
        put32(header+8,cmd->external_reference); put32(header+12,cmd->internal_reference);
        data=header; bytes=sizeof(header);
    } else {
        bytes=cmd->bytes-s->payload_offset;
        if (bytes>PVR_CCCB_CHUNK_BYTES) bytes=PVR_CCCB_CHUNK_BYTES;
        data=(const unsigned char *)cmd->payload+s->payload_offset;
    }
    if (SS_STACK_CALL(pvr_cccb_ops.write, s->ops.write)(s->context,PVR_CCCB_COMMANDS,s->cursor,data,bytes)!=1) return 0;
    s->cursor+=bytes;
    if (s->writing_payload) s->payload_offset+=bytes;
    else s->writing_payload=1;
    if (s->payload_offset==cmd->bytes) {
        s->writing_payload=0; s->payload_offset=0;
        if (++s->index==s->count) s->phase=PVR_CCCB_PUBLISH;
    }
    return 1;
}

/* The published tail bounds the firmware cursor. Appends consume free space
 * starting at the staged tail, which the firmware cannot see until the KICK.
 */
static enum pvr_cccb_result stage_now(struct pvr_cccb *s,const struct pvr_cccb_command *commands,
    unsigned count,const uint32_t *cleanup,unsigned cleanups,uint64_t now,uint64_t deadline,
    enum pvr_cccb_phase staged_phase)
{
    if (!s || now<s->last_now || deadline<=now) return PVR_CCCB_INVALID;
    enum pvr_cccb_phase previous =
        staged_phase==PVR_CCCB_BATCH && s->phase==PVR_CCCB_BATCH ? PVR_CCCB_BATCH : PVR_CCCB_IDLE;
    uint32_t bytes=command_bytes(s,commands,count,cleanup,cleanups,deadline,previous);
    if (!bytes) return PVR_CCCB_INVALID;
    uint32_t start=previous==PVR_CCCB_BATCH ? s->cursor : s->write;
    prepare_commands(s,commands,count,bytes,cleanup,cleanups,deadline);
    s->last_now=now;
    /* The cached read cursor gives a conservative bound on available space. */
    if (!fits(s,start)) {
        if (!refresh_read_cursor(s)) return PVR_CCCB_FAULT;
        if (!fits(s,start)) {
            s->phase=previous;
            return PVR_CCCB_AGAIN;
        }
    }
    s->cursor=start;
    s->phase=PVR_CCCB_WRITE;
    while (s->phase==PVR_CCCB_WRITE)
        if (!write_step(s)) return fail(s,PVR_CCCB_IO);
    if (staged_phase==PVR_CCCB_STAGED && SS_STACK_CALL(pvr_cccb_ops.barrier, s->ops.barrier)(s->context,PVR_CCB_RELEASE)!=1)
        return fail(s,PVR_CCCB_IO);
    put32(s->kick+12,s->cursor);
    s->phase=staged_phase;
    return PVR_CCCB_OK;
}
static void discard_staged(struct pvr_cccb *s)
{
    s->cursor=s->write;
    s->phase=PVR_CCCB_IDLE;
}
static enum pvr_cccb_result publish_now(struct pvr_cccb *s,uint64_t now,uint64_t deadline)
{
    enum pvr_ccb_result result=pvr_ccb_submit_noreply(s->queue,s->kick,now,deadline);
    if (result==PVR_CCB_AGAIN) {
        discard_staged(s);
        return PVR_CCCB_AGAIN;
    }
    if (result!=PVR_CCB_OK) return fail(s,PVR_CCCB_QUEUE);
    s->write=s->cursor;
    s->phase=PVR_CCCB_IDLE;
    return PVR_CCCB_OK;
}
static enum pvr_cccb_result kick_now(struct pvr_cccb *s,const struct pvr_cccb_command *commands,
    unsigned count,const uint32_t *cleanup,unsigned cleanups,uint64_t now,uint64_t deadline)
{
    enum pvr_cccb_result staged=
        stage_now(s,commands,count,cleanup,cleanups,now,deadline,PVR_CCCB_STAGED);
    return staged==PVR_CCCB_OK ? publish_now(s,now,deadline) : staged;
}
enum pvr_cccb_result pvr_cccb_try_append(struct pvr_cccb *s,const struct pvr_cccb_command *commands,
    unsigned count,uint64_t now,uint64_t deadline)
{
    return stage_now(s,commands,count,NULL,0,now,deadline,PVR_CCCB_BATCH);
}
enum pvr_cccb_result pvr_cccb_try_publish(struct pvr_cccb *s,uint64_t now,uint64_t deadline)
{
    if (!s || s->phase!=PVR_CCCB_BATCH || now<s->last_now || now<s->queue->last_now || deadline<=now)
        return PVR_CCCB_INVALID;
    if (s->queue->phase!=PVR_CCB_ACTIVE || s->queue->epoch!=s->epoch)
        return fail(s,PVR_CCCB_QUEUE);
    if (SS_STACK_CALL(pvr_cccb_ops.barrier, s->ops.barrier)(s->context,PVR_CCB_RELEASE)!=1) return fail(s,PVR_CCCB_IO);
    s->last_now=now;
    return publish_now(s,now,deadline);
}
void pvr_cccb_discard_batch(struct pvr_cccb *s)
{
    if (s && s->phase==PVR_CCCB_BATCH) discard_staged(s);
}
enum pvr_cccb_result pvr_cccb_try_kick(struct pvr_cccb *s,const struct pvr_cccb_command *commands,
    unsigned count,const uint32_t *cleanup,unsigned cleanups,uint64_t now,uint64_t deadline)
{ return kick_now(s,commands,count,cleanup,cleanups,now,deadline); }
enum pvr_cccb_result pvr_cccb_try_kick_pair(struct pvr_cccb *g,struct pvr_cccb *f,
    const struct pvr_cccb_command *geometry,unsigned geometry_count,
    const struct pvr_cccb_command *fragment,unsigned fragment_count,
    const uint32_t *cleanup,unsigned cleanups,uint64_t now,uint64_t deadline)
{
    /* A combined kick always names the two common contexts embedded in the
     * same firmware render context (the fragment record starts at 152). */
    if (!g || !f || g->queue!=f->queue || g->epoch!=f->epoch ||
        (uint64_t)g->firmware_context+152 != f->firmware_context) return PVR_CCCB_INVALID;
    enum pvr_cccb_result r=stage_now(g,geometry,geometry_count,cleanup,cleanups,now,deadline,PVR_CCCB_STAGED);
    if (r!=PVR_CCCB_OK) return r;
    /* The partial-render fragment carries no cleanup records: the geometry
     * job retains the dataset (pvr_cccb_send_kccb_combined_kick). */
    r=stage_now(f,fragment,fragment_count,NULL,0,now,deadline,PVR_CCCB_STAGED);
    if (r!=PVR_CCCB_OK) {
        if (g->phase==PVR_CCCB_STAGED) {g->cursor=g->write;g->phase=PVR_CCCB_IDLE;}
        return r;
    }
    unsigned char kick[PVR_CCB_COMMAND_BYTES]={0};
    put32(kick,PVR_CCB_MAGIC|117u);
    memcpy(kick+8,g->kick+8,32); memcpy(kick+40,f->kick+8,32);
    enum pvr_ccb_result result=pvr_ccb_submit_noreply(g->queue,kick,now,deadline);
    if (result==PVR_CCB_AGAIN) {
        g->cursor=g->write;g->phase=PVR_CCCB_IDLE;f->cursor=f->write;f->phase=PVR_CCCB_IDLE;
        return PVR_CCCB_AGAIN;
    }
    if (result!=PVR_CCB_OK) {(void)fail(f,PVR_CCCB_QUEUE);return fail(g,PVR_CCCB_QUEUE);}
    g->write=g->cursor;g->phase=PVR_CCCB_IDLE;f->write=f->cursor;f->phase=PVR_CCCB_IDLE;
    return PVR_CCCB_OK;
}

enum pvr_cccb_result pvr_cccb_poll(struct pvr_cccb *s)
{
    if (!s) return PVR_CCCB_INVALID;
    if (s->phase==PVR_CCCB_FAILED) return PVR_CCCB_FAULT;
    if (s->phase==PVR_CCCB_IDLE) return PVR_CCCB_OK;
    if (s->phase==PVR_CCCB_STAGED || s->phase==PVR_CCCB_BATCH) return PVR_CCCB_AGAIN;
    if (s->phase<PVR_CCCB_FORMAT || s->phase>PVR_CCCB_WAIT) return PVR_CCCB_INVALID;
    if (s->queue->epoch!=s->epoch ||
        (s->queue->phase!=PVR_CCB_ACTIVE &&
         !(s->phase==PVR_CCCB_FORMAT && s->queue->phase==PVR_CCB_PREPARED)))
        return fail(s,PVR_CCCB_QUEUE);
    uint64_t now;
    if (!clock_now(s,&now)) return PVR_CCCB_FAULT;
    switch (s->phase) {
    case PVR_CCCB_FORMAT: {
        unsigned char control[PVR_CCCB_CONTROL_BYTES]={0};
        put32(control+12,s->size-1);
        if (SS_STACK_CALL(pvr_cccb_ops.write, s->ops.write)(s->context,PVR_CCCB_CONTROL,0,control,sizeof(control))!=1 ||
            SS_STACK_CALL(pvr_cccb_ops.barrier, s->ops.barrier)(s->context,PVR_CCB_RELEASE)!=1) return fail(s,PVR_CCCB_IO);
        s->phase=PVR_CCCB_IDLE; break;
    }
    case PVR_CCCB_SPACE:
        if (!space(s)) return PVR_CCCB_FAULT;
        break;
    case PVR_CCCB_WRITE:
        if (!write_step(s)) return fail(s,PVR_CCCB_IO);
        break;
    case PVR_CCCB_PUBLISH:
        if (SS_STACK_CALL(pvr_cccb_ops.barrier, s->ops.barrier)(s->context,PVR_CCB_RELEASE)!=1) return fail(s,PVR_CCCB_IO);
        put32(s->kick+12,s->cursor);
        s->phase=s->paired ? PVR_CCCB_STAGED : PVR_CCCB_SUBMIT; break;
    case PVR_CCCB_SUBMIT: {
        enum pvr_ccb_result r=pvr_ccb_submit(s->queue,s->kick,now,s->deadline,&s->token);
        if (r==PVR_CCB_OK) { s->write=s->cursor; s->phase=PVR_CCCB_WAIT; }
        else if (r!=PVR_CCB_AGAIN) return fail(s,PVR_CCCB_QUEUE);
        break;
    }
    case PVR_CCCB_WAIT: {
        /* Upstream sends the KICK without a return slot
         * (pvr_cccb_send_kccb_kick) and the open firmware writes no return
         * word for it: the KICK is accepted once the firmware has consumed it
         * (status 0), or with a return word of 1. */
        enum pvr_ccb_result r=pvr_ccb_settle(s->queue,s->token,&s->status);
        if (r==PVR_CCB_OK) {
            if (s->status>1) return fail(s,PVR_CCCB_COMMAND);
            s->phase=PVR_CCCB_IDLE;
        } else if (r!=PVR_CCB_AGAIN) return fail(s,PVR_CCCB_QUEUE);
        break;
    }
    default: return PVR_CCCB_INVALID;
    }
    if (!clock_now(s,&now)) return PVR_CCCB_FAULT;
    return s->phase==PVR_CCCB_IDLE ? PVR_CCCB_OK : PVR_CCCB_AGAIN;
}
enum pvr_cccb_result pvr_cccb_abort(struct pvr_cccb *s)
{
    if (!s || s->phase==PVR_CCCB_NEW) return PVR_CCCB_INVALID;
    if (s->phase==PVR_CCCB_FAILED) return PVR_CCCB_FAULT;
    return fail(s,PVR_CCCB_QUEUE);
}
