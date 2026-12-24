/* SPDX-License-Identifier: Apache-2.0 */
/* TinyUSB class and owner adapter. Model only host requests and completions. */
#include "tusb.h"
#include "host/usbh_pvt.h"
#include "uac.h"
#include <assert.h>

enum { DEVICE = 4, EP = 0x82 };
/* UAC1 microphone terminal -> USB streaming terminal. Alternate 1 offers
 * 8 kHz and 16 kHz. Asynchronous input allows one extra sample per ms. */
static const uint8_t descriptors[] = {
    9,4,0,0,0,1,1,0,0,
    9,0x24,1,0,1,30,0,1,1,
    12,0x24,2,1,1,2,0,1,0,0,0,0,
    9,0x24,3,2,1,1,0,1,0,
    9,4,1,0,0,1,2,0,0,
    9,4,1,1,1,1,2,0,0,
    7,0x24,1,2,1,1,0,
    14,0x24,2,1,1,2,16,2,0x40,0x1f,0,0x80,0x3e,0,
    9,5,EP,5,34,0,1,0,0,
    7,0x25,1,1,0,0,0
};

static tuh_xfer_t control;
static uint8_t *armed;
static unsigned alt, sets;
void usbh_driver_set_config_complete(uint8_t address,uint8_t itf) { assert(address==DEVICE && !itf); }
tusb_speed_t tuh_speed_get(uint8_t address) { assert(address==DEVICE); return TUSB_SPEED_FULL; }
bool tuh_edpt_open(uint8_t address,const tusb_desc_endpoint_t *e)
{
    assert(address==DEVICE && e->bEndpointAddress==EP && e->bmAttributes.xfer==TUSB_XFER_ISOCHRONOUS);
    assert(e->wMaxPacketSize==34 && e->bInterval==1);
    return true;
}
bool tuh_edpt_close(uint8_t address,uint8_t ep) { assert(address==DEVICE && ep==EP && !armed); return true; }
bool usbh_edpt_busy(uint8_t address,uint8_t ep) { assert(address==DEVICE && ep==EP); return armed!=NULL; }
bool usbh_edpt_claim(uint8_t address,uint8_t ep) { return !usbh_edpt_busy(address,ep); }
bool usbh_edpt_xfer_with_callback(uint8_t address,uint8_t ep,uint8_t *buffer,uint16_t bytes,
                                  tuh_xfer_cb_t cb,uintptr_t user)
{
    assert(!usbh_edpt_busy(address,ep) && !cb && !user && bytes==34 && alt==1 && sets);
    armed=buffer;
    return true;
}
bool tuh_interface_set(uint8_t address,uint8_t itf,uint8_t setting,tuh_xfer_cb_t cb,uintptr_t user)
{
    assert(!control.complete_cb && address==DEVICE && itf==1 && setting<=1);
    alt=setting;
    control=(tuh_xfer_t){.daddr=address,.complete_cb=cb,.user_data=user};
    return true;
}
bool tuh_control_xfer(tuh_xfer_t *x)
{
    assert(!control.complete_cb && alt==1 && x->daddr==DEVICE);
    assert(x->setup->bmRequestType==0x22 && x->setup->bRequest==1 && x->setup->wValue==0x100);
    assert(x->setup->wIndex==EP && x->setup->wLength==3 && !memcmp(x->buffer,"\x80\x3e\0",3));
    ++sets;
    control=*x;
    control.setup=NULL;
    control.actual_len=3;
    return true;
}
static void complete(void)
{
    tuh_xfer_t x=control;
    control.complete_cb=NULL;
    x.result=XFER_RESULT_SUCCESS;
    x.complete_cb(&x);
}
static void packet(unsigned bytes)
{
    assert(armed && bytes<=34);
    for(unsigned i=0;i<bytes;i++) armed[i]=(uint8_t)(0x81+i);
    armed=NULL;
    assert(audioh_xfer_cb(DEVICE,EP,XFER_RESULT_SUCCESS,bytes));
}
int main(void)
{
    int16_t pcm[32];
    assert(audioh_init());
    assert(audioh_open(0,DEVICE,(const tusb_desc_interface_t *)descriptors,sizeof(descriptors))==sizeof(descriptors));
    assert(audioh_set_config(DEVICE,0));
    assert(usb_audio_start(0,44100)==-1 && !control.complete_cb);
    assert(usb_audio_start(0,16000)==1 && usb_audio_read(pcm,32)==0);
    complete(); complete();
    packet(30); packet(34);
    assert(usb_audio_read(pcm,32)==32 && pcm[0]==(int16_t)0x8281 && pcm[15]==pcm[0] && pcm[31]==(int16_t)0xa2a1);
    packet(31);
    assert(usb_audio_read(pcm,32)==-1);
    assert(usb_audio_stop()==0 && !alt);
    packet(32); /* The last IN drains after the owner requests alternate zero. */
    complete();
    assert(!armed && usb_audio_stop()==1);
    assert(usb_audio_start(0,16000)==1);
    complete(); complete();
    for (unsigned bytes=0;bytes<=CFG_TUH_AUDIO_STREAM_BUFSIZE;bytes+=32) packet(32);
    assert(usb_audio_read(pcm,32)==-1); /* TinyUSB overwrote unread samples. */
    armed=NULL;
    assert(audioh_xfer_cb(DEVICE,EP,XFER_RESULT_FAILED,0) && !armed);
    assert(usb_audio_stop()==-1);
    audioh_close(DEVICE);
    assert(usb_audio_read(pcm,32)==-1 && usb_audio_start(0,16000)==-1);
    return 0;
}
