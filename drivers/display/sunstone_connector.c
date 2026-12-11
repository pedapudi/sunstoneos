#include "sunstone_display.h"
#include "a733_range.h"
int sunstone_display_detect(struct sunstone_display_connector_state *s,uint64_t d)
{
    unsigned connected;uint64_t generation;
    if(!s||!s->port||!s->ops.detect||!d||
       s->ops.detect(s->context,d,&connected,&generation)!=1||connected>1)return 0;
    unsigned changed=s->connected!=connected||s->event_generation!=generation;
    if(changed&&s->generation==UINT64_MAX)return 0;
    s->changed=changed;if(changed)++s->generation;
    s->connected=connected;s->event_generation=generation;return 1;
}
int sunstone_display_get_modes(struct sunstone_display_connector_state *s,uint64_t d,
    uint8_t *scratch,size_t capacity,struct sunstone_display_modes *out)
{
    if(!s||!out||a733_ranges_overlap_or_wrap(s,sizeof(*s),out,sizeof(*out))||
       !sunstone_display_detect(s,d)||!s->connected)return 0;
    struct sunstone_display_modes m={.source_port=s->port,.generation=s->generation};
    if(s->port->connector==SUNSTONE_DISPLAY_DSI||s->port->connector==SUNSTONE_DISPLAY_PARALLEL){
        const struct sunstone_panel *p=s->port->panel;
        if(!sunstone_panel_valid(p))return 0;
        m.panel_modes=p->modes;m.info.mode_count=p->mode_count;
    }else{
        size_t bytes=0;
        if(!scratch||capacity<SUNSTONE_EDID_BLOCK_BYTES||
           a733_ranges_overlap_or_wrap(scratch,capacity,out,sizeof(*out))||
           a733_ranges_overlap_or_wrap(scratch,capacity,s,sizeof(*s))||
           !s->ops.read_edid||s->ops.read_edid(s->context,d,scratch,capacity,&bytes)!=1||
           bytes>capacity||sunstone_display_edid_scan(scratch,bytes,&m.info,NULL,NULL)!=SUNSTONE_EDID_OK||
           !sunstone_display_detect(s,d)||!s->connected||m.generation!=s->generation)return 0;
        m.edid=scratch;m.edid_bytes=bytes;
    }
    *out=m;return 1;
}
int sunstone_display_visit_modes(const struct sunstone_display_modes *m,
                                 sunstone_display_mode_visit visit,void *context)
{
    if(!m||!visit)return 0;
    if(m->panel_modes){
        for(size_t i=0;i<m->info.mode_count;++i)visit(context,&m->panel_modes[i]);
        return 1;
    }
    struct sunstone_edid_info ignored;
    return sunstone_display_edid_scan(m->edid,m->edid_bytes,&ignored,visit,context)==SUNSTONE_EDID_OK;
}
struct mode_choice {
    struct sunstone_display_connector_state *connector;
    const struct sunstone_display_mode *requested;
    struct sunstone_display_mode selected;
    enum sunstone_display_mode_status status;
    unsigned preferred;
};
static void choose_mode(void *context,const struct sunstone_display_mode *m)
{
    struct mode_choice *c=context;
    if(c->status==SUNSTONE_MODE_OK||!!(m->flags&SUNSTONE_MODE_PREFERRED)!=c->preferred||
       (c->requested&&!sunstone_display_mode_equal(m,c->requested)))return;
    c->status=sunstone_display_mode_valid(m)?c->connector->ops.mode_valid(c->connector->context,m):SUNSTONE_MODE_INVALID;
    if(c->status==SUNSTONE_MODE_OK)c->selected=*m;
}
enum sunstone_display_mode_status sunstone_display_choose(struct sunstone_display_connector_state *s,
    const struct sunstone_display_modes *m,const struct sunstone_display_mode *requested,
    struct sunstone_display_mode *selected)
{
    if(!s||!s->port||!m||!selected||!s->ops.mode_valid)return SUNSTONE_MODE_INVALID;
    if(!s->connected||m->source_port!=s->port||m->generation!=s->generation)return SUNSTONE_MODE_LINK;
    if((s->port->connector==SUNSTONE_DISPLAY_DSI||s->port->connector==SUNSTONE_DISPLAY_PARALLEL)&&!s->port->panel)return SUNSTONE_MODE_NO_PANEL;
    struct mode_choice choice={.connector=s,.requested=requested,.status=SUNSTONE_MODE_LINK,.preferred=1};
    if(!sunstone_display_visit_modes(m,choose_mode,&choice))return SUNSTONE_MODE_INVALID;
    if(choice.status!=SUNSTONE_MODE_OK){
        choice.preferred=0;
        if(!sunstone_display_visit_modes(m,choose_mode,&choice))return SUNSTONE_MODE_INVALID;
    }
    if(choice.status==SUNSTONE_MODE_OK)*selected=choice.selected;
    return choice.status;
}
int sunstone_panel_valid(const struct sunstone_panel *p)
{
    if(!p||!p->compatible||!p->id||!p->mode_count||p->mode_count>SIZE_MAX/sizeof(*p->modes)||
       !a733_span_excl(p->modes,p->mode_count*sizeof(*p->modes))||p->lanes>4||(!p->lanes&&(p->bus_width!=16&&p->bus_width!=18&&p->bus_width!=24))||
       (p->lanes&&p->bus_width)||p->flags&~31u||
       (unsigned)p->format>SUNSTONE_PANEL_RGB666_LOOSE||p->prepare_count>256||p->unprepare_count>256||p->enable_count>256||
       (p->prepare_count&&!p->prepare)||(p->unprepare_count&&!p->unprepare)||(p->enable_count&&!p->enable))return 0;
    for(size_t i=0;i<p->mode_count;++i)if(!sunstone_display_mode_valid(&p->modes[i]))return 0;
    for(unsigned reverse=0;reverse<3;++reverse){
        const struct sunstone_panel_step *steps=reverse==2?p->enable:reverse?p->unprepare:p->prepare;
        size_t count=reverse==2?p->enable_count:reverse?p->unprepare_count:p->prepare_count;
        for(size_t i=0;i<count;++i){const struct sunstone_panel_step *s=&steps[i];
            if((unsigned)s->kind>SUNSTONE_PANEL_PACKET||s->bytes>256||
               ((s->kind==SUNSTONE_PANEL_DCS||s->kind==SUNSTONE_PANEL_PACKET)?(!s->payload||!s->bytes):s->bytes!=0)||
               ((s->kind==SUNSTONE_PANEL_SUPPLY||s->kind==SUNSTONE_PANEL_GPIO||s->kind==SUNSTONE_PANEL_BACKLIGHT)&&!s->resource)||
               (s->kind==SUNSTONE_PANEL_DELAY_US&&!s->value))return 0;
        }
    }
    return 1;
}
int sunstone_panel_sequence_init(struct sunstone_panel_sequence *s,const struct sunstone_panel *p,
    const struct sunstone_panel_ops *ops,void *context,unsigned unprepare,uint64_t deadline)
{
    if(!s||s->self||!sunstone_panel_valid(p)||!ops||!ops->step||unprepare>2||!deadline)return 0;
    *s=(struct sunstone_panel_sequence){.self=s,.panel=p,.ops=*ops,.context=context,
        .deadline=deadline,.unprepare=unprepare};return 1;
}
int sunstone_panel_poll(struct sunstone_panel_sequence *s)
{
    if(!s||s->self!=s||s->failed)return -1;
    size_t count=s->unprepare==2?s->panel->enable_count:s->unprepare?s->panel->unprepare_count:s->panel->prepare_count;
    if(s->next>count){s->failed=1;return -1;}
    if(s->next==count)return 1;
    const struct sunstone_panel_step *steps=s->unprepare==2?s->panel->enable:s->unprepare?s->panel->unprepare:s->panel->prepare;
    int r=s->ops.step(s->context,&steps[s->next],s->deadline);
    if(r!=0&&r!=1){s->failed=1;return -1;}
    if(r==1)++s->next;
    return s->next==count?1:0;
}
