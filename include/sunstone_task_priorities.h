/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_TASK_PRIORITIES_H
#define SUNSTONE_TASK_PRIORITIES_H

/* Standard images and existing applications use levels 0 through 7. */
#define SS_TASK_PRIORITY_STANDARD_TOP 7

/* Selection and publication use a uint32_t priority bitmap. */
#define SS_TASK_PRIORITY_BITS 32

#ifndef SUNSTONE_TASK_PRIORITY_MAX
#define SUNSTONE_TASK_PRIORITY_MAX SS_TASK_PRIORITY_STANDARD_TOP
#endif
#if SUNSTONE_TASK_PRIORITY_MAX < 0 || SUNSTONE_TASK_PRIORITY_MAX >= SS_TASK_PRIORITY_BITS
#error "The declared task priority does not fit the scheduler's 32-bit priority bitmap"
#endif

/* Keep the standard service and application levels available in every image. */
#define SS_TASK_PRIORITY_COUNT (1 + (SUNSTONE_TASK_PRIORITY_MAX > SS_TASK_PRIORITY_STANDARD_TOP ? \
                                    SUNSTONE_TASK_PRIORITY_MAX : SS_TASK_PRIORITY_STANDARD_TOP))

#endif
