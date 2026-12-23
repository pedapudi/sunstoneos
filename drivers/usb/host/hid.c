#include "sunstone_usb_hid.h"
#include <string.h>
#include <limits.h>
#include "usb-host-memory.h"

struct globals {
    uint32_t page, size, count, id, maximum, maximum_bytes;
    int64_t min;
};
struct locals {
    uint32_t *usage, min, max;
    size_t count, capacity;
    unsigned range;
};
struct sunstone_hid_field {
    uint32_t bit, count;
    uint8_t size, report, flags, kind;
    size_t usage_start, usages;
    uint32_t usage_min, usage_max;
    int64_t logical_min, logical_max;
};
struct sunstone_hid_report {
    uint32_t bits;
    uint8_t id, keys[32];
    uint32_t buttons;
};
struct sunstone_hid_layout {
    struct sunstone_hid_report *report;
    struct sunstone_hid_field *field;
    uint32_t *usage;
    size_t reports, fields, usages;
    size_t report_capacity, field_capacity, usage_capacity;
};
/* Descriptor items bound the count. Grow when those items actually occur. */
static void *grow(void *array,size_t *capacity,size_t count,size_t element)
{
    if(count<=*capacity)return array;
    if(count>SIZE_MAX/element)return NULL;
    const size_t doubled=*capacity<=SIZE_MAX/element/2?2* *capacity:count;
    size_t next=doubled>count?doubled:count;
    void *result=usb_host_alloc(next*element);
    if(result){
        if(array){memcpy(result,array,*capacity*element);usb_host_free(array);}
        *capacity=next;
    }
    return result;
}
static void layout_free(struct sunstone_usb_hid *h)
{
    usb_host_free(h->input);
    if(h->layout){
        usb_host_free(h->layout->report);usb_host_free(h->layout->field);usb_host_free(h->layout->usage);usb_host_free(h->layout);
    }
    memset(h,0,sizeof(*h));
}
static int64_t signed_item(uint32_t v,unsigned bytes)
{
    if(bytes&&bytes<4&&(v&(1u<<(bytes*8-1))))return (int64_t)v-(1LL<<(bytes*8));
    return bytes==4?(int64_t)(int32_t)v:v;
}
static uint32_t usage_value(uint32_t v,unsigned bytes,uint32_t page)
{return bytes==4?v:(page<<16)|v;}
static uint32_t local_usage(const struct locals *l,unsigned i)
{
    if(l->range)return l->min+(i<=l->max-l->min?i:l->max-l->min);
    return l->count?l->usage[i<l->count?i:l->count-1]:0;
}
static void event(struct sunstone_usb_hid *h,unsigned type,unsigned id,unsigned usage,
                  int value,int x,int y,int wheel)
{
    struct sunstone_hid_event e={.generation=h->generation,.address=h->address,
        .instance=h->instance,.type=(uint8_t)type,.report_id=(uint8_t)id,
        .usage=(uint16_t)usage,.value=value,.x=x,.y=y,.wheel=wheel};
    h->emit(h->context,&e);
}
static int parse(struct sunstone_usb_hid *h,const uint8_t *p,size_t bytes,size_t input_limit)
{
    struct sunstone_hid_layout *layout=h->layout;
    struct globals g={0},*stack=NULL;
    struct locals l={0};
    size_t depth=0,stack_capacity=0,collections=0,kinds_capacity=0;
    uint8_t *kinds=NULL,kind=0;
    int ok=0;
    for(size_t at=0;at<bytes;){
        unsigned prefix=p[at++],n=prefix&3u,type=(prefix>>2)&3u,tag=prefix>>4;
        if(prefix==0xfe)goto done; /* Long items have no supported semantics. */
        if(n==3)n=4;
        if(n>bytes-at)goto done;
        uint32_t v=0;for(unsigned i=0;i<n;++i)v|=(uint32_t)p[at++]<<(8*i);
        if(type==1){
            switch(tag){
            case 0:if(v>65535)goto done;g.page=v;break;
            case 1:g.min=signed_item(v,n);break;
            case 2:g.maximum=v;g.maximum_bytes=n;break;
            case 7:g.size=v;break;
            case 8:if(!v||v>UINT8_MAX)goto done;g.id=v;h->numbered=1;break;
            case 9:g.count=v;break;
            case 10:{
                if(n)goto done;
                struct globals *next=grow(stack,&stack_capacity,depth+1,sizeof(*stack));
                if(!next)goto done;
                stack=next;stack[depth++]=g;break;
            }
            case 11:if(n||!depth)goto done;g=stack[--depth];break;
            case 3:case 4:case 5:case 6:break; /* Physical range and units. */
            default:goto done;
            }
        }else if(type==2){
            if(tag==0){
                if(l.range)goto done;
                uint32_t *next=grow(l.usage,&l.capacity,l.count+1,sizeof(*l.usage));
                if(!next)goto done;
                l.usage=next;l.usage[l.count++]=usage_value(v,n,g.page);
            }else if(tag==1){
                if(l.count||l.range)goto done;
                l.min=usage_value(v,n,g.page);l.range=1;
            }else if(tag==2){
                if(l.range!=1)goto done;
                l.max=usage_value(v,n,g.page);
                if(l.max<l.min||(l.max>>16)!=(l.min>>16))goto done;
                l.range=2;
            }else if(tag==10)goto done; /* Delimited alternate usages unsupported. */
            else if(tag<3||tag>9)goto done;
        }else if(type==0){
            if(l.range==1)goto done;
            if(tag==10){
                uint8_t *next=grow(kinds,&kinds_capacity,collections+1,sizeof(*kinds));
                if(!next)goto done;
                kinds=next;kinds[collections++]=kind;
                if(v==1){uint32_t u=local_usage(&l,0);kind=u==0x10006?1:u==0x10002?2:0;}
            }else if(tag==12){
                if(n||!collections)goto done;
                kind=kinds[--collections];
            }else if(tag==8){
                /* The maximum is signed when the minimum is negative, whichever item came first. */
                const int64_t max=g.min<0?signed_item(g.maximum,g.maximum_bytes):(int64_t)g.maximum;
                if(!collections||!g.size||g.size>32||!g.count||g.min>max)goto done;
                unsigned r=0;
                while(r<layout->reports&&layout->report[r].id!=g.id)++r;
                if(r==layout->reports){
                    struct sunstone_hid_report *next=grow(layout->report,&layout->report_capacity,r+1,sizeof(*next));
                    if(!next)goto done;
                    layout->report=next;next[r]=(struct sunstone_hid_report){.id=(uint8_t)g.id};
                    ++layout->reports;
                }
                struct sunstone_hid_report *report=&layout->report[r];
                uint64_t bits=(uint64_t)g.size*g.count+report->bits;
                uint64_t length=(bits+7)/8+(g.id!=0);
                if(length>input_limit)goto done;
                if(length>h->input_bytes)h->input_bytes=length;
                if(!(v&1)&&kind){
                    if((v&~0x7fu)||(!(v&2)&&kind!=1))goto done; /* Mouse arrays unsupported. */
                    struct sunstone_hid_field *next=grow(layout->field,&layout->field_capacity,
                        layout->fields+1,sizeof(*next));
                    if(!next)goto done;
                    layout->field=next;
                    struct sunstone_hid_field *f=&next[layout->fields++];
                    *f=(struct sunstone_hid_field){.bit=report->bits,.size=(uint8_t)g.size,
                        .count=g.count,.report=(uint8_t)r,.flags=(uint8_t)v,.kind=kind,
                        .logical_min=g.min,.logical_max=max,
                        .usage_start=layout->usages,.usages=l.count,
                        .usage_min=l.range?l.min:0,.usage_max=l.range?l.max:0};
                    if(l.count){
                        uint32_t *usage=grow(layout->usage,&layout->usage_capacity,
                            layout->usages+l.count,sizeof(*usage));
                        if(!usage)goto done;
                        layout->usage=usage;
                        memcpy(usage+layout->usages,l.usage,l.count*sizeof(*usage));
                        layout->usages+=l.count;
                    }
                    for(uint32_t j=0;j<g.count;++j){
                        uint32_t u=local_usage(&l,j),page=u>>16;
                        if(kind==1&&page==7)h->capabilities|=SUNSTONE_HID_KEYBOARD;
                        if(kind==2&&(page==9||(page==1&&((u&65535)==0x30||(u&65535)==0x31||(u&65535)==0x38))))
                            h->capabilities|=SUNSTONE_HID_POINTER;
                    }
                }
                report->bits=(uint32_t)bits;
            }else if(tag!=9&&tag!=11)goto done;
            l.count=0;l.range=0;
        }else goto done;
    }
    if(collections||depth||!layout->fields||!h->capabilities)goto done;
    for(size_t i=0;i<layout->reports;++i)if(h->numbered&&!layout->report[i].id)goto done;
    ok=1;
done:
    usb_host_free(stack);usb_host_free(kinds);usb_host_free(l.usage);
    return ok;
}
int sunstone_usb_hid_mount(struct sunstone_usb_hid *h,uint8_t address,uint8_t instance,
    uint64_t generation,const uint8_t *descriptor,size_t bytes,size_t input_limit,sunstone_hid_emit emit,void *context)
{
    if(!h||h->mounted||!address||address>127||!generation||!descriptor||!bytes||
       bytes>UINT16_MAX||!input_limit||input_limit>UINT16_MAX||!emit)return 0;
    memset(h,0,sizeof(*h));
    h->layout=usb_host_zalloc(sizeof(*h->layout));
    if(!h->layout||!parse(h,descriptor,bytes,input_limit)||!(h->input=usb_host_alloc(h->input_bytes))){
        layout_free(h);return 0;
    }
    h->generation=generation;h->address=address;h->instance=instance;
    h->emit=emit;h->context=context;h->mounted=1;event(h,SUNSTONE_HID_ATTACH,0,h->capabilities,0,0,0,0);return 1;
}
static uint32_t field_usage(const struct sunstone_hid_layout *layout,const struct sunstone_hid_field *f,uint32_t index)
{
    if(f->usages)return layout->usage[f->usage_start+(index<f->usages?index:f->usages-1)];
    return f->usage_min?f->usage_min+(index<=f->usage_max-f->usage_min?index:f->usage_max-f->usage_min):0;
}
static int bit(const uint8_t *p,unsigned n){return (p[n/8]>>(n%8))&1;}
static int64_t read_field(const uint8_t *p,unsigned offset,unsigned size,int sign)
{
    uint32_t value=0;for(unsigned i=0;i<size;++i)value|=(uint32_t)bit(p,offset+i)<<i;
    return sign&&(value&(1u<<(size-1)))?(int64_t)value-(1LL<<size):value;
}
static void union_state(const struct sunstone_usb_hid *h,uint8_t keys[32],uint32_t *buttons)
{
    memset(keys,0,32);*buttons=0;
    for(size_t r=0;r<h->layout->reports;++r){
        for(unsigned b=0;b<32;++b)keys[b]|=h->layout->report[r].keys[b];
        *buttons|=h->layout->report[r].buttons;
    }
}
static void ordinary_keys(struct sunstone_usb_hid *h,unsigned id,const uint8_t held[32],const uint8_t other[32],int press)
{
    for(unsigned i=0;i<32;++i){
        if(i==0xe0/8)continue; /* Modifier byte */
        for(unsigned changed=held[i]&~other[i];changed;changed&=changed-1)
            event(h,SUNSTONE_HID_KEY,id,8*i+__builtin_ctz(changed),press,0,0,0);
    }
}
int sunstone_usb_hid_report(struct sunstone_usb_hid *h,uint64_t generation,const uint8_t *p,size_t bytes)
{
    if(!h||!h->mounted||generation!=h->generation||!p||!bytes)return 0;
    unsigned id=h->numbered?*p++:0,r=0;if(h->numbered)--bytes;
    struct sunstone_hid_layout *layout=h->layout;
    while(r<layout->reports&&layout->report[r].id!=id)++r;
    if(r==layout->reports||bytes!=(layout->report[r].bits+7u)/8)return 0;
    uint8_t keys[32]={0},before[32],after[32];uint32_t buttons=0,old_buttons,new_buttons;
    int64_t x=0,y=0,wheel=0;
    for(size_t i=0;i<layout->fields;++i){
        const struct sunstone_hid_field *f=&layout->field[i];if(f->report!=r)continue;
        for(unsigned j=0;j<f->count;++j){
            int64_t v=read_field(p,f->bit+j*f->size,f->size,f->logical_min<0);
            if(v<f->logical_min||v>f->logical_max){if(f->flags&0x40)continue;return 0;}
            uint32_t u;
            if(f->flags&2)u=field_usage(layout,f,j);
            else {
                if(!v)continue;
                uint32_t index=(uint32_t)(v-f->logical_min);
                if((f->usages&&index>=f->usages)||(!f->usages&&index>f->usage_max-f->usage_min)){
                    if(f->flags&0x40)continue;
                    return 0;
                }
                u=field_usage(layout,f,index);
            }
            unsigned page=u>>16,usage=u&65535;
            if(f->kind==1&&page==7){
                if(!(f->flags&2)&&usage>=1&&usage<=3)return 2;
                if(usage>3&&usage<256&&v)keys[usage/8]|=(uint8_t)(1u<<(usage%8));
            }else if(f->kind==2&&page==9&&usage&&usage<=32){if(v)buttons|=1u<<(usage-1);
            }else if(f->kind==2&&page==1&&(f->flags&6)==6){
                if(usage==0x30)x+=v;else if(usage==0x31)y+=v;else if(usage==0x38)wheel+=v;
            }
        }
    }
    if(x<INT32_MIN||x>INT32_MAX||y<INT32_MIN||y>INT32_MAX||wheel<INT32_MIN||wheel>INT32_MAX)return 0;
    union_state(h,before,&old_buttons);memcpy(layout->report[r].keys,keys,32);layout->report[r].buttons=buttons;
    union_state(h,after,&new_buttons);
    /* Free slots in the six-key snapshot and update modifiers before
     * reporting new presses from the same chord. */
    ordinary_keys(h,id,before,after,0);
    for(unsigned u=0xe0;u<=0xe7;++u)if(bit(before,u)!=bit(after,u))event(h,SUNSTONE_HID_KEY,id,u,bit(after,u),0,0,0);
    ordinary_keys(h,id,after,before,1);
    for(unsigned u=0;u<32;++u)if(((old_buttons^new_buttons)>>u)&1)event(h,SUNSTONE_HID_BUTTON,id,u+1,(new_buttons>>u)&1,0,0,0);
    if(x||y||wheel)event(h,SUNSTONE_HID_MOTION,id,0,0,(int)x,(int)y,(int)wheel);
    return 1;
}
int sunstone_usb_hid_unmount(struct sunstone_usb_hid *h,uint64_t generation)
{
    if(!h||!h->mounted||h->generation!=generation)return 0;
    uint8_t keys[32];uint32_t buttons;union_state(h,keys,&buttons);
    for(unsigned u=4;u<256;++u)if(bit(keys,u))event(h,SUNSTONE_HID_KEY,0,u,0,0,0,0);
    for(unsigned u=0;u<32;++u)if((buttons>>u)&1)event(h,SUNSTONE_HID_BUTTON,0,u+1,0,0,0,0);
    event(h,SUNSTONE_HID_DETACH,0,h->capabilities,0,0,0,0);layout_free(h);return 1;
}
