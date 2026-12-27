#include "a733_pins.h"
#include "a733_range.h"

static int in_time(struct a733_pins *m, uint64_t deadline)
{
    uint64_t now;
    if (!m->operations.now(m->cookie, &now) || now < m->last_time) return 0;
    m->last_time = now;
    return now < deadline;
}
static enum a733_pins_result enter(struct a733_pins *m, uint64_t deadline)
{
    if (!m || !m->initialized) return A733_PINS_INVALID;
    uint64_t before;
    if (!m->operations.now(m->cookie, &before) || before >= deadline ||
        !m->operations.enter(m->cookie, deadline)) return A733_PINS_BUSY;
    /* last_time belongs to the shared lock. Another operation may have run
     * between our first clock read and admission. */
    if (before > m->last_time) m->last_time = before;
    if (!in_time(m, deadline)) { m->operations.leave(m->cookie); return A733_PINS_BUSY; }
    return A733_PINS_OK;
}
static enum a733_pins_result leave(struct a733_pins *m, enum a733_pins_result result)
{ m->operations.leave(m->cookie); return result; }
#define DEBOUNCE_MASK UINT32_C(0x71)
static uintptr_t bank_base(unsigned b)
{ return b<A733_PIN_L ? A733_PINS_BASE+0x80+b*0x80 : A733_PINS_R_BASE+(b-A733_PIN_L)*0x30; }
static uintptr_t irq_base(unsigned b)
{ return b<A733_PIN_L ? bank_base(b)+0x40 : A733_PINS_R_BASE+0x200+(b-A733_PIN_L)*0x20; }
/* The state of the lease's pins is uncertain: they stay reserved, and every later operation on the lease is refused. Other
 * leases go on, since every write here keeps the fields and levels of pins it does not own. */
static enum a733_pins_result fault(struct a733_pins *m,const uint32_t masks[A733_PIN_BANKS])
{
    for (unsigned b=1;b<A733_PIN_BANKS;++b)
        for (uint32_t mask=masks[b];mask;mask&=mask-1) m->pins[b][__builtin_ctz(mask)].failed=1;
    return A733_PINS_RECOVERY;
}
static int failed(const struct a733_pins *m,const uint32_t masks[A733_PIN_BANKS])
{
    for (unsigned b=1;b<A733_PIN_BANKS;++b)
        for (uint32_t mask=masks[b];mask;mask&=mask-1) if (m->pins[b][__builtin_ctz(mask)].failed) return 1;
    return 0;
}
static int rd(struct a733_pins *m, uintptr_t a, uint32_t *v)
{ return m->operations.read(m->cookie,a,v); }
static int empty_banked(const struct a733_pin_lease_banked *h)
{
    if (h->id || h->owner) return 0;
    for (unsigned b=0;b<A733_PIN_BANKS;++b) if (h->masks[b]) return 0;
    return 1;
}
static size_t pin_count(const uint32_t masks[A733_PIN_BANKS])
{
    size_t count=0;
    for (unsigned b=1;b<A733_PIN_BANKS;++b)
        for (uint32_t mask=masks[b];mask;mask&=mask-1) ++count;
    return count;
}
int a733_pins_init_banks(struct a733_pins *m,const struct a733_pins_operations *ops,
    void *cookie,const struct a733_pin_handoff *h)
{
    if (!m || m->initialized || !ops || !ops->enter || !ops->leave || !ops->now ||
        !ops->read || !ops->write || !h || (h->irq_banks & ~UINT32_C(0x1ffe)) ||
        a733_ranges_overlap_or_wrap(m,sizeof(*m),h,sizeof(*h))) return 0;
    uint32_t any=0;
    for (unsigned b=0;b<A733_PIN_BANKS;++b) {
        if (h->authorized[b] & ~a733_pin_bank_mask(b)) return 0;
        any |= h->authorized[b];
    }
    if (!any) return 0;
    for (unsigned i=0;i<2;++i) {
        const struct a733_pin_latch_handoff *l=&h->latch[i];
        if (!l->identity && !l->owner && !l->known_mask && !l->value) continue;
        uint32_t valid=a733_pin_bank_mask(A733_PIN_L+i);
        if (!l->identity || !l->owner || (l->value & ~l->known_mask) ||
            (l->known_mask && l->known_mask!=valid)) return 0;
    }
    /* The caller supplies zero-initialized private storage, as for the PB API. */
    m->operations=*ops; m->cookie=cookie; m->handoff=*h;
    for (unsigned i=0;i<2;++i) {
        m->banks[A733_PIN_L+i].latch=h->latch[i].value;
    }
    m->authorized_count=(unsigned)pin_count(h->authorized);
    m->next_id=1; m->initialized=1;
    return 1;
}
/* banked selects the token format: 1 for bank-qualified, 0 for PB leases. */
static int match_kind(struct a733_pins *m,const struct a733_pin_lease_banked *h,unsigned banked)
{
    if (!h || !h->id || !h->owner || h->masks[0]) return 0;
    uint32_t any=0;
    for (unsigned b=1;b<A733_PIN_BANKS;++b) {
        uint32_t found=0;
        for (unsigned p=0;p<32;++p)
            if (m->pins[b][p].id==h->id && m->pins[b][p].owner==h->owner) {
                if (m->pins[b][p].banked!=banked) return 0;
                found|=1u<<p;
            }
        if (found!=h->masks[b] || (found & ~m->handoff.authorized[b])) return 0;
        any|=found;
    }
    return any!=0;
}
static int match_banked(struct a733_pins *m,const struct a733_pin_lease_banked *h)
{ return match_kind(m,h,1); }
static enum a733_pins_result field_match(struct a733_pins *m,uintptr_t a,
    unsigned shift,uint32_t mask,uint32_t expected,uint64_t deadline)
{
    uint32_t v;
    if (!in_time(m,deadline)) return A733_PINS_BUSY;
    if (!rd(m,a,&v)) return A733_PINS_RECOVERY;
    return ((v>>shift)&mask)==expected ? A733_PINS_OK : A733_PINS_CONFLICT;
}
static enum a733_pins_result config_match(struct a733_pins *m,unsigned b,unsigned p,
    struct a733_pin_config c,uint64_t deadline)
{
    struct a733_pin_fields f;
    if (!a733_pin_fields_banked(b,p,&f)) return A733_PINS_INVALID;
    enum a733_pins_result r=field_match(m,f.mux_address,f.mux_shift,15,c.function,deadline);
    if (r==A733_PINS_OK) r=field_match(m,f.drive_address,f.drive_shift,15,c.drive,deadline);
    if (r==A733_PINS_OK) r=field_match(m,f.pull_address,f.pull_shift,3,c.pull,deadline);
    return r;
}
/* The pin's present mux, drive and pull fields. */
static enum a733_pins_result present(struct a733_pins *m,unsigned b,unsigned p,
    struct a733_pin_config *c,uint64_t deadline)
{
    struct a733_pin_fields f; uint32_t mux,drive,pull;
    if (!a733_pin_fields_banked(b,p,&f)) return A733_PINS_INVALID;
    if (!in_time(m,deadline)) return A733_PINS_BUSY;
    if (!rd(m,f.mux_address,&mux) || !rd(m,f.drive_address,&drive) || !rd(m,f.pull_address,&pull)) return A733_PINS_RECOVERY;
    *c=(struct a733_pin_config){(uint8_t)((mux>>f.mux_shift)&15),(uint8_t)((pull>>f.pull_shift)&3),
        (uint8_t)((drive>>f.drive_shift)&15)};
    return A733_PINS_OK;
}
/* All changed words preserve their unowned fields. A failed or late write
 * retains the complete lease; no restoration follows uncertainty. expected is
 * the field as this manager read it under the same lock or last wrote it, so a
 * mismatch means a writer outside the shared lock changed it: the pin's state
 * is then unknown, not merely inherited. */
