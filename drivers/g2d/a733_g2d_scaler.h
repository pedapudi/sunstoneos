/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef A733_G2D_SCALER_H
#define A733_G2D_SCALER_H
#include <stdint.h>

extern const uint32_t a733_g2d_linear[32];
extern const uint32_t a733_g2d_lanczos[512];

/* g2d_scal.c g2d_vsu_calc_fir_coef selects 32 phases from a step with
 * 19 fractional bits. Ratios of five or more share the last bank. */
static inline const uint32_t *a733_g2d_filter(uint32_t step)
{
    const uint32_t ratio = step >> 16, whole = ratio >> 3, part = ratio & 7;
    const uint32_t bank = whole == 0 ? 1 : whole == 1 ? 1 + part : whole == 2 ? 9 + (part >> 1) :
                          whole == 3 ? 13 : whole == 4 ? 14 : 15;
    return a733_g2d_lanczos + bank * 32;
}
#endif
