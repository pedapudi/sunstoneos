/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Register/table formats adapted from the A733 Linux IOMMU driver.
 * Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved.
 * Copyright (C) 2016-2018, Allwinner Technology CO., LTD.
 * Author: zhuxianbin <zhuxianbin@allwinnertech.com>
 * Copyright (c) 2023, ouyangkun <ouyangkun@allwinnertech.com>
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License.
 */
#include "a733_iommu.h"
#include "a733_range.h"
#include "dma_address_width.h"

/* One IOMMU programmer per image: the OS image's owner (drivers/iommu/a733_iommu_owner.c) defines the same symbol,
 * so an image that links both fails to link. The owner's host test links both for its master-table cross-check and
 * builds this file with A733_IOMMU_CROSS_CHECK. */
#ifndef A733_IOMMU_CROSS_CHECK
const char a733_iommu_programmer[] = "a733_iommu";
#endif
/* Table geometry: the directory index is IOVA bits 33:22. */
#define IOVA_SPACE (UINT64_C(1)<<34)
_Static_assert(A733_IOMMU_IOVA_LIMIT<=IOVA_SPACE,"IOVA policy exceeds table geometry");
#define PAGE A733_IOMMU_LEAF_BYTES
#define DIRECTORY_WORDS (A733_IOMMU_DIRECTORY_BYTES / sizeof(uint32_t))
#define L2_WORDS (A733_IOMMU_LEAF_BYTES / sizeof(uint32_t))
#define MAX_ARENA_BYTES (A733_IOMMU_DIRECTORY_BYTES + DIRECTORY_WORDS * A733_IOMMU_LEAF_BYTES)
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
static const struct a733_iommu_master masters[] = {
    {"USB",0,0,0,0x400}, {"CSI",1,0,1,0x600},
    {"ISP",2,0,2,0x800}, {"VE_ENC",3,0,3,0xa00},
    {"VE_DEC0",6,1,0,0x10400}, {"VE_DEC1",7,1,1,0x10600},
    {"DE0",8,1,2,0x10800}, {"DI",9,1,3,0x10a00},
    {"G2D",10,1,4,0x10c00}, {"EINK",11,1,5,0x10e00}
};
const struct a733_iommu_master *a733_iommu_master(unsigned id)
{
    for(unsigned i=0;i<ARRAY_SIZE(masters);++i)if(masters[i].id==id)return &masters[i];
    return NULL;
}
static int bounds(uint64_t a,uint64_t n,uint64_t minimum,uint64_t limit)
{
    return a>=minimum && a<limit && n && n<=limit-a && !(a&(PAGE-1)) && !(n&(PAGE-1));
}
/* Track the directory indices selected by the mappings. The bitmap has one
 * bit per hardware directory entry, regardless of the input span count. */
struct layout {
    uint64_t windows[DIRECTORY_WORDS / 64];
    size_t window_count, page_count;
};

static int describe_iova(const struct a733_iommu_span *spans,size_t count,struct layout *l)
{
    if(!count || count>SIZE_MAX/sizeof(*spans) ||
       !a733_span_excl_nonempty(spans,count*sizeof(*spans)))return 0;
    for(size_t i=0;i<count;++i) {
        const struct a733_iommu_span *p=&spans[i];
        if(!bounds(p->iova,p->bytes,PAGE,IOVA_SPACE))return 0;
        for(size_t j=0;j<i;++j)
            if(a733_extents_overlap_prechecked(p->iova,p->bytes,spans[j].iova,spans[j].bytes))return 0;
        unsigned first=(unsigned)(p->iova/A733_IOMMU_WINDOW_BYTES);
        unsigned last=(unsigned)((p->iova+p->bytes-1)/A733_IOMMU_WINDOW_BYTES);
        for(unsigned w=first;w<=last;++w) {
            uint64_t bit=UINT64_C(1)<<(w%64);
            if(!(l->windows[w/64]&bit))++l->window_count;
            l->windows[w/64]|=bit;
        }
        l->page_count+=p->bytes/PAGE;
    }
    return 1;
}