static enum a733_pins_result rmw(struct a733_pins *m,uintptr_t a,uint32_t mask,
    uint32_t expected,uint32_t bits,uint64_t deadline,unsigned *attempted)
{
    uint32_t before,after;
    if (!in_time(m,deadline)) return *attempted ? A733_PINS_RECOVERY : A733_PINS_BUSY;
    if (!rd(m,a,&before) || (before&mask)!=expected) return A733_PINS_RECOVERY;
    uint32_t value=(before&~mask)|bits;
    if (!in_time(m,deadline)) return *attempted ? A733_PINS_RECOVERY : A733_PINS_BUSY;
    if (value==before) return A733_PINS_OK;
    *attempted=1;
    if (!m->operations.write(m->cookie,a,value) || !rd(m,a,&after) || after!=value ||
        !in_time(m,deadline)) return A733_PINS_RECOVERY;
    return A733_PINS_OK;
}
static enum a733_pins_result put_before(struct a733_pins *m,uintptr_t a,uint32_t bits,
    uint64_t start_before,uint64_t deadline,unsigned *attempted)
{
    if (!in_time(m,*attempted ? deadline : start_before)) return *attempted ? A733_PINS_RECOVERY : A733_PINS_BUSY;
    *attempted=1;
    if (!m->operations.write(m->cookie,a,bits) || !in_time(m,deadline)) return A733_PINS_RECOVERY;
    return A733_PINS_OK;
}
static enum a733_pins_result put(struct a733_pins *m,uintptr_t a,uint32_t bits,
    uint64_t deadline,unsigned *attempted)
{ return put_before(m,a,bits,deadline,deadline,attempted); }
/* L and M have no set and clear registers, so a level is written with its whole bank. The data register gives back the
 * level software wrote for each GPIO output; for any other pin it gives the line, so the record keeps what was last
 * written there. The write then changes only the levels it is asked to. */
static enum a733_pins_result read_latch(struct a733_pins *m,unsigned b,uint64_t deadline)
{
    uint32_t outputs=0,v,valid=a733_pin_bank_mask(b);
    for (unsigned group=0;group<4;++group) if (valid&(UINT32_C(0xff)<<(group*8))) {
        if (!in_time(m,deadline)) return A733_PINS_BUSY;
        if (!rd(m,bank_base(b)+group*4,&v)) return A733_PINS_RECOVERY;
        for (unsigned i=0;i<8;++i)
            if (((v>>(i*4))&15)==1) outputs|=(1u<<(group*8+i))&valid;
    }
    if (!in_time(m,deadline)) return A733_PINS_BUSY;
    if (!rd(m,bank_base(b)+0x10,&v)) return A733_PINS_RECOVERY;
    m->banks[b].latch=(m->banks[b].latch&~outputs)|(v&outputs);
    return in_time(m,deadline) ? A733_PINS_OK : A733_PINS_BUSY;
}
static enum a733_pins_result output_latch(struct a733_pins *m,unsigned b,uint32_t mask,
    uint32_t levels,uint64_t start_before,uint64_t deadline,unsigned *attempted)
{
    enum a733_pins_result r;
    if (b<A733_PIN_L) {
        /* Clear and set only owned bits. The final mux selection follows both. */
        if (mask&~levels) {
            r=put_before(m,bank_base(b)+0x18,mask&~levels,start_before,deadline,attempted);
            if (r!=A733_PINS_OK) return r;
        }
        if (levels) return put_before(m,bank_base(b)+0x14,levels,start_before,deadline,attempted);
        return A733_PINS_OK;
    }
    if (!m->handoff.latch[b-A733_PIN_L].identity) return A733_PINS_INVALID;
    r=read_latch(m,b,start_before);
    if (r!=A733_PINS_OK) return *attempted ? A733_PINS_RECOVERY : r;
    uint32_t value=(m->banks[b].latch&~mask)|levels;
    r=put_before(m,bank_base(b)+0x10,value,start_before,deadline,attempted);
    /* Preserve the intended full-bank value even if the write is uncertain. */
    if (*attempted) m->banks[b].latch=value;
    return r;
}
static uint16_t uart_routes(unsigned b,unsigned p,struct a733_pin_config c)
{
    unsigned route=a733_pin_descriptor(b,p)->uart[c.function];
    return route ? (uint16_t)(1u<<route) : 0;
}
/* Route sets come from the manual's signal assignments. Pin adjacency does
 * not establish a route: PF2/PF4 are a pair, while PM2..PM5 contain two pairs. */
