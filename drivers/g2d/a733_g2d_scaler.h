/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef A733_G2D_SCALER_H
#define A733_G2D_SCALER_H
#include <stdint.h>

extern const uint32_t a733_g2d_linear[32];
extern const uint32_t a733_g2d_lanczos[512];

const uint32_t *a733_g2d_filter(uint32_t step);
#endif
