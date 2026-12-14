#include "a733_usb_platform_native.h"
#define CCU UINT32_C(0x02002000)
#define USB UINT32_C(0x04100000)
#define BIT(n) (UINT32_C(1)<<(n))
static int readable(uintptr_t a)
{
    if (a==UINT32_C(0x07090160) || a==UINT32_C(0x070101ac)) return 1;
    if (a>=CCU && a<CCU+0x2000) switch (a-CCU) {
    case 0:case 0xa0:case 0xa8:case 0xac:case 0x500:case 0x580:case 0x588:
    case 0x5a4:case 0x5c0:case 0x5e0:case 0x1300:case 0x1304:case 0x1308:
    case 0x130c:case 0x1340:case 0x1908:case 0x1988:return 1;
    default:return 0;
    }
    if (a>=USB+0x540 && a<=USB+0x630 && !((a-USB-0x540)%16)) return 1;
    return a==USB+0x40 || a==USB+0x48 || a==USB+0x50 || a==USB+0x400 ||
        a==USB+0x410 || a==USB+0x418 || a==USB+0x420 || a==USB+0x500;
}
int a733_usb_platform_native_read(void *cookie,uintptr_t a,uint32_t *v)
{
    (void)cookie;if (!v || !readable(a)) return 0;
    __asm__ volatile("dsb sy" ::: "memory");
    *v=*(volatile const uint32_t *)a;
    __asm__ volatile("dsb sy" ::: "memory");return 1;
}
int a733_usb_platform_native_write(void *cookie,uintptr_t a,uint32_t v)
{
    (void)cookie;uint32_t mask,w1c=0;
    if (a==CCU+0x1340) mask=0x87000000;
    else if (a==CCU+0x1300) mask=BIT(31)|BIT(30);
    else if (a==CCU+0x1304) mask=0x01110111;
    else if (a==USB+0x40) mask=BIT(6);
    else if (a==USB+0x48) mask=UINT32_MAX;
    else if (a==USB+0x50) mask=255;
    else if (a==USB+0x500) mask=65535;
    else if (a==USB+0x410) mask=0xa8;
    else if (a==USB+0x418) mask=0xf3f;
    else if (a==USB+0x420) mask=1;
    else if (a==USB+0x400) {mask=0xf00f;w1c=0x70;}
    else return 0;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t old=*(volatile const uint32_t *)a;
    if (((v^old)&~(mask|w1c)) || (v&w1c)) return 0;
    if (a==USB+0x420 && (old&~v&mask)) return 0;
    /* USB0's resets and gates: any may be asserted or gated off (the block reset); only the PHY reset (CCU+0x1300
     * bit 30) and the device reset and gate (CCU+0x1304 bits 24, 8) may be released or opened. */
    if (a==CCU+0x1300 && (~old&v&BIT(31))) return 0;
    if (a==CCU+0x1304 && (~old&v&mask&~(BIT(24)|BIT(8)))) return 0;
    if ((a==USB+0x40 || a==USB+0x48 || a==USB+0x50 || a==USB+0x500) && (v&mask)) return 0;
    if (a==CCU+0x1340 && (((old^v)&0x07000000) && ((old|v)&BIT(31)))) return 0;
    if (a==CCU+0x1340 && ((v>>24)&7)>1) return 0;
    if (a==USB+0x410 && (v&mask)!=0x20) return 0;
    if (a==USB+0x418 && (v&mask)!=0x806) return 0;
    if (a==USB+0x400 && ((v&15) ||
        ((v&0xf000)!=0xf000 && ((v^old)&0xf000)))) return 0;
    /* PCTL is the byte register at USB0+0x40, packed with DEVCTL, EPIND and
     * VEND0. The pinned BSP, TinyUSB and the matched ROM write it with a byte
     * store; a word store left SoftConn set on the board. */
    if (a==USB+0x40) *(volatile uint8_t *)a=(uint8_t)v;
    else *(volatile uint32_t *)a=v;
    __asm__ volatile("dsb sy" ::: "memory");return 1;
}