static int route_group(unsigned groups[10],unsigned b,unsigned p,struct a733_pin_config c)
{
    const struct a733_pin_descriptor *d=a733_pin_descriptor(b,p);
    unsigned uart=d->uart[c.function],group=d->uart_group[c.function];
    if (!uart) return 1;
    if (!group || (groups[uart] && groups[uart]!=group)) return 0;
    groups[uart]=group;
    return 1;
}
static enum a733_pins_result verify_pin(struct a733_pins *m,unsigned b,unsigned p,uint64_t deadline)
{
    struct a733_pin_state *s=&m->pins[b][p];
    enum a733_pins_result r=config_match(m,b,p,s->current,deadline);
    if (r!=A733_PINS_OK) return r;
    r=field_match(m,irq_base(b)+0x10,p,1,s->irq_enabled,deadline);
    if (r!=A733_PINS_OK) return r;
    if (s->current.function==14) {
        r=field_match(m,irq_base(b)+(p/8)*4,(p%8)*4,15,s->current_irq,deadline);
        if (r==A733_PINS_OK) r=field_match(m,irq_base(b)+0x18,0,DEBOUNCE_MASK,m->banks[b].debounce,deadline);
    } else if (s->current.function==1) {
        r=field_match(m,bank_base(b)+0x10,p,1,s->current_output,deadline);
    }
    return r;
}
static enum a733_pins_result checked(struct a733_pins *m,const uint32_t masks[A733_PIN_BANKS],enum a733_pins_result r)
{ return r==A733_PINS_OK || r==A733_PINS_BUSY ? r : fault(m,masks); }
/* Plan records are private to the call and carry everything needed for restore. */
struct expanded_plan {
    uint8_t b,p;
    struct a733_pin_config old,target;
    uint8_t output,old_irq,irq,old_output;
};
/* The handoff carries one 32-bit mask per bank. Bank A is absent.
 * Using that extent gives the compiler a bound for native task stacks. */
