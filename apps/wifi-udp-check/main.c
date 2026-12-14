/* wifi-udp-check: read the peer from /input/peer, open the Wi-Fi station (its first
 * ss_radio_status call), hand the peer to the radio client
 * (client.c), which runs one fragmented UDP exchange once the station has its address, and publish the result.
 * /input/peer is INPUT_BYTES long: the peer's IPv4 address in network order, then the exchange's token. */
#include "sunstone_app.h"
#include "check.h"
#include <string.h>

struct wifi_udp_check check;

void wifi_udp_check_init(void);
void wifi_udp_check_main(void);

void wifi_udp_check_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}

static void read_peer(uint8_t input[INPUT_BYTES])
{
    uint64_t size = 0;
    int directory = 0;
    if (ss_storage_files(1, 512) || ss_file_stat("/input/peer", &size, &directory) || directory || size != INPUT_BYTES)
        ss_fail(0xa61);
    const int fd = ss_file_open("/input/peer", SS_FILE_READ);
    if (fd < 0) ss_fail(0xa61);
    const long got = ss_file_read(fd, 0, input, INPUT_BYTES);
    (void)ss_file_close(fd);
    if (got != INPUT_BYTES) ss_fail(0xa61);
}

void wifi_udp_check_main(void)
{
    uint8_t input[INPUT_BYTES];
    read_peer(input);
    check.peer = (uint32_t)input[0] << 24 | (uint32_t)input[1] << 16 | (uint32_t)input[2] << 8 | input[3];
    memcpy(check.token, input + 4, sizeof(check.token));
    /* The exchange runs in the radio client, which exists once the station is built: the first ss_radio_status call opens
     * the station. */
    struct ss_radio_status radio_status;
    ss_radio_status(&radio_status);
    atomic_store_explicit(&check.requested, 1, memory_order_release);
    const TaskHandle_t client = atomic_load_explicit(&check.client_task, memory_order_acquire);
    if (client) xTaskNotifyGive(client);
    while (!atomic_load_explicit(&check.done, memory_order_acquire)) {
        ss_radio_status(&radio_status);
        if (ss_stop_requested() || radio_status.done) ss_fail_value(0xa62, radio_status.stage);
        ss_progress();
        /* The client wakes the main task when the exchange is done, the radio owner at each change of the station. */
        ss_wait_until(UINT64_MAX);
    }
    ss_finish(&check.result, sizeof(check.result));
}
