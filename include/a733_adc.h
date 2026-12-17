#ifndef SUNSTONE_A733_ADC_H
#define SUNSTONE_A733_ADC_H
#include "a733_clock_leases.h"
#include "a733_fault_block.h"
#define A733_ADC_CHANNELS 4u
#define A733_ADC_INTID 70u /* A733 DTS SPI38, not the generic manual IRQ93. */
enum a733_adc_result {A733_ADC_PENDING,A733_ADC_BUSY,A733_ADC_READY,A733_ADC_AGAIN,A733_ADC_SAMPLE,A733_ADC_RETAINED,A733_ADC_INVALID,A733_ADC_STOPPED};
struct a733_adc_config {uint64_t owner,handoff,startup_deadline_us;uint32_t apb1,apb1_hz;unsigned configure_adc_clock;};
/* mask selects channels0..3 for compare windows (manual18.12.8.14): low
 * pending reports a code under low[i], high pending a code over high[i].
 * Each selected window needs low<high<=4095; unselected channels keep zero. */
struct a733_adc_thresholds {unsigned mask;uint16_t low[A733_ADC_CHANNELS],high[A733_ADC_CHANNELS];};
struct a733_adc_sample {uint64_t observed_us[A733_ADC_CHANNELS];uint32_t sequence,valid;uint16_t code[A733_ADC_CHANNELS];};
struct a733_adc_ops {
 int (*now_us)(void *,uint64_t *);
 int (*current)(void *);
 /* Authenticate exact token/config, passive board straps0..3, input0..VCC-ADC,
  * safe/stable AVCC and internal reference, source impedance<=1Mohm, no test
  * injection/FIFO/DMA/old handlers/remote writers, mappings/security and qualified
  * recovery. INTID70 is owned/masked before startup. Cold parent setup excludes
  * every THS/ADC consumer. Shared GPADC24M permits adoption only, never retune.
  * A fault retains its resources; software
  * deadlines cannot recover stalled MMIO. No pad or reference writes are allowed. */
 int (*authorize)(void *,const struct a733_adc_config *,const struct a733_clock_token *);
 /* enter:1 acquired,0 busy,negative denial without ownership. */
 int (*enter)(void *,uint64_t);void (*leave)(void *);void (*retain)(void *);
 int (*read)(void *,uintptr_t,uint32_t *);int (*write)(void *,uintptr_t,uint32_t);
};
#endif