enum { EXPANDED_PIN_CAPACITY = (A733_PIN_BANKS - 1u) * 32u };
static enum a733_pins_result apply_expanded(struct a733_pins *m,const struct expanded_plan *plan,
    size_t count,const uint32_t *deb_old,const uint32_t *deb_new,uint32_t deb_banks,
    uint64_t deadline,unsigned *attempted)
{
    enum a733_pins_result r;
    for (size_t i=0;i<count;++i) {
        const struct expanded_plan *q=&plan[i]; struct a733_pin_fields f;
        a733_pin_fields_banked(q->b,q->p,&f);
        r=rmw(m,f.mux_address,15u<<f.mux_shift,(uint32_t)q->old.function<<f.mux_shift,
              15u<<f.mux_shift,deadline,attempted);
        if (r!=A733_PINS_OK) return r;
    }
    for (size_t i=0;i<count;++i) {
        const struct expanded_plan *q=&plan[i]; struct a733_pin_fields f;
        a733_pin_fields_banked(q->b,q->p,&f);
        r=rmw(m,f.drive_address,15u<<f.drive_shift,(uint32_t)q->old.drive<<f.drive_shift,
              (uint32_t)q->target.drive<<f.drive_shift,deadline,attempted);
        if (r!=A733_PINS_OK) return r;
        r=rmw(m,f.pull_address,3u<<f.pull_shift,(uint32_t)q->old.pull<<f.pull_shift,
              (uint32_t)q->target.pull<<f.pull_shift,deadline,attempted);
        if (r!=A733_PINS_OK) return r;
        if (q->old.function==14 || q->target.function==14) {
            unsigned shift=(q->p%8)*4;
            r=rmw(m,irq_base(q->b)+(q->p/8)*4,15u<<shift,(uint32_t)q->old_irq<<shift,
                  (uint32_t)q->irq<<shift,deadline,attempted);
            if (r!=A733_PINS_OK) return r;
        }
    }
    for (unsigned b=1;b<A733_PIN_BANKS;++b) if (deb_banks&(1u<<b)) {
        r=rmw(m,irq_base(b)+0x18,DEBOUNCE_MASK,deb_old[b],deb_new[b],deadline,attempted);
        if (r!=A733_PINS_OK) return r;
    }
    for (size_t i=0;i<count;++i) if (plan[i].target.function==1) {
        const struct expanded_plan *q=&plan[i];
        r=output_latch(m,q->b,1u<<q->p,(uint32_t)q->output<<q->p,deadline,deadline,attempted);
        if (r!=A733_PINS_OK) return r;
    }
    for (size_t i=0;i<count;++i) {
        const struct expanded_plan *q=&plan[i]; struct a733_pin_fields f;
        a733_pin_fields_banked(q->b,q->p,&f);
        r=rmw(m,f.mux_address,15u<<f.mux_shift,15u<<f.mux_shift,
              (uint32_t)q->target.function<<f.mux_shift,deadline,attempted);
        if (r!=A733_PINS_OK) return r;
        if (q->target.function==1) {
            r=field_match(m,bank_base(q->b)+0x10,q->p,1,q->output,deadline);
            if (r!=A733_PINS_OK) return *attempted ? A733_PINS_RECOVERY : r;
        }
    }
    return in_time(m,deadline) ? A733_PINS_OK : (*attempted ? A733_PINS_RECOVERY : A733_PINS_BUSY);
}
static enum a733_pins_result acquire_banked(struct a733_pins *m,uint64_t owner,
    const struct a733_pin_request_banked *r,size_t count,
    const struct a733_pin_output_condition *condition,
    struct a733_pin_lease_banked *out,uint64_t deadline,unsigned banked)
{
    if (!m || !m->initialized || !r || !out || !owner || !count || count>m->authorized_count || !empty_banked(out) ||
        a733_ranges_overlap_or_wrap(m,sizeof(*m),r,count*sizeof(*r)) || a733_ranges_overlap_or_wrap(m,sizeof(*m),out,sizeof(*out)) ||
        a733_ranges_overlap_or_wrap(out,sizeof(*out),r,count*sizeof(*r))) return A733_PINS_INVALID;
    struct a733_pin_output_condition expected={0};
    if (condition) {
        if (a733_ranges_overlap_or_wrap(condition,sizeof(*condition),m,sizeof(*m)) ||
            a733_ranges_overlap_or_wrap(condition,sizeof(*condition),r,count*sizeof(*r)) ||
            a733_ranges_overlap_or_wrap(condition,sizeof(*condition),out,sizeof(*out))) return A733_PINS_INVALID;
        expected=*condition;
        uint32_t any=0;
        for (unsigned b=0;b<A733_PIN_BANKS;++b) {
            if (expected.levels[b]&~expected.masks[b]) return A733_PINS_INVALID;
            any|=expected.masks[b];
        }
        if (!any) return A733_PINS_INVALID;
    }
    struct expanded_plan plan[EXPANDED_PIN_CAPACITY];
    uint32_t masks[A733_PIN_BANKS]={0},irqs[A733_PIN_BANKS]={0};
    uint32_t deb_old[A733_PIN_BANKS]={0},deb_new[A733_PIN_BANKS]={0},deb_banks=0,stale[A733_PIN_BANKS]={0};
    unsigned new_groups[10]={0};
    for (size_t i=0;i<count;++i) {
        unsigned b=r[i].bank,p=r[i].pin;
        if (!(m->handoff.authorized[b]&(1u<<p)) ||
            !a733_pin_config_valid_banked(b,p,r[i].desired) ||
            (masks[b]&(1u<<p)) || r[i].output_value>1 ||
            (r[i].desired.function!=1 && r[i].output_value) ||
            (r[i].desired.function!=14 && (r[i].irq_mode || r[i].debounce)) ||
            r[i].irq_mode>4 || (r[i].debounce & ~DEBOUNCE_MASK)) return A733_PINS_INVALID;
        if (!route_group(new_groups,b,p,r[i].desired)) return A733_PINS_INVALID;
        if ((expected.masks[b]&(1u<<p)) && r[i].desired.function!=1) return A733_PINS_INVALID;
        masks[b]|=1u<<p;
        plan[i]=(struct expanded_plan){.b=b,.p=p,.target=r[i].desired,
            .output=r[i].output_value,.irq=r[i].irq_mode};
        if (r[i].desired.function==14) {
            if (irqs[b] && deb_new[b]!=r[i].debounce) return A733_PINS_INVALID;
            irqs[b]|=1u<<p; deb_new[b]=r[i].debounce;
        }
    }
    for (unsigned b=0;b<A733_PIN_BANKS;++b)
        if (expected.masks[b]&~masks[b]) return A733_PINS_INVALID;
    enum a733_pins_result result=enter(m,deadline);
    if (result!=A733_PINS_OK) return result;
    if (!m->next_id) return leave(m,A733_PINS_INVALID);
    /* Each pin starts from what it holds now, read under the shared lock: that is what the lease restores at release.
     * Whatever a boot stage left in a pin that no lease holds is replaced; only another lease is a conflict. */
    uint16_t routes=0;
    for (size_t i=0;i<count;++i) {
        struct expanded_plan *q=&plan[i];
        result=present(m,q->b,q->p,&q->old,deadline);
        if (result!=A733_PINS_OK) return leave(m,result);
        routes|=uart_routes(q->b,q->p,q->old)|uart_routes(q->b,q->p,q->target);
    }
    for (unsigned b=1;b<A733_PIN_BANKS;++b) {
        if (irqs[b] && !(m->handoff.irq_banks&(1u<<b))) return leave(m,A733_PINS_INVALID);
        for (unsigned p=0;p<32;++p) if (m->pins[b][p].id) {
            struct a733_pin_state *s=&m->pins[b][p];
            if ((masks[b]&(1u<<p)) || (routes&(uart_routes(b,p,s->initial)|uart_routes(b,p,s->current))))
                return leave(m,A733_PINS_CONFLICT);
        }
        if (!masks[b]) continue;
        uint32_t enabled;
        if (!in_time(m,deadline)) return leave(m,A733_PINS_BUSY);
        if (!rd(m,irq_base(b)+0x10,&enabled)) return leave(m,A733_PINS_RECOVERY);
        /* An interrupt enable that no lease holds is what an earlier boot stage left: on a requested pin, and, in a
         * bank whose interrupts the handoff gives this manager, on any pin no lease holds as an interrupt. The write
         * phase disables those lines. */
        stale[b]=enabled&(masks[b]|(irqs[b] ? ~m->banks[b].irq_pins : 0));
        if (irqs[b]) {
            uint32_t deb;
            if (!rd(m,irq_base(b)+0x18,&deb)) return leave(m,A733_PINS_RECOVERY);
            if (m->banks[b].irq_pins) {
                /* Kept: the debounce register is one per bank and times the interrupts other leases hold there. */
                if ((deb&DEBOUNCE_MASK)!=m->banks[b].debounce || deb_new[b]!=m->banks[b].debounce) return leave(m,A733_PINS_CONFLICT);
            } else { deb_old[b]=deb&DEBOUNCE_MASK; deb_banks|=1u<<b; }
        }
    }
    for (size_t i=0;i<count;++i) {
        struct expanded_plan *q=&plan[i];
        if (q->b>=A733_PIN_L && (q->old.function==1 || q->target.function==1) &&
            !m->handoff.latch[q->b-A733_PIN_L].identity) return leave(m,A733_PINS_INVALID);
        uint32_t value;
        if ((expected.masks[q->b]&(1u<<q->p)) && q->old.function!=1) return leave(m,A733_PINS_CONFLICT);
        if (q->old.function==1) {
            if (!rd(m,bank_base(q->b)+0x10,&value)) return leave(m,A733_PINS_RECOVERY);
            q->old_output=(value>>q->p)&1;
            if ((expected.masks[q->b]&(1u<<q->p)) &&
                q->old_output!=((expected.levels[q->b]>>q->p)&1)) return leave(m,A733_PINS_CONFLICT);
        }
        if (q->old.function==14 || q->target.function==14) {
            if (!rd(m,irq_base(q->b)+(q->p/8)*4,&value)) return leave(m,A733_PINS_RECOVERY);
            q->old_irq=(value>>((q->p%8)*4))&15;
        }
    }
    if (!in_time(m,deadline)) return leave(m,A733_PINS_BUSY);
    out->id=m->next_id++; out->owner=owner;
    for (unsigned b=1;b<A733_PIN_BANKS;++b) out->masks[b]=masks[b];
    for (size_t i=0;i<count;++i) {
        struct expanded_plan *q=&plan[i];
        m->pins[q->b][q->p]=(struct a733_pin_state){.id=out->id,.owner=owner,
            .initial=q->old,.current=q->target,.initial_output=q->old_output,.current_output=q->output,
            .initial_irq=q->old_irq,.current_irq=q->irq,.banked=(uint8_t)banked};
    }
    unsigned attempted=0;
    /* Before any pin changes function: disable the stale lines, then clear the requested interrupt pins' pending
     * latches (write 1 to clear, as a733_pins_irq_ack), so the lease's first enable sees only its own events. */
    result=A733_PINS_OK;
    for (unsigned b=1;b<A733_PIN_BANKS && result==A733_PINS_OK;++b) {
        if (stale[b]) result=rmw(m,irq_base(b)+0x10,stale[b],stale[b],0,deadline,&attempted);
        if (result==A733_PINS_OK && irqs[b]) result=put(m,irq_base(b)+0x14,irqs[b],deadline,&attempted);
    }
    if (result==A733_PINS_OK) result=apply_expanded(m,plan,count,deb_old,deb_new,deb_banks,deadline,&attempted);
    if (result==A733_PINS_BUSY) {
        for (size_t i=0;i<count;++i) m->pins[plan[i].b][plan[i].p]=(struct a733_pin_state){0};
        *out=(struct a733_pin_lease_banked){0};
        return leave(m,result);
    }
    /* These reservations remain authoritative on uncertain configuration. */
    for (unsigned b=1;b<A733_PIN_BANKS;++b) if (irqs[b]) {
        if (deb_banks&(1u<<b)) { m->banks[b].initial_debounce=deb_old[b]; m->banks[b].debounce=deb_new[b]; }
        m->banks[b].irq_pins|=irqs[b];
    }
    return leave(m,result==A733_PINS_OK ? result : fault(m,masks));
}
enum a733_pins_result a733_pins_acquire_banked(struct a733_pins *m,uint64_t owner,
    const struct a733_pin_request_banked *r,size_t count,struct a733_pin_lease_banked *out,uint64_t deadline)
{
    return acquire_banked(m,owner,r,count,0,out,deadline,1);
}
enum a733_pins_result a733_pins_acquire_banked_checked(struct a733_pins *m,uint64_t owner,
    const struct a733_pin_request_banked *r,size_t count,
    const struct a733_pin_output_condition *condition,
    struct a733_pin_lease_banked *out,uint64_t deadline)
{
    if (!condition) return A733_PINS_INVALID;
    return acquire_banked(m,owner,r,count,condition,out,deadline,1);
}
/* An input read accepts a GPIO input or an EINT pin. The data register reports an EINT pin's level without a mux
 * change: the vendor GPIO read remuxes to input only for a controller that sets irq_read_needs_mux
 * (pinctrl-sunxi.c, sunxi_pinctrl_gpio_get), and neither A733 controller description sets it
 * (pinctrl-sun60iw2.c, pinctrl-sun60iw2-r.c). */
