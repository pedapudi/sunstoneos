#ifndef SUNSTONE_ADC_H
#define SUNSTONE_ADC_H
/* The general-purpose ADC (GPADC0, A733 manual section 18.12): seven 12-bit channels on dedicated analog pads, converted
 * against the 1.8 V AVCC/VREFP supply (board AVCC is the PMIC's CLDO3). On the Orange Pi Zero 3W channels 0 to 3 observe
 * the board's selection dividers (boot, DDR parameters, board ID, USB upgrade: docs/os-device-services.md), channel 4
 * reaches the display connector, and channels 5 and 6 are not connected.
 *
 * An application opens the converter with the channels it wants and the largest source resistance among them; the OS
 * runs it in continuous mode. Open returns when every selected channel has converted once. Calls block until
 * the OS finishes the request and return 1 on success or -1 on failure. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define SS_ADC_CHANNELS 7u
/* Start continuous conversion on the channels in `channels` (bit n channel n, n < SS_ADC_CHANNELS). source_ohms is the
 * largest Thevenin resistance driving a selected input: the acquisition time is derived from it (more than 10 RC with
 * the 6.4 pF sampling capacitor, manual 18.12.5.2), so a wrong value gives codes that have not settled. 0 takes the
 * hardware's default acquisition time, 2 us, which settles sources up to 31 kOhm; every divider on this board is at
 * most 10.1 kOhm. Opening an open converter with other channels or another resistance restarts it with them. -1 when a
 * channel does not exist, the resistance needs an acquisition time beyond the hardware's 16-bit field (about 42 MOhm),
 * or the converter did not start. */
int ss_adc_open(uint32_t channels, uint32_t source_ohms);
/* The latest 12-bit code (0 to 4095, full scale VREFP) of each channel in `channels` into code[n]; other entries are
 * left as they are. -1 when the converter is not open or a channel was not opened. */
int ss_adc_read(uint32_t channels, uint16_t code[SS_ADC_CHANNELS]);
/* Wait for each requested channel to complete a conversion after the request, then copy the latest codes as
 * above. Channels are sampled in turn and values may repeat. On timeout, return -1 with code untouched and
 * close the converter. Open it again before retrying. */
int ss_adc_read_fresh(uint32_t channels, uint16_t code[SS_ADC_CHANNELS]);
/* What the converter runs at: the channels, the acquisition time and the sample period in 24 MHz cycles, the time the
 * last open took from arming the interrupt to observing all selected channels, and the converter's
 * first failure (0 none; enum in apps/os/adc.c). 1 filled. */
struct ss_adc_info {
    uint32_t channels, acquire_cycles, period_cycles, first_conversion_us, fault, fault_detail;
};
int ss_adc_info(struct ss_adc_info *);
/* Stop conversion, hold the converter in reset with its clock gated and return its clock lease. 1 closed. */
int ss_adc_close(void);

#ifdef __cplusplus
}
#endif
#endif
