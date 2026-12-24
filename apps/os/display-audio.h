/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Fixed PCM subset adapted from Allwinner dw_avp.c and dw_fc.c, Linux
 * 2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f.
 * Copyright (C) 2016 Allwinner.
 * Licensed under GNU General Public License version 2, as is, without warranty. */

/* The display owner lends only the audio sampler while RGB8 video runs.
 * Mute before gating the sampler. Preserve every other MC_CLKDIS bit. */
static int hdmi_audio_stop(void)
{
    return hfield(0x1063,0xf0,0xf0)&&hfield(0x10e3,9,0)&&hfield(0x10b7,3,0)&&hfield(0x4001,8,8)?1:-1;
}
static int hdmi_audio_start(uint32_t pixel_hz)
{
    if(pixel_hz!=74250000&&pixel_hz!=148500000)return 0;
    if(!hfield(0x1063,0xf0,0xf0)||!hfield(0x3102,12,12)||!hfield(0x3104,16,16))return -1;
    /* Status is W1C. FIFO and sampler resets are commands. */
    os_owner_wr8(HDMI+0x103,0x1b);
    os_owner_wr8(HDMI+0x3100,os_owner_rd8(HDMI+0x3100)|0x80);
    os_owner_sleep_us(6);
    os_owner_wr8(HDMI+0x4002,(uint8_t)(os_owner_rd8(HDMI+0x4002)&~8u));
    /* At either TMDS clock, N=6144 gives 48 kHz with automatic CTS.
     * Trigger the calculation after writing N and allow 5 ms to settle. */
    static const struct step acr[]={
        {0x3205,0xf0,0},{0x3202,15,0},{0x3201,0xff,0x18},{0x3200,0xff,0}
    };
    if(!hfields(acr,sizeof acr/sizeof *acr))return -1;
    os_owner_wr8(HDMI+0x3205,0);
    os_owner_sleep_us(5001);
    /* Only check manual mode and N shift. The low nibble belongs to the generated CTS. */
    if(os_owner_rd8(HDMI+0x3205)&0xf0)return -1;
    /* I2S input 0, stereo layout, channel status and Audio InfoFrame. */
    static const struct step pcm[]={
        {0x3100,0x2f,0x21},{0x3101,0xff,16},{0x3103,7,4},{0x3206,7,4},
        {0x1063,1,0},{0x1065,0xff,0xee},{0x1066,0xff,0xff},
        {0x1067,0x31,1},{0x1068,0xff,0},{0x1069,0x7f,0},
        {0x106a,0xff,0x42},{0x106b,0xff,0x86},{0x106c,0xff,0x31},
        {0x106d,0xff,0x75},{0x106e,0x3f,2},{0x106f,0xff,0xd2},
        {0x1025,0x7f,0x10},{0x1026,0x37,0},{0x1027,0xff,0},{0x1028,0x1f,0},
        /* Schedule and transmit ACR and Audio InfoFrames alongside GCP and AVI. */
        {0x10b7,3,3},{0x10e3,9,9},{0x4001,8,0}
    };
    return hfields(pcm,sizeof pcm/sizeof *pcm)?1:-1;
}