#define READABLE 16u
static enum a733_pins_result subset_kind(struct a733_pins *m,const struct a733_pin_lease_banked *h,
    unsigned b,uint32_t mask,unsigned function,uint64_t deadline,unsigned banked)
{
    if (!match_kind(m,h,banked)) return A733_PINS_CONFLICT;
    if (failed(m,h->masks)) return A733_PINS_RECOVERY;
    if (!b || b>=A733_PIN_BANKS || !mask || (mask&~h->masks[b])) return A733_PINS_INVALID;
    for (unsigned p=0;p<32;++p) if (mask&(1u<<p)) {
        const unsigned f=m->pins[b][p].current.function;
        if (function==READABLE ? f!=0 && f!=14 : f!=function) return A733_PINS_INVALID;
        enum a733_pins_result r=verify_pin(m,b,p,deadline);
        if (r!=A733_PINS_OK) return checked(m,h->masks,r);
    }
    return A733_PINS_OK;
}
static enum a733_pins_result subset(struct a733_pins *m,const struct a733_pin_lease_banked *h,
    unsigned b,uint32_t mask,unsigned function,uint64_t deadline)
{ return subset_kind(m,h,b,mask,function,deadline,1); }
static enum a733_pins_result release(struct a733_pins *m,
    struct a733_pin_lease_banked *h,uint64_t deadline,unsigned banked)
{
    enum a733_pins_result result=enter(m,deadline);
    if (result!=A733_PINS_OK) return result;
    if (!match_kind(m,h,banked)) return leave(m,A733_PINS_CONFLICT);
    if (failed(m,h->masks)) return leave(m,A733_PINS_RECOVERY);
    struct expanded_plan plan[EXPANDED_PIN_CAPACITY];
    size_t count=0;
    uint32_t deb_old[A733_PIN_BANKS]={0},deb_new[A733_PIN_BANKS]={0},deb_banks=0;
    uint32_t irqs[A733_PIN_BANKS]={0},enabled[A733_PIN_BANKS]={0};
    for (unsigned b=1;b<A733_PIN_BANKS;++b) for (unsigned p=0;p<32;++p) if (h->masks[b]&(1u<<p)) {
        result=verify_pin(m,b,p,deadline);
        if (result!=A733_PINS_OK) return leave(m,checked(m,h->masks,result));
        struct a733_pin_state *s=&m->pins[b][p];
        plan[count++]=(struct expanded_plan){.b=b,.p=p,.old=s->current,.target=s->initial,
            .output=s->initial_output,.old_irq=s->current_irq,.irq=s->initial_irq};
        if (s->current.function==14) {
            irqs[b]|=1u<<p;
            if (s->irq_enabled) enabled[b]|=1u<<p;
        }
    }
    for (unsigned b=1;b<A733_PIN_BANKS;++b) if (irqs[b]==m->banks[b].irq_pins && irqs[b]) {
        /* The bank-wide handoff excludes unmanaged interrupt clients. Verify
         * this again before restoring their common debounce configuration. */
        uint32_t v;
        if (!in_time(m,deadline)) return leave(m,A733_PINS_BUSY);
        if (!rd(m,irq_base(b)+0x10,&v) || (v&~irqs[b])) return leave(m,fault(m,h->masks));
        deb_old[b]=m->banks[b].debounce; deb_new[b]=m->banks[b].initial_debounce; deb_banks|=1u<<b;
    }
    unsigned attempted=0;
    for (unsigned b=1;b<A733_PIN_BANKS;++b) if (irqs[b]) {
        result=rmw(m,irq_base(b)+0x10,irqs[b],enabled[b],0,deadline,&attempted);
        if (result!=A733_PINS_OK) return leave(m,result==A733_PINS_BUSY ? result : fault(m,h->masks));
        /* Quiescent release owns these lines, including their pending latches. */
        result=put(m,irq_base(b)+0x14,irqs[b],deadline,&attempted);
        if (result!=A733_PINS_OK) return leave(m,fault(m,h->masks));
    }
    result=apply_expanded(m,plan,count,deb_old,deb_new,deb_banks,deadline,&attempted);
    if (result!=A733_PINS_OK) return leave(m,result==A733_PINS_BUSY ? result : fault(m,h->masks));
    for (size_t i=0;i<count;++i) m->pins[plan[i].b][plan[i].p]=(struct a733_pin_state){0};
    for (unsigned b=1;b<A733_PIN_BANKS;++b) m->banks[b].irq_pins&=~irqs[b];
    *h=(struct a733_pin_lease_banked){0};
    return leave(m,A733_PINS_OK);
}
enum a733_pins_result a733_pins_release_banked(struct a733_pins *m,
    struct a733_pin_lease_banked *h,unsigned quiescent,uint64_t deadline)
{
    if (!m || !h || quiescent!=1 || a733_ranges_overlap_or_wrap(m,sizeof(*m),h,sizeof(*h))) return A733_PINS_INVALID;
    return release(m,h,deadline,1);
}
static int observation_arguments(struct a733_pins *m,const struct a733_pin_lease_banked *h,uint32_t *out)
{
    return m && h && out && !a733_ranges_overlap_or_wrap(m,sizeof(*m),out,sizeof(*out)) && !a733_ranges_overlap_or_wrap(h,sizeof(*h),out,sizeof(*out));
}
static enum a733_pins_result read_inputs(struct a733_pins *m,
    const struct a733_pin_lease_banked *h,unsigned b,uint32_t mask,uint32_t *levels,
    uint64_t deadline,unsigned banked)
{
    enum a733_pins_result r=enter(m,deadline);
    if (r!=A733_PINS_OK) return r;
    r=subset_kind(m,h,b,mask,READABLE,deadline,banked);
    if (r!=A733_PINS_OK) return leave(m,r);
    uint32_t value;
    if (!in_time(m,deadline)) return leave(m,A733_PINS_BUSY);
    if (!rd(m,bank_base(b)+0x10,&value)) return leave(m,fault(m,h->masks));
    if (!in_time(m,deadline)) return leave(m,A733_PINS_BUSY);
    *levels=value&mask;
    return leave(m,A733_PINS_OK);
}
enum a733_pins_result a733_pins_read_inputs_banked(struct a733_pins *m,
    const struct a733_pin_lease_banked *h,unsigned b,uint32_t mask,uint32_t *levels,uint64_t deadline)
{
    if (!observation_arguments(m,h,levels)) return A733_PINS_INVALID;
    return read_inputs(m,h,b,mask,levels,deadline,1);
}
enum a733_pins_result a733_pins_write_outputs(struct a733_pins *m,
    const struct a733_pin_lease_banked *h,unsigned b,uint32_t mask,uint32_t levels,uint64_t deadline)
{ return a733_pins_write_outputs_before(m,h,b,mask,levels,deadline,deadline); }
enum a733_pins_result a733_pins_write_outputs_before(struct a733_pins *m,
    const struct a733_pin_lease_banked *h,unsigned b,uint32_t mask,uint32_t levels,
    uint64_t start_before,uint64_t deadline)
{
    if (!m || !h || (levels&~mask) || start_before>deadline) return A733_PINS_INVALID;
    enum a733_pins_result r=enter(m,start_before);
    if (r!=A733_PINS_OK) return r;
    r=subset(m,h,b,mask,1,start_before);
    if (r!=A733_PINS_OK) return leave(m,r);
    unsigned attempted=0;
    r=output_latch(m,b,mask,levels,start_before,deadline,&attempted);
    if (r!=A733_PINS_OK) return leave(m,r==A733_PINS_BUSY ? r : fault(m,h->masks));
    uint32_t v;
    if (!rd(m,bank_base(b)+0x10,&v) || (v&mask)!=levels || !in_time(m,deadline)) return leave(m,fault(m,h->masks));
    for (unsigned p=0;p<32;++p) if (mask&(1u<<p)) m->pins[b][p].current_output=(levels>>p)&1;
    return leave(m,A733_PINS_OK);
}
/* Change the pull of one leased input or interrupt pin, keeping the manager's record of the pin in step: a pull written behind the
 * manager's back fails the verification of the pin at release, which fails the lease. */
