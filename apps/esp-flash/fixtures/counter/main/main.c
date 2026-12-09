/* SPDX-License-Identifier: Apache-2.0 */
/* Prints its name, the running partition and a counter on the USB-Serial-JTAG console every 500 ms. */
#include <stdio.h>
#include <string.h>
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

void app_main(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    printf("espflash-counter running from %s at 0x%lx\n", running->label, (unsigned long)running->address);
    for(unsigned n = 0;; n++) {
        printf("counter %u\n", n);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}