static int describe(const struct a733_iommu_span *spans,size_t count,struct layout *l)
{
    if(!describe_iova(spans,count,l))return 0;
    for(size_t i=0;i<count;++i) {
        const struct a733_iommu_span *p=&spans[i];
        if(!bounds(p->physical,p->bytes,0x40000000,A733_IOMMU_PHYSICAL_LIMIT) ||
           !p->access || (p->access&~(A733_IOMMU_READ|A733_IOMMU_WRITE)))return 0;
        for(size_t j=0;j<i;++j)
            if(a733_extents_overlap_prechecked(p->physical,p->bytes,spans[j].physical,spans[j].bytes))return 0;
    }
    return 1;
}

static size_t layout_bytes(const struct layout *l)
{
    return A733_IOMMU_DIRECTORY_BYTES+l->window_count*A733_IOMMU_LEAF_BYTES;
}

size_t a733_iommu_iova_table_bytes(const struct a733_iommu_span *spans,size_t count)
{
    struct layout l={0};
    return describe_iova(spans,count,&l)?layout_bytes(&l):0;
}

size_t a733_iommu_table_bytes(const struct a733_iommu_span *spans,size_t count)
{
    struct layout l={0};
    return describe(spans,count,&l)?layout_bytes(&l):0;
}

static int table_layout(const struct a733_iommu_tables *t,struct layout *l)
{
    if(!t || !t->words || ((uintptr_t)t->words&(A733_IOMMU_DIRECTORY_BYTES-1)) ||
       (t->physical&(A733_IOMMU_DIRECTORY_BYTES-1)) ||
       t->bytes>MAX_ARENA_BYTES || !bounds(t->physical,t->bytes,0x40000000,A733_IOMMU_PHYSICAL_LIMIT) ||
       !describe(t->spans,t->count,l) || t->bytes<layout_bytes(l) ||
       !a733_ranges_disjoint_nonempty(t,sizeof(*t),t->words,t->bytes) ||
       !a733_ranges_disjoint_nonempty(t->spans,t->count*sizeof(*t->spans),t->words,t->bytes) ||
       !a733_ranges_disjoint_nonempty(t,sizeof(*t),t->spans,t->count*sizeof(*t->spans)))return 0;
    for(size_t i=0;i<t->count;++i) {
        const struct a733_iommu_span *p=&t->spans[i];
        if(a733_extents_overlap_prechecked(p->physical,p->bytes,t->physical,t->bytes))return 0;
    }
    return 1;
}

static uint32_t address(uint64_t pa)
{
    return ((uint32_t)pa&0xfffff000u)|(uint32_t)((pa>>24)&0x300u);
}

static uint32_t leaf(uint64_t pa,unsigned access)
{
    return address(pa)|2u|((access&A733_IOMMU_READ)?4u:0)|((access&A733_IOMMU_WRITE)?8u:0);
}

static uint32_t *entry(const struct a733_iommu_tables *t,uint64_t iova)
{
    uint32_t directory=t->words[iova/A733_IOMMU_WINDOW_BYTES];
    uint64_t physical=(directory&0xfffff000u)|((uint64_t)(directory&0x300u)<<24);
    return t->words+(physical-t->physical)/sizeof(uint32_t)+(iova/PAGE)%L2_WORDS;
}

static int directory(const struct a733_iommu_tables *t,const struct layout *l,int build)
{
    uint64_t next=t->physical+A733_IOMMU_DIRECTORY_BYTES;
    for(unsigned i=0;i<DIRECTORY_WORDS;++i) {
        uint32_t expected=0;
        if(l->windows[i/64]&(UINT64_C(1)<<(i%64))) {
            expected=address(next)|1u;
            next+=A733_IOMMU_LEAF_BYTES;
        }
        if(build)t->words[i]=expected;
        else if(t->words[i]!=expected)return 0;
    }
    return 1;
}