enum a733_pins_result a733_pins_set_pull_banked(struct a733_pins *m,const struct a733_pin_lease_banked *h,
    unsigned b,unsigned p,unsigned pull,uint64_t deadline)
{
    if (!m || !h || p>=32 || pull>2) return A733_PINS_INVALID;
    enum a733_pins_result r=enter(m,deadline);
    if (r!=A733_PINS_OK) return r;
    r=subset_kind(m,h,b,UINT32_C(1)<<p,READABLE,deadline,1);
    if (r!=A733_PINS_OK) return leave(m,r);
    struct a733_pin_fields f;
    if (!a733_pin_fields_banked(b,p,&f)) return leave(m,A733_PINS_INVALID);
    struct a733_pin_state *s=&m->pins[b][p];
    unsigned attempted=0;
    r=rmw(m,f.pull_address,3u<<f.pull_shift,(uint32_t)s->current.pull<<f.pull_shift,(uint32_t)pull<<f.pull_shift,deadline,&attempted);
    if (r!=A733_PINS_OK) return leave(m,r==A733_PINS_BUSY ? r : fault(m,h->masks));
    s->current.pull=(uint8_t)pull;
    return leave(m,A733_PINS_OK);
}
enum a733_pins_result a733_pins_irq_enable(struct a733_pins *m,
    const struct a733_pin_lease_banked *h,unsigned b,uint32_t mask,unsigned enable,uint64_t deadline)
{
    if (!m || !h || enable>1) return A733_PINS_INVALID;
    enum a733_pins_result r=enter(m,deadline);
    if (r!=A733_PINS_OK) return r;
    r=subset(m,h,b,mask,14,deadline);
    if (r!=A733_PINS_OK) return leave(m,r);
    uint32_t expected=0;
    for (unsigned p=0;p<32;++p) if ((mask&(1u<<p)) && m->pins[b][p].irq_enabled) expected|=1u<<p;
    unsigned attempted=0;
    r=rmw(m,irq_base(b)+0x10,mask,expected,enable ? mask : 0,deadline,&attempted);
    if (r!=A733_PINS_OK) return leave(m,r==A733_PINS_BUSY ? r : fault(m,h->masks));
    for (unsigned p=0;p<32;++p) if (mask&(1u<<p)) m->pins[b][p].irq_enabled=enable;
    return leave(m,A733_PINS_OK);
}
enum a733_pins_result a733_pins_irq_pending(struct a733_pins *m,
    const struct a733_pin_lease_banked *h,unsigned b,uint32_t mask,uint32_t *pending,uint64_t deadline)
{
    if (!observation_arguments(m,h,pending)) return A733_PINS_INVALID;
    enum a733_pins_result r=enter(m,deadline);
    if (r!=A733_PINS_OK) return r;
    r=subset(m,h,b,mask,14,deadline);
    if (r!=A733_PINS_OK) return leave(m,r);
    uint32_t v;
    if (!in_time(m,deadline)) return leave(m,A733_PINS_BUSY);
    if (!rd(m,irq_base(b)+0x14,&v)) return leave(m,fault(m,h->masks));
    if (!in_time(m,deadline)) return leave(m,A733_PINS_BUSY);
    *pending=v&mask;
    return leave(m,A733_PINS_OK);
}
enum a733_pins_result a733_pins_irq_ack(struct a733_pins *m,
    const struct a733_pin_lease_banked *h,unsigned b,uint32_t mask,uint64_t deadline)
{
    if (!m || !h) return A733_PINS_INVALID;
    enum a733_pins_result r=enter(m,deadline);
    if (r!=A733_PINS_OK) return r;
    r=subset(m,h,b,mask,14,deadline);
    if (r!=A733_PINS_OK) return leave(m,r);
    unsigned attempted=0;
    r=put(m,irq_base(b)+0x14,mask,deadline,&attempted);
    /* A level or new edge may immediately reassert; zero readback is invalid. */
    return leave(m,r==A733_PINS_OK || r==A733_PINS_BUSY ? r : fault(m,h->masks));
}
static enum a733_pins_result held_by(struct a733_pins *m,
    const struct a733_pin_lease_banked *h,int *held,uint64_t deadline,unsigned banked)
{
    enum a733_pins_result r=enter(m,deadline);
    if (r!=A733_PINS_OK) return r;
    *held=match_kind(m,h,banked);
    return leave(m,A733_PINS_OK);
}
enum a733_pins_result a733_pins_held_banked(struct a733_pins *m,
    const struct a733_pin_lease_banked *h,int *held,uint64_t deadline)
{
    if (!m || !h || !held || a733_ranges_overlap_or_wrap(m,sizeof(*m),held,sizeof(*held)) ||
        a733_ranges_overlap_or_wrap(h,sizeof(*h),held,sizeof(*held))) return A733_PINS_INVALID;
    return held_by(m,h,held,deadline,1);
}

