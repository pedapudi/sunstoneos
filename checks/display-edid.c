/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../drivers/display/a733_dp.c"
#include <assert.h>
#include <stdio.h>

#define BLOCK SUNSTONE_EDID_BLOCK_BYTES
#define BLOCKS (SUNSTONE_DISPLAY_MAX_EDID / BLOCK)

static uint8_t source[SUNSTONE_DISPLAY_MAX_EDID], scratch[SUNSTONE_DISPLAY_MAX_EDID];
static void seal(uint8_t *data)
{
    unsigned sum=0;
    for(unsigned i=0;i<BLOCK-1;++i)sum+=data[i];
    data[BLOCK-1]=(uint8_t)(0u-sum);
}
static void fill_edid(void)
{
    static const uint8_t header[]={0,255,255,255,255,255,255,0};
    static const uint8_t timing[]={
        0x01,0x1d,0x00,0x72,0x51,0xd0,0x1e,0x20,0x6e,0x28,0x55,0,0,0,0,0,0,0x1e,
    };
    memcpy(source,header,sizeof(header));source[18]=1;source[19]=4;source[20]=0x80;
    source[126]=BLOCKS-1;seal(source);
    for(unsigned b=1;b<BLOCKS-1;++b){
        uint8_t *ext=source+b*BLOCK;
        ext[0]=2;ext[1]=3;ext[2]=4;
        memcpy(ext+4,timing,sizeof(timing));
        ext[6]=(uint8_t)b; /* Distinct active widths 1281 through 1534. */
        seal(ext);
    }
    uint8_t *last=source+(BLOCKS-1)*BLOCK;
    last[0]=2;last[1]=3;last[2]=12;
    last[4]=0x41;last[5]=0x84; /* Preferred VIC 4, the first supported timing. */
    last[6]=0x65;last[7]=3;last[8]=12;last[10]=0x10;
    seal(last);
}
static int detect(void *ctx,uint64_t deadline,unsigned *connected,uint64_t *generation)
{
    (void)deadline;*connected=1;*generation=*(uint64_t *)ctx;return 1;
}
static int get_edid(void *ctx,uint64_t deadline,uint8_t *out,size_t capacity,size_t *bytes)
{
    (void)ctx;(void)deadline;
    if(capacity<sizeof(source))return 0;
    memcpy(out,source,sizeof(source));*bytes=sizeof(source);return 1;
}
static enum sunstone_display_mode_status valid(void *ctx,const struct sunstone_display_mode *mode)
{
    (void)ctx;return a733_dp_mode_valid(mode);
}
static void count_timing(void *ctx,const struct sunstone_display_mode *mode)
{
    assert(sunstone_display_mode_valid(mode));
    ++*(unsigned *)ctx;
}

