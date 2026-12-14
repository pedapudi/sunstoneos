/* Host shim of apps/os/os.h for checks/perf-os-model.c: only what
 * apps/os/perf.c uses. */
#ifndef SUNSTONE_OS_H
#define SUNSTONE_OS_H
#include <stddef.h>
#include <stdint.h>
#include "a733_counter_clock.h"
#include "a733_cpu_clock.h"
#include "sunstone_app.h"
void *os_thermal_task_handle(void);
int xTaskNotifyGive(void *task);
/* The boot record (apps/os/os-boot.h), as far as perf.c reads it: this boot's epoch and generation. */
struct os_boot { uint64_t boot_source, epoch, generation, armed_at, watchdog_mode, volume_base, volume_bytes, ready; };
const struct os_boot *os_boot(void);
#endif