enum a733_pins_result a733_pins_pwm0_fan_low(struct a733_pins *m,
    const struct a733_pin_lease_banked *h,unsigned quiescent,uint64_t deadline)
{
    if(!m||!h||quiescent!=1||a733_ranges_overlap_or_wrap(m,sizeof(*m),h,sizeof(*h)))return A733_PINS_INVALID;
    enum a733_pins_result r=enter(m,deadline);
    if(r!=A733_PINS_OK)return r;
    if(!match_banked(m,h))return leave(m,A733_PINS_CONFLICT);
    if(failed(m,h->masks))return leave(m,A733_PINS_RECOVERY);
    if(!(h->masks[A733_PIN_D]&(1u<<5)))return leave(m,A733_PINS_INVALID);
    struct a733_pin_state *s=&m->pins[A733_PIN_D][5];
    if(s->current.function!=7 && !(s->current.function==1&&!s->current_output))return leave(m,A733_PINS_INVALID);
    r=verify_pin(m,A733_PIN_D,5,deadline);
    if(r!=A733_PINS_OK)return leave(m,checked(m,h->masks,r));
    if(s->current.function==1)return leave(m,A733_PINS_OK);
    struct expanded_plan plan={.b=A733_PIN_D,.p=5,.old=s->current,.target={1,s->current.pull,s->current.drive}};
    uint32_t empty[A733_PIN_BANKS]={0};unsigned attempted=0;
    r=apply_expanded(m,&plan,1,empty,empty,0,deadline,&attempted);
    if(r!=A733_PINS_OK)return leave(m,r==A733_PINS_BUSY&&!attempted?r:fault(m,h->masks));
    s->current=plan.target;s->current_output=0;
    return leave(m,A733_PINS_OK);
}

