/* SPDX-License-Identifier: MIT */
#ifndef CUBE_ADMISSION_H
#define CUBE_ADMISSION_H
#include "sunstone_app.h"

struct cube_admission {
    struct ss_thermal_status entering, admitted;
};

/* Only the Vulkan owner task arms a sample in its static report.
 * The next admission consumes it. NULL cancels an unused sample. */
void cube_measure_admission(struct cube_admission *sample);
#endif