struct aux_model {
    uint64_t now;
    unsigned address, segment, offset, block, reply_count, reply_bytes, requests;
    unsigned pending_byte, mot;
    uint32_t video[0x904/4];
};
static int armed(void *ctx,const struct sunstone_display_mode *m){(void)ctx;(void)m;return 0;} /* the check never starts the stream */
static int barrier(void *ctx){(void)ctx;return 1;}
static int clock_us(void *ctx,uint64_t *now){*now=++((struct aux_model *)ctx)->now;return 1;}
static int wait_us(void *ctx,uint32_t us,uint64_t deadline)
{
    struct aux_model *m=ctx;
    m->now+=us;return m->now<deadline;
}
static int read_reg(void *ctx,uintptr_t address,unsigned width,uint32_t *value)
{
    struct aux_model *m=ctx;
    assert(width==4);
    switch(address-A733_DP_BASE){
    case TR_AUX_STATUS: *value=AUX_REPLY_RECEIVED;return 1;
    case TR_INTERRUPT_CAUSE:
    case TR_INTERRUPT_STATE:
    case TR_AUX_REPLY_CODE: *value=0;return 1;
    case TR_REPLY_DATA_COUNT: *value=m->reply_bytes;return 1;
    case TR_AUX_REPLY_COUNT: *value=(uint8_t)m->reply_count;return 1;
    case TR_AUX_REPLY_DATA_FIFO:
        assert(m->offset && m->offset<=256 && m->pending_byte<sizeof(source));
        *value=source[m->pending_byte++];return 1;
    default: assert(0);return 0;
    }
}
static int write_reg(void *ctx,uintptr_t address,unsigned width,uint32_t value)
{
    struct aux_model *m=ctx;
    assert(width==4);
    if(address>=A733_DP_BASE+TR_SECOND_STREAM_ENABLE&&address<=A733_DP_BASE+TR_SEC0_AUDIO_ENABLE){
        m->video[(address-A733_DP_BASE)/4]=value;
        return 1;
    }
    switch(address-A733_DP_BASE){
    case TR_AUX_ADDRESS: m->address=value;return 1;
    case TR_AUX_WRITE_FIFO: m->pending_byte=value;return 1;
    case TR_AUX_COMMAND: break;
    default: assert(0);return 0;
    }
    ++m->requests;++m->reply_count;
    switch(value){
    case TR_DP_CMD_REQUEST_I2C_WRITE_MOT:
        m->reply_bytes=0;
        if(m->address==0x30){
            assert(m->block>=2&&!m->mot&&m->pending_byte==m->block/2);
            m->segment=m->pending_byte;
        }else{
            assert(m->address==0x50&&m->segment==m->block/2&&
                   m->pending_byte==(m->block%2)*BLOCK);
            m->offset=m->pending_byte;
        }
        m->mot=1;return 1;
    case TR_DP_CMD_REQUEST_I2C_READ_MOT|15:
    case TR_DP_CMD_REQUEST_I2C_READ|15:
        assert(m->address==0x50&&m->mot&&m->offset<256);
        m->reply_bytes=16;m->pending_byte=m->segment*256+m->offset;
        m->offset+=16;
        assert((m->offset%BLOCK==0)==(value==(TR_DP_CMD_REQUEST_I2C_READ|15)));
        if(m->offset%BLOCK==0){m->mot=0;m->segment=0;++m->block;}
        return 1;
    default: assert(0);return 0;
    }
}
static void check_aux(struct sunstone_display_mode mode,int want,unsigned blocks)
{
    struct aux_model model={0};
    struct a733_dp controller={0};
    const struct a733_dp_config config={
        .ops={armed,read_reg,write_reg,barrier,clock_us,wait_us},.context=&model,
        .mode=mode,.owner=1,.deadline=10000000,.polarity=1,.apb_hz=24000000,
    };
    assert(a733_dp_init(&controller,&config));
    assert(edid(&controller)==want&&model.block==blocks&&!model.mot);
    assert(model.requests==blocks*9+(blocks>2?blocks-2:0));
    if(want){
        assert(controller.result.edid_bytes==256&&!memcmp(controller.result.edid,source,256));
        assert(video_timing(&controller));
        const uint32_t *v=model.video;
        int hd=mode.width==1920;
        assert(v[TR_SRC0_MAIN_STREAM_HTOTAL/4]==(hd?2200u:1650u));
        assert(v[TR_SRC0_MAIN_STREAM_VTOTAL/4]==(hd?1125u:750u));
        assert(v[TR_SRC0_MVID/4]==(hd?148500u:74250u)&&v[TR_SRC0_NVID/4]==540000);
        assert(v[TR_SRC0_USER_DATA_CNT/4]==(hd?1440u:960u));
        assert(v[TR_SRC0_SECOND_DATA_WINDOW/4]==(hd?349u:945u));
        assert(v[TR_SRC0_TU_CONFIG/4]==(hd?0x030d0040u:0x09060040u));
    }
    else assert(controller.result.error==A733_DP_EDID&&controller.result.retained);
}
int main(void)
{
    fill_edid();
    struct sunstone_edid_info info={0};
    uint8_t cta[BLOCK]={2,3,8,0,0x23,9,4,1}; /* two-channel 48 kHz S16 LPCM */
    seal(cta);
    assert(sunstone_display_edid_block(cta,1,&info,NULL,NULL)==SUNSTONE_EDID_OK&&info.lpcm48_stereo);
    info=(struct sunstone_edid_info){0};
    cta[6]=2;seal(cta);
    assert(sunstone_display_edid_block(cta,1,&info,NULL,NULL)==SUNSTONE_EDID_OK&&!info.lpcm48_stereo);
    cta[3]=0x40;seal(cta);
    assert(sunstone_display_edid_block(cta,1,&info,NULL,NULL)==SUNSTONE_EDID_OK&&info.lpcm48_stereo);
    unsigned blocks=0,count=0;
    assert(sunstone_display_edid_blocks(source,&blocks)==SUNSTONE_EDID_OK&&blocks==BLOCKS);
    assert(sunstone_display_edid_scan(source,sizeof(source),&info,count_timing,&count)==SUNSTONE_EDID_OK);
    assert(info.mode_count==BLOCKS-1&&count==info.mode_count&&info.hdmi);
    assert(sunstone_display_edid_scan(source,sizeof(source)-BLOCK,&info,NULL,NULL)==SUNSTONE_EDID_LENGTH);
    static uint8_t oversized[SUNSTONE_DISPLAY_MAX_EDID+BLOCK];
    assert(sunstone_display_edid_scan(oversized,sizeof(oversized),&info,NULL,NULL)==SUNSTONE_EDID_LENGTH);

    uint64_t generation=1;
    const struct sunstone_display_port port={.connector=SUNSTONE_DISPLAY_DP};
    struct sunstone_display_connector_state connector={
        .port=&port,.ops={detect,get_edid,valid},.context=&generation,
    };
    struct sunstone_display_modes modes;
    struct sunstone_display_mode selected;
    assert(sunstone_display_get_modes(&connector,1,scratch,sizeof(scratch),&modes));
    assert(sunstone_display_choose(&connector,&modes,NULL,&selected)==SUNSTONE_MODE_OK);
    assert(selected.width==1280&&selected.height==720);
    const struct sunstone_display_mode original=selected;
    ++generation;
    assert(sunstone_display_detect(&connector,2));
    assert(sunstone_display_choose(&connector,&modes,NULL,&selected)==SUNSTONE_MODE_LINK);

    check_aux(original,1,BLOCKS);
    uint8_t *last=source+(BLOCKS-1)*BLOCK;
    last[5]=0x90; /* Preferred VIC 16 replaces VIC 4. */
    seal(last);
    check_aux(original,0,BLOCKS);
    assert(sunstone_display_get_modes(&connector,3,scratch,sizeof(scratch),&modes));
    assert(sunstone_display_choose(&connector,&modes,NULL,&selected)==SUNSTONE_MODE_OK);
    assert(selected.width==1920&&selected.height==1080);
    check_aux(selected,1,BLOCKS);
    source[sizeof(source)-1]^=1;
    assert(sunstone_display_edid_scan(source,sizeof(source),&info,NULL,NULL)==SUNSTONE_EDID_CHECKSUM);
    assert(info.mode_count==BLOCKS-1);
    check_aux(selected,0,BLOCKS);
    source[BLOCK-1]^=1;
    check_aux(selected,0,1);
    puts("PASS 256 EDID blocks, 255 timings, 720p and 1080p DP transport words, checksum and length refusals");
}