int a733_iommu_build(struct a733_iommu_tables *out,uint32_t *words,size_t bytes,uint64_t pa,
                    const struct a733_iommu_span *spans,size_t count)
{
    struct a733_iommu_tables t={.words=words,.physical=pa,.bytes=bytes,.spans=spans,.count=count};
    struct layout l={0};
    if(!out || !table_layout(&t,&l) ||
       !a733_ranges_disjoint_nonempty(out,sizeof(*out),words,bytes) ||
       !a733_ranges_disjoint_nonempty(out,sizeof(*out),spans,count*sizeof(*spans)))return -1;
    directory(&t,&l,1);
    for(size_t i=DIRECTORY_WORDS;i<bytes/sizeof(*words);++i)words[i]=0;
    for(size_t i=0;i<count;++i) {
        const struct a733_iommu_span *p=&spans[i];
        for(uint64_t offset=0;offset<p->bytes;offset+=PAGE)
            *entry(&t,p->iova+offset)=leaf(p->physical+offset,p->access);
    }
    *out=t;return 1;
}

int a733_iommu_validate(const struct a733_iommu_tables *t)
{
    struct layout l={0};
    if(!table_layout(t,&l) || !directory(t,&l,0))return -1;
    for(size_t i=0;i<t->count;++i) {
        const struct a733_iommu_span *p=&t->spans[i];
        for(uint64_t offset=0;offset<p->bytes;offset+=PAGE)
            if(*entry(t,p->iova+offset)!=leaf(p->physical+offset,p->access))return -1;
    }
    /* Every declared page matched a nonzero word. Any extra word would map
     * an undeclared page or leave data in an unused part of the arena. */
    size_t entries=0;
    for(size_t i=DIRECTORY_WORDS;i<t->bytes/sizeof(*t->words);++i)entries+=!!t->words[i];
    return entries==l.page_count?1:-1;
}