enum a733_pins_result a733_pins_pwm0_fan_resume(struct a733_pins *m,
    const struct a733_pin_lease_banked *h,unsigned quiescent,uint64_t deadline)
{
    if(!m||!h||quiescent!=1||a733_ranges_overlap_or_wrap(m,sizeof(*m),h,sizeof(*h)))return A733_PINS_INVALID;
    enum a733_pins_result r=enter(m,deadline);
    if(r!=A733_PINS_OK)return r;
    if(!match_banked(m,h))return leave(m,A733_PINS_CONFLICT);
    if(failed(m,h->masks))return leave(m,A733_PINS_RECOVERY);
    if(!(h->masks[A733_PIN_D]&(1u<<5)))return leave(m,A733_PINS_INVALID);
    struct a733_pin_state *s=&m->pins[A733_PIN_D][5];
    if(s->current.function!=1||s->current_output)return leave(m,A733_PINS_INVALID);
    r=verify_pin(m,A733_PIN_D,5,deadline);
    if(r!=A733_PINS_OK)return leave(m,checked(m,h->masks,r));
    struct expanded_plan plan={.b=A733_PIN_D,.p=5,.old=s->current,.target={7,s->current.pull,s->current.drive}};
    uint32_t empty[A733_PIN_BANKS]={0};unsigned attempted=0;
    r=apply_expanded(m,&plan,1,empty,empty,0,deadline,&attempted);
    if(r!=A733_PINS_OK)return leave(m,r==A733_PINS_BUSY&&!attempted?r:fault(m,h->masks));
    s->current=plan.target;s->current_output=0;
    return leave(m,A733_PINS_OK);
}

/* PB4..PB8 entry points. Each translates its pins and lease to bank B and runs
 * the bank-qualified implementation, so both APIs share one validation,
 * read-modify-write and deadline path. PB tokens and bank-qualified tokens
 * keep separate formats: neither API accepts the other's token. */
int a733_pin_fields(unsigned pin, struct a733_pin_fields *out)
{ return pin >= 4 && pin <= 8 && a733_pin_fields_banked(A733_PIN_B,pin,out); }
int a733_pin_config_valid(unsigned pin, struct a733_pin_config c)
{
    /* Function 1 is GPIO output and 14 is EINT: both require further services. */
    return pin >= 4 && pin <= 8 && c.function != 1 && c.function != 14 &&
           a733_pin_config_valid_banked(A733_PIN_B,pin,c);
}
int a733_pins_init(struct a733_pins *m, const struct a733_pins_operations *ops,
                    void *cookie, uint32_t authorized)
{
    if (!authorized || (authorized & ~A733_PINS_PB_MASK)) return 0;
    struct a733_pin_handoff handoff={0};
    handoff.authorized[A733_PIN_B]=authorized;
    return a733_pins_init_banks(m,ops,cookie,&handoff);
}
static struct a733_pin_lease_banked bank_b(const struct a733_pin_lease *h)
{
    struct a733_pin_lease_banked v={h->id,h->owner,{0}};
    v.masks[A733_PIN_B]=h->pb_mask;
    return v;
}
enum a733_pins_result a733_pins_acquire(struct a733_pins *m, uint64_t owner,
    const struct a733_pin_request *r, size_t count, struct a733_pin_lease *out, uint64_t deadline)
{
    if (!m || !r || !out || !owner || !count || count>A733_PINS_COUNT ||
        out->id || out->owner || out->pb_mask ||
        a733_ranges_overlap_or_wrap(m,sizeof(*m),out,sizeof(*out)) || a733_ranges_overlap_or_wrap(m,sizeof(*m),r,count*sizeof(*r)) ||
        a733_ranges_overlap_or_wrap(out,sizeof(*out),r,count*sizeof(*r))) return A733_PINS_INVALID;
    struct a733_pin_request_banked requests[A733_PINS_COUNT];
    for (size_t i=0; i<count; ++i) {
        if (!a733_pin_config_valid(r[i].pb_pin,r[i].desired)) return A733_PINS_INVALID;
        requests[i]=(struct a733_pin_request_banked){.bank=A733_PIN_B,.pin=r[i].pb_pin,.desired=r[i].desired};
    }
    struct a733_pin_lease_banked lease={0};
    enum a733_pins_result result=acquire_banked(m,owner,requests,count,0,&lease,deadline,0);
    /* RECOVERY retains a populated token; every other failure leaves it empty. */
    *out=(struct a733_pin_lease){lease.id,lease.owner,lease.masks[A733_PIN_B]};
    return result;
}
enum a733_pins_result a733_pins_release(struct a733_pins *m, struct a733_pin_lease *h,
                                        unsigned quiescent, uint64_t deadline)
{
    if (!m || !h || quiescent!=1 || a733_ranges_overlap_or_wrap(m,sizeof(*m),h,sizeof(*h))) return A733_PINS_INVALID;
    struct a733_pin_lease_banked lease=bank_b(h);
    enum a733_pins_result result=release(m,&lease,deadline,0);
    if (result==A733_PINS_OK) *h=(struct a733_pin_lease){0};
    return result;
}
enum a733_pins_result a733_pins_read_inputs(struct a733_pins *m, const struct a733_pin_lease *h,
    uint32_t mask, uint32_t *levels, uint64_t deadline)
{
    if (!m || !h || !levels || !mask || (mask & ~h->pb_mask) ||
        a733_ranges_overlap_or_wrap(m,sizeof(*m),levels,sizeof(*levels)) || a733_ranges_overlap_or_wrap(h,sizeof(*h),levels,sizeof(*levels)))
        return A733_PINS_INVALID;
    struct a733_pin_lease_banked lease=bank_b(h);
    return read_inputs(m,&lease,A733_PIN_B,mask,levels,deadline,0);
}
enum a733_pins_result a733_pins_held(struct a733_pins *m, const struct a733_pin_lease *h,
                                   int *held, uint64_t deadline)
{
    if (!m || !h || !held || a733_ranges_overlap_or_wrap(m,sizeof(*m),held,sizeof(*held)) ||
        a733_ranges_overlap_or_wrap(h,sizeof(*h),held,sizeof(*held))) return A733_PINS_INVALID;
    struct a733_pin_lease_banked lease=bank_b(h);
    return held_by(m,&lease,held,deadline,0);
}
