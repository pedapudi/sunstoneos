#ifndef SUNSTONE_MPU6050_H
#define SUNSTONE_MPU6050_H

#include <stdint.h>

struct mpu6050_sample {
    uint64_t ticks;   /* 24 MHz counter at data-ready interrupt entry */
    uint64_t skipped; /* serviced edges omitted since open or last sample */
    int16_t accel[3]; /* XYZ, 16384 counts/g */
    int16_t gyro[3];  /* XYZ, 131 counts/(degree/s) */
};

/* One task owns TWI0 and header pin 36 from open to close.
 * Open at 50, 100 or 200 Hz. Each call returns 1 on success or -1 on
 * failure. After a read error close before restarting. */
int mpu6050_open(unsigned hz);
int mpu6050_read(struct mpu6050_sample *sample);
int mpu6050_close(void);

#endif