int a733_iommu_translate(const struct a733_iommu_tables *t,uint64_t va,
                        unsigned access,uint64_t *pa)
{
    if(!pa || !access || (access&~(A733_IOMMU_READ|A733_IOMMU_WRITE)) ||
       va>=IOVA_SPACE || a733_iommu_validate(t)!=1 ||
       a733_ranges_overlap_or_wrap(pa,sizeof(*pa),t,sizeof(*t)) ||
       a733_ranges_overlap_or_wrap(pa,sizeof(*pa),t->words,t->bytes) ||
       a733_ranges_overlap_or_wrap(pa,sizeof(*pa),t->spans,t->count*sizeof(*t->spans)))return -1;
    for(size_t i=0;i<t->count;++i) {
        const struct a733_iommu_span *p=&t->spans[i];
        if(va>=p->iova && va-p->iova<p->bytes && (p->access&access)==access) {
            *pa=p->physical+va-p->iova;return 1;
        }
    }
    return -1;
}
static int fail(struct a733_iommu *s) { s->state=A733_IOMMU_FAULT;return -1; }
static int tick(struct a733_iommu *s)
{
    uint64_t n;
    if(s->ops.now_us(s->context,&n)!=1 || !a733_deadline_admit(n,&s->now,s->deadline))return fail(s);
    return 1;
}
static int read_reg(struct a733_iommu *s,uint32_t off,uint32_t *v)
{
    if(s->ops.read(s->context,s->admission.token,off,v,s->deadline)!=1 || tick(s)!=1)return fail(s);
    return 1;
}
static int write_reg(struct a733_iommu *s,uint32_t off,uint32_t v)
{
    if(s->ops.write(s->context,s->admission.token,off,v,s->deadline)!=1 || tick(s)!=1)return fail(s);
    return 1;
}
static int admitted(const struct a733_iommu *s)
{
    const struct a733_iommu_admission *a=&s->admission;
    return a->token && a->excluded_masters==A733_IOMMU_REAL_MASTERS &&
        a->powered_masters==s->accessible_masters && a->inherited_resolved==1 &&
        a->transactions_drained==1 && a->clocks_held==1 &&
        (s->camera_supervised ? (a->recovery_qualified==0 && a->retained_power_removal==1) :
         (a->recovery_qualified==1 || ((s->translated_masters==0x8 || s->translated_masters==0xc0 || s->translated_masters==0x100 || s->translated_masters==0x400 || s->translated_masters==0x200) &&
          a->recovery_qualified==0 && a->retained_power_removal==1)));
}
int a733_iommu_init(struct a733_iommu *s,const struct a733_iommu_ops *ops,
                    void *ctx,const struct a733_iommu_tables *t)
{
    if(!s || !ops || !t || s->initialized || s->state!=A733_IOMMU_NEW ||
       !ops->now_us || !ops->admit || !ops->read || !ops->write || !ops->publish ||
       a733_ranges_overlap_or_wrap(s,sizeof(*s),ops,sizeof(*ops)) ||
       a733_ranges_overlap_or_wrap(s,sizeof(*s),t,sizeof(*t)) ||
       a733_ranges_overlap_or_wrap(s,sizeof(*s),t->words,t->bytes) ||
       (ctx && a733_ranges_overlap_or_wrap(s,sizeof(*s),ctx,1)) || a733_iommu_validate(t)!=1 ||
       a733_ranges_overlap_or_wrap(s,sizeof(*s),t->spans,t->count*sizeof(*t->spans)))return -1;
    /* Master IOVA policy is narrower than the hardware's 34-bit IOVA space. */
    for(size_t i=0;i<t->count;++i)
        if(t->spans[i].iova+t->spans[i].bytes>A733_IOMMU_IOVA_LIMIT)return -1;
    *s=(struct a733_iommu){.ops=*ops,.tables=*t,.context=ctx,.initialized=1,
        .translated_masters=2,.accessible_masters=A733_IOMMU_REAL_MASTERS};return 1;
}
int a733_iommu_init_camera_supervised(struct a733_iommu *s,const struct a733_iommu_ops *ops,
    void *ctx,const struct a733_iommu_tables *tables)
{
    int r=a733_iommu_init(s,ops,ctx,tables);
    if(r==1)s->camera_supervised=1;
    return r;
}
int a733_iommu_init_decoder(struct a733_iommu *s,const struct a733_iommu_ops *ops,
    void *ctx,const struct a733_iommu_tables *tables)
{
    int r=a733_iommu_init(s,ops,ctx,tables);
    if(r==1){s->translated_masters=0xc0;s->accessible_masters=0xc0;}
    return r;
}
int a733_iommu_init_encoder(struct a733_iommu *s,const struct a733_iommu_ops *ops,
    void *ctx,const struct a733_iommu_tables *tables)
{
    int r=a733_iommu_init(s,ops,ctx,tables);
    if(r==1){s->translated_masters=0x8;s->accessible_masters=0x8;}
    return r;
}
int a733_iommu_init_isp0(struct a733_iommu *s,const struct a733_iommu_ops *ops,
    void *ctx,const struct a733_iommu_tables *tables)
{
    int r=a733_iommu_init(s,ops,ctx,tables);
    if(r==1){s->translated_masters=6;s->accessible_masters=6;s->camera_supervised=1;}
    return r;
}
int a733_iommu_init_g2d(struct a733_iommu *s,const struct a733_iommu_ops *ops,
    void *ctx,const struct a733_iommu_tables *tables)
{
    int r=a733_iommu_init(s,ops,ctx,tables);
    if(r==1){s->translated_masters=0x400;s->accessible_masters=0x400;}
    return r;
}
int a733_iommu_init_deinterlace(struct a733_iommu *s,const struct a733_iommu_ops *ops,
    void *ctx,const struct a733_iommu_tables *tables)
{
    int r=a733_iommu_init(s,ops,ctx,tables);
    if(r==1){s->translated_masters=0x200;s->accessible_masters=0x200;}
    return r;
}
int a733_iommu_init_display(struct a733_iommu *s,const struct a733_iommu_ops *ops,
    void *ctx,const struct a733_iommu_tables *tables)
{
    if(!tables || tables->count>SIZE_MAX/sizeof(*tables->spans) ||
       !a733_span_excl_nonempty(tables->spans,tables->count*sizeof(*tables->spans)))return -1;
    for(size_t i=0;i<tables->count;++i)if(tables->spans[i].access!=A733_IOMMU_READ)return -1;
    int r=a733_iommu_init(s,ops,ctx,tables);
    if(r==1){s->translated_masters=0x100;s->accessible_masters=0x100;}
    return r;
}
/* The pinned v2 source skips unavailable microsets in its MMIO wrappers.
 * No skipped status is interpreted as an observation. Global bank registers
 * remain accessible under the retained IOMMU clocks and exclusion contract. */
