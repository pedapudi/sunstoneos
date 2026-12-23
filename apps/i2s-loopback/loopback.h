#ifndef SUNSTONE_I2S_LOOPBACK_H
#define SUNSTONE_I2S_LOOPBACK_H
#include <stdint.h>

/* Only the internal loopback image receives the transmitted period and
 * its silent burst. Read after ss_i2s_play_done reports retirement. */
enum { LOOP_TAIL = 8, LOOP_SAMPLES = 4096 - LOOP_TAIL };
extern int16_t i2s_received[LOOP_SAMPLES + LOOP_TAIL];
struct i2s_tx_observation { uint32_t txcnt, ista, fsta; };
extern struct i2s_tx_observation i2s_queue_end, i2s_drain;

#endif
