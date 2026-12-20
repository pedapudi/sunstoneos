/* Card selection uses the admitted fixed record; no parameter edit during scan.
 * Reads the A733 THS DDR sensor (channel 1) before admission and closes THS
 * gate/reset before returning so OS thermal startup finds its reset state. */
#include <stdint.h>
#include "a733_card_ddr_decision.h"
#define CONFIG ((const uint32_t *)0x47ac8)
extern uint32_t card_admit(const uint8_t *, uint32_t, uint32_t, int32_t, uint32_t, uint32_t);
extern uint32_t restore_write(void), restore_check(uint32_t);
extern void card_read(uint32_t, uint32_t, uint8_t *);
extern void card_stop(uint32_t) __attribute__((noreturn));
#define MAIL ((volatile uint32_t *)0x86000)
#define THS_CCU_GPADC24M 0x02002fc0u
#define THS_CCU_BGR 0x02002fe4u
#define THS_BASE 0x02522000u
#define THS_SID 0x03006244u
#define THS_POLL_TICKS 1200000ull /* 50 ms at 24 MHz; 2-sample conversion is ~10 ms. */
#define THS_POLL_ITERS 1000000u
#define REG32(a) (*(volatile uint32_t *)(a))

static void barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static uint64_t counter64(void)
{
    uint32_t lo, hi;
    __asm__ volatile("isb\n\tmrrc p15, 0, %0, %1, c14" : "=r"(lo), "=r"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static int32_t ths_temp_mc(uint32_t code)
{
    return code > 1769u ? ((int32_t)code - 2822) * -62 : ((int32_t)code - 2835) * -59;
}
/* One-shot read of THS channel 1 (DDR) matching drivers/thermal/a733_thermal.c
 * and apps/os/thermal.c. Restores THS BGR to reset/gated (and GPADC24M if we
 * opened it) on every path before returning. */
static uint32_t read_ddr_temp(int32_t *out_mc)
{
    uint32_t w0 = REG32(THS_SID), w1 = REG32(THS_SID + 4u);
    uint32_t ft = w0 & 4095u;
    uint32_t fcode = ((w0 >> 24) | (w1 << 8)) & 4095u;
    if (!ft || ft == 4095u || !fcode || fcode == 4095u) return 0;
    int32_t delta = ((int32_t)ft * 100 - ths_temp_mc(fcode)) / -62;
    int32_t corr = 2048 - delta;
    if (corr < 0 || corr > 4095) return 0;
    if (REG32(THS_CCU_BGR) & 0x10001u) return 0;
    uint32_t orig_gpadc = REG32(THS_CCU_GPADC24M);
    uint32_t opened_gpadc = !(orig_gpadc & 0x80000000u);
    if (opened_gpadc) {
        REG32(THS_CCU_GPADC24M) = (orig_gpadc & ~0x0700001fu) | 0x80000000u;
        barrier();
    }
    REG32(THS_CCU_BGR) = 0x10000u;
    barrier();
    REG32(THS_CCU_BGR) = 0x10001u;
    barrier();
    uint32_t ok = 0;
    if (!(REG32(THS_BASE + 0x04u) & 31u)) {
        REG32(THS_BASE + 0xa0u) = (REG32(THS_BASE + 0xa0u) & 0x0000ffffu) | ((uint32_t)corr << 16);
        REG32(THS_BASE + 0x00u) = 0x01df002fu;
        REG32(THS_BASE + 0x08u) = (REG32(THS_BASE + 0x08u) & 0xfffu) | (28u << 12);
        REG32(THS_BASE + 0x30u) = (REG32(THS_BASE + 0x30u) & ~7u) | 5u;
        REG32(THS_BASE + 0x20u) = 31u;
        barrier();
        REG32(THS_BASE + 0x04u) = 2u;
        barrier();
        uint64_t start = counter64();
        for (uint32_t i = 0; i < THS_POLL_ITERS; ++i) {
            if (REG32(THS_BASE + 0x20u) & 2u) {
                uint32_t code = REG32(THS_BASE + 0xc4u) & 4095u;
                REG32(THS_BASE + 0x20u) = 2u;
                if (code && code <= 4095u) {
                    *out_mc = ths_temp_mc(code);
                    ok = 1;
                }
                break;
            }
            if (counter64() - start >= THS_POLL_TICKS) break;
        }
        REG32(THS_BASE + 0x04u) = 0u;
        REG32(THS_BASE + 0x20u) = 31u;
        barrier();
    }
    REG32(THS_CCU_BGR) = 0x10000u;
    barrier();
    REG32(THS_CCU_BGR) = 0u;
    barrier();
    if (opened_gpadc) {
        REG32(THS_CCU_GPADC24M) = orig_gpadc;
        barrier();
    }
    return ok;
}
static uint32_t word(const uint8_t *p) { return *(const uint32_t *)p; }
static uint32_t crc(const uint8_t *p, uint32_t n)
{
    uint32_t c=~0u;
    while(n--) {
        c ^= *p++;
        for(uint32_t b=0;b<8;++b) c=(c>>1)^(0xedb88320u&(0u-(c&1)));
    }
    return ~c;
}
static uint32_t load(uint32_t sector, uint8_t *r, uint32_t temp_valid, int32_t temp_mc)
{
    card_read(sector,1,r);
    if(word(r)!=0x33375341u || word(r+4)!=0x4e525444u) return A733_CARD_DDR_REC_MAGIC;
    if(word(r+8)!=1u || word(r+12)!=128u) return 1u;
    if(crc(r,124)!=word(r+124)) return 2u;
    if(!(word(r+24)|word(r+28))) return A733_CARD_DDR_REC_GEN_ZERO;
    uint32_t n=word(r+16);
    if(!n || n>0x6000u-128u) return A733_CARD_DDR_REC_LENGTH;
    for(uint32_t i=0;i<(n+511u)/512u;++i) card_read(sector+1u+i,1,r+128+512u*i);
    return card_admit(r,0,temp_valid,temp_mc,CONFIG[2]&1u,CONFIG[8]);
}
uint32_t card_select(void)
{
    int32_t temp_mc = (int32_t)0x80000000u;
    uint32_t temp_valid = read_ddr_temp(&temp_mc);
    MAIL[20]=temp_valid; MAIL[21]=(uint32_t)temp_mc;
    uint8_t *a=(uint8_t *)0xa0000,*b=(uint8_t *)0xa7000;
    uint32_t ea=load(CONFIG[3],a,temp_valid,temp_mc),eb=load(CONFIG[4],b,temp_valid,temp_mc);
    uint32_t va=(ea==0u),vb=(eb==0u);
    MAIL[17]=va; MAIL[18]=vb;
    if(!va && !vb) {
        MAIL[1]=a733_card_ddr_decision(A733_CARD_DDR_OUTCOME_DECLINED,A733_CARD_DDR_STEP_RECORD,
                                       ((eb&0xffu)<<8)|(ea&0xffu));
        MAIL[0]=A733_CARD_DDR_MAGIC;
        barrier();
        return 0;
    }
    if(vb && (!va || word(b+28)>word(a+28) ||
               (word(b+28)==word(a+28) && word(b+24)>word(a+24)))) {
        for(uint32_t i=0;i<128+word(b+16);++i) a[i]=b[i];
        MAIL[19]=2;
    } else MAIL[19]=1;
    if(card_admit(a,1,temp_valid,temp_mc,CONFIG[2]&1u,CONFIG[8])) card_stop(14);
    MAIL[14]=1;
    return 1;
}
uint32_t card_finish(uint32_t size)
{
    uint32_t error=restore_check(size);
    if(error) card_stop(error);
    MAIL[14]=0;
    MAIL[1]=a733_card_ddr_decision(A733_CARD_DDR_OUTCOME_RESTORED,A733_CARD_DDR_STEP_NONE,
                                   MAIL[19]&0xffffu);
    MAIL[0]=A733_CARD_DDR_MAGIC;
    barrier();
    return size;
}
