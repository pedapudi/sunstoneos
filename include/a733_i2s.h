#ifndef SUNSTONE_A733_I2S_H
#define SUNSTONE_A733_I2S_H

#include <stdint.h>

#define A733_I2S0_BASE UINT32_C(0x02532000)
#define A733_I2S0_RXFIFO (A733_I2S0_BASE + 0x10u)
#define A733_I2S0_TXFIFO (A733_I2S0_BASE + 0x20u)
#define A733_I2S0_DMA_REQUEST 3u
#define A733_I2S3_BASE UINT32_C(0x02535000)
#define A733_I2S3_TXFIFO (A733_I2S3_BASE + 0x20u)
#define A733_I2S3_DMA_REQUEST 6u

/* Normal I2S, two wire slots, MSB first, CPU supplies BCLK and LRCK.
 * container_bits is 16 or 32; slot_bits is 16 or 32 and >= container_bits.
 * Mono selects first_slot 0 or 1; stereo must start at slot 0.
 * A 24-bit microphone uses a raw 32-bit container and 32-bit slot. Its data
 * alignment, valid bits, sign, and padding require the sensor's contract.
 * The planner performs no sample conversion or implicit sign extension. */
struct a733_i2s_format {
    uint32_t module_hz, rate_hz, mclk_hz; /* Actual leased module clock; 0 disables MCLK. */
    unsigned container_bits, slot_bits, channels, first_slot;
};
struct a733_i2s_plan {
    struct a733_i2s_format format;
    uint32_t ctl, fmt0, clkdiv, chcfg, rxchsel, rxmap3;
    uint32_t pb_mask; /* PB5/6/8, optionally PB4; every selected pin uses function 3. */
    unsigned dma_width, frame_bytes;
};

/* The two I2S0 parents provide exact 32-bit stereo slot clocks. The
 * divider planner still rejects rates outside the supported ratios. */
static inline uint32_t a733_i2s_module_hz(uint32_t rate_hz)
{
    return rate_hz % 11025u == 0 ? 22579200u : 24576000u;
}

/* Pure divider and register planner. No I/O or output mutation on refusal.
 * Exact integer clock ratios only. */
int a733_i2s_plan(const struct a733_i2s_format *, struct a733_i2s_plan *);

/* Verify the normalized 24 MHz PLL_REF parent feeding the audio PLLs from OSC (0x07090160)
 * and PLL_REF (CCU+0x00). Pure register-word check; no MMIO. */
int a733_i2s_ref_valid(uint32_t osc, uint32_t ref);

#endif
