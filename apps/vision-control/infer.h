#ifndef VISION_CONTROL_INFER_H
#define VISION_CONTROL_INFER_H
#include <stdint.h>

/* One task on ss_npu_core() owns this session. Fill the three 224 x 224
 * RGB planes after open and between runs. Stop using them on any error.
 * Each call returns 1 on success or a negative error. A run that returns
 * 0 also restored CPU ownership but the two output bytes differed.
 * Pass NULL for expected when the input has no reference answer.
 * A nonzero cutoff is in system counter ticks. INFER_DROPPED leaves
 * the input with the CPU and actual untouched. */
enum { INFER_DROPPED = 2 };
int infer_open(uint8_t **input);
int infer_run(const uint8_t expected[2], uint8_t actual[2], uint64_t cutoff);
int infer_close(void);
#endif
