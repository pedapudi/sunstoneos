#ifndef SUNSTONE_ACCEL_PRIORITY_H
#define SUNSTONE_ACCEL_PRIORITY_H

/* Select a GPU compute context or NPU FIFO explicitly. A zero-initialized
 * descriptor uses normal priority. Values identify classes, not CPU ranks
 * or firmware encodings. Priority cannot interrupt an active NPU graph. */
enum ss_accel_priority { SS_ACCEL_NORMAL = 0, SS_ACCEL_LOW, SS_ACCEL_HIGH };

static inline int ss_accel_priority_valid(enum ss_accel_priority p)
{
    return p == SS_ACCEL_NORMAL || p == SS_ACCEL_LOW || p == SS_ACCEL_HIGH;
}

#endif