static int accessible(const struct a733_iommu *s,unsigned master)
{return !!(s->accessible_masters & (1u<<master));}
int a733_iommu_open(struct a733_iommu *s,uint64_t d)
{
    if(!s || !s->initialized || s->state!=A733_IOMMU_NEW || !d || d<=s->now)return -1;
    s->deadline=d;s->state=A733_IOMMU_ADMIT;return 1;
}
/* Each ordinary write receives its own readback; flush request writes have no
 * invented completion bit. kind1 waits, kind2 writes without readback. */
struct operation { uint32_t off,value; unsigned kind; };
static struct operation operation(unsigned i,uint64_t table,uint16_t translated)
{
    struct operation p={0,0,0};
    if(i<2) { p.off=i*0x10000+0x20;p.value=(uint32_t)(table>>14); }
    else if(i<4) { p.off=(i-2)*0x10000+0x2c;p.value=translated==6?0:0x3007f; /* Effective ISP vendor parser leaves prefetch zero. */ }
    else if(i<6) { p.off=(i-4)*0x10000+0x40;p.value=1; }
    else if(i<8) { p.off=(i-6)*0x10000+0x60;p.value=1; }
    else if(i<10) { p.off=(i-8)*0x10000+0x80;p.value=0; }
    else if(i<20) { p.off=masters[i-10].micro_offset+0x30;p.value=0; }
    else if(i<30) { p.off=masters[i-20].micro_offset+4;p.value=!(translated&(1u<<masters[i-20].id)); }
    else if(i<32) { p.off=(i-30)*0x10000+0x30;p.value=3;p.kind=2; }
    else if(i<42) { p.off=masters[i-32].micro_offset+0x18;p.value=1;p.kind=2; }
    else if(i==42) { p.kind=1; }
    else if(i<45) { p.off=(i-43)*0x10000+0x30;p.value=0; }
    else if(i<47) { p.off=(i-45)*0x10000+0x1c;p.value=0x7fff0003; }
    else { p.off=(i-47)*0x10000+0x14;p.value=1; }
    return p;
}
static int program(struct a733_iommu *s)
{
    uint32_t v;
    if(s->index==49) { s->state=A733_IOMMU_ACTIVE;return 1; }
    while(s->index<42) {
        unsigned i=s->index,m;
        if(i>=10&&i<20)m=i-10;
        else if(i>=20&&i<30)m=i-20;
        else if(i>=32)m=i-32;
        else break;
        if(accessible(s,masters[m].id))break;
        ++s->index;
    }
    struct operation p=operation(s->index,s->tables.physical,s->translated_masters);
    if(p.kind==1) {
        if(!s->phase) {
            /* The clock rounds down; an extra microsecond guarantees the
             * source's udelay(10) after the last flush request. */
            if(!a733_deadline_after(s->now,11,&s->wait_until))return fail(s);
            s->phase=1;
        }
        if(s->now<s->wait_until)return 0;
    } else if(!s->phase) {
        if(write_reg(s,p.off,p.value)!=1)return -1;
        if(!p.kind) { s->phase=1;return 0; }
    } else {
        if(read_reg(s,p.off,&v)!=1)return -1;
        if(v!=p.value)return fail(s);
    }
    ++s->index;s->phase=0;return 0;
}
static int scan_step(struct a733_iommu *s)
{
    uint32_t *out;unsigned i=s->index,off;
    if(i<18) {
        unsigned b=i/9,k=i%9;off=b*0x10000;
        static const uint16_t offsets[]={0x88,0xb0,0xb4,0x8c,0x90,0x9c,0x94,0x98,0xa0};
        out=k==0?&s->fault.bank_status[b]:k==1?&s->fault.l1_status[b]:
            k==2?&s->fault.l2_status[b]:k==3?&s->fault.walk_address_low[b][0]:
            k==4?&s->fault.walk_address_high[b][0]:k==5?&s->fault.walk_data[b][0]:
            k==6?&s->fault.walk_address_low[b][1]:k==7?&s->fault.walk_address_high[b][1]:
            &s->fault.walk_data[b][1];off+=offsets[k];
    } else if(i<58) {
        unsigned m=(i-18)/4,k=(i-18)%4;
        if(!accessible(s,masters[m].id)){s->index+=4-k;return 0;}
        s->fault.scanned_masters|=(uint16_t)(1u<<masters[m].id);
        off=masters[m].micro_offset+0x38+k*4;
        out=k==0?&s->fault.micro_status[m]:k==1?&s->fault.micro_low[m]:
            k==2?&s->fault.micro_high[m]:&s->fault.micro_data[m];
    } else {
        s->fault.complete=1;
        if(s->phase || s->fault.bank_status[0] || s->fault.bank_status[1] ||
           s->fault.l1_status[0] || s->fault.l1_status[1] ||
           s->fault.l2_status[0] || s->fault.l2_status[1])return fail(s);
        for(unsigned m=0;m<10;++m)if(s->fault.micro_status[m])return fail(s);
        s->state=A733_IOMMU_ACTIVE;return 1;
    }
    if(read_reg(s,off,out)!=1)return -1;
    ++s->index;return 0;
}
int a733_iommu_scan(struct a733_iommu *s,uint64_t d)
{
    if(!s || !s->initialized || !admitted(s) || !d || d<=s->now ||
       (s->state!=A733_IOMMU_ACTIVE && s->state!=A733_IOMMU_FAULT))return -1;
    s->phase=s->state==A733_IOMMU_FAULT;s->deadline=d;s->index=0;
    s->fault=(struct a733_iommu_fault){0};s->state=A733_IOMMU_SCAN;return 1;
}
int a733_iommu_poll(struct a733_iommu *s)
{
    uint32_t v;int r;
    if(!s || !s->initialized || s->state==A733_IOMMU_NEW || s->state==A733_IOMMU_FAULT)return -1;
    if(s->state==A733_IOMMU_ACTIVE)return 1;
    if(tick(s)!=1)return -1;
    switch(s->state) {
    case A733_IOMMU_ADMIT: {
        uint64_t token=s->admission.token;
        r=s->ops.admit(s->context,&s->tables,s->deadline,&s->admission);
        if(token && s->admission.token!=token) { s->admission.token=token;return fail(s); }
        if(r<0 || r>1 || tick(s)!=1)return fail(s);
        if(!r)return 0;
        if(!admitted(s) || a733_iommu_validate(&s->tables)!=1)return fail(s);
        s->state=A733_IOMMU_CHECK;return 0;
    }
    case A733_IOMMU_CHECK:
        /* Enabled inherited mappings are never replaced, even with a token. */
        if(s->index<2) {
            if(read_reg(s,s->index*0x10000+0x14,&v)!=1)return -1;
        } else if(s->index<4) {
            if(read_reg(s,(s->index-2)*0x10000+0x88,&v)!=1)return -1;
        } else if(s->index<8) {
            unsigned k=s->index-4;
            if(read_reg(s,(k/2)*0x10000+0xb0+(k%2)*4,&v)!=1)return -1;
        } else if(s->index<18) {
            if(!accessible(s,masters[s->index-8].id)){++s->index;return 0;}
            if(read_reg(s,masters[s->index-8].micro_offset+0x38,&v)!=1)return -1;
        } else { s->state=A733_IOMMU_PUBLISH;return 0; }
        if(v)return fail(s);
        ++s->index;return 0;
    case A733_IOMMU_PUBLISH:
        r=s->ops.publish(s->context,s->admission.token,s->tables.words,s->tables.bytes,s->deadline);
        if(r<0 || r>1 || tick(s)!=1)return fail(s);
        if(r) { s->index=0;s->state=A733_IOMMU_PROGRAM; }return 0;
    case A733_IOMMU_PROGRAM:return program(s);
    case A733_IOMMU_SCAN:return scan_step(s);
    default:return fail(s);
    }
}
