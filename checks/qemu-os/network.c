/* Test of checks/qemu-os-boot.py ('network-loopback'): the image's FreeRTOS+TCP, with its storage from the unified ledger
 * as the OS serves it (sunstone_net_memory in apps/os/large.c: EL1-only blocks, which the virtual board enforces), carries
 * one TCP stream over the stack's own loopback interface (portable/NetworkInterface/loopback).
 *
 * A board task stands in for the radio owner. Once the session is admitted it starts the stack as the owner does
 * (drivers/net/aic8800_network.c): the frames from sunstone_net_memory, then FreeRTOS_IPInit_Multi, which creates the IP
 * task; whether that task starts at EL1 is the image's own decision (os_radio_task_privileged). A server task and the
 * board task, standing in for the radio client, then pass STREAM_BYTES over one connection and compare every byte. Both
 * are privileged as the owner and client are in apps/board/main.c, through a wrapper of the image's privilege hook.
 * The test application (network-main.c) waits for network_result and finishes with it.
 *
 * The board otherwise has no heap (platform/qemu-os/board.c), so the stack's small allocations (sockets, semaphores) come
 * from an arena here; the image takes them from heap_4. */
#include "FreeRTOS.h"
#include "task.h"
#include "FreeRTOS_IP.h"
#include "FreeRTOS_Sockets.h"
#include "FreeRTOS_Routing.h"
#include "NetworkBufferManagement.h"
#include "os.h"
#include <string.h>

#define STREAM_BYTES (1u << 20)
#define PORT 5001u

volatile uint64_t network_result[4];      /* tag, bytes received, mismatches, status (0 = passed) */

/* ---- Small allocations ---------------------------------------------------- */
static _Alignas(16) uint8_t arena[256 * 1024];
static size_t arena_used;
void *__wrap_pvPortMalloc(size_t bytes)
{
    void *p = NULL;
    taskENTER_CRITICAL();
    bytes = (bytes + 15u) & ~(size_t)15u;
    if (bytes <= sizeof arena - arena_used) { p = arena + arena_used; arena_used += bytes; }
    taskEXIT_CRITICAL();
    return p;
}
void __wrap_vPortFree(void *p) { (void)p; }
void sunstone_net_stack_free(void *p) { (void)p; }

/* ---- The stack's hooks, as the radio's network adapter and service supply them ---- */
static uint8_t (*frames)[1536];
size_t uxNetworkInterfaceAllocateRAMToBuffers(NetworkBufferDescriptor_t descriptors[ipconfigNUM_NETWORK_BUFFER_DESCRIPTORS])
{
    for (unsigned i = 0; i < ipconfigNUM_NETWORK_BUFFER_DESCRIPTORS; ++i) {
        NetworkBufferDescriptor_t *p = &descriptors[i];
        memcpy(frames[i], &p, sizeof p);
        p->pucEthernetBuffer = frames[i] + ipBUFFER_PADDING;
    }
    return sizeof frames[0] - ipBUFFER_PADDING;
}
static uint32_t random_state = 0x2545f491u;
BaseType_t xApplicationGetRandomNumber(uint32_t *value)
{
    random_state ^= random_state << 13; random_state ^= random_state >> 17; random_state ^= random_state << 5;
    *value = random_state;
    return pdTRUE;
}
uint32_t ulApplicationGetNextSequenceNumber(uint32_t source, uint16_t sport, uint32_t destination, uint16_t dport)
{
    (void)source; (void)sport; (void)destination; (void)dport;
    uint32_t v;
    (void)xApplicationGetRandomNumber(&v);
    return v;
}
static volatile int network_up;
void vApplicationIPNetworkEventHook_Multi(eIPCallbackEvent_t event, NetworkEndPoint_t *endpoint)
{ (void)endpoint; if (event == eNetworkUp) network_up = 1; }
eDHCPCallbackAnswer_t xApplicationDHCPHook_Multi(eDHCPCallbackPhase_t phase, NetworkEndPoint_t *endpoint, IP_Address_t *address)
{ (void)phase; (void)endpoint; (void)address; return eDHCPContinue; }
void sunstone_net_ip_event(unsigned event, void *data) { (void)event; (void)data; }
void sunstone_net_ip_step(void) {}
int sunstone_net_tx_room(void) { return 1; }

/* ---- The stream ------------------------------------------------------------- */
static uint8_t pattern(uint32_t i) { return (uint8_t)(i * 7u + 3u); }
static struct freertos_sockaddr address(void)
{
    struct freertos_sockaddr a = {.sin_len = sizeof a, .sin_family = FREERTOS_AF_INET, .sin_port = FreeRTOS_htons(PORT)};
    a.sin_address.ulIP_IPv4 = FreeRTOS_inet_addr_quick(127, 0, 0, 1);
    return a;
}
static volatile int server_ready;
static void server(void *unused)
{
    (void)unused;
    const TickType_t wait = pdMS_TO_TICKS(5000);
    Socket_t s = FreeRTOS_socket(FREERTOS_AF_INET, FREERTOS_SOCK_STREAM, FREERTOS_IPPROTO_TCP);
    struct freertos_sockaddr a = address(), peer;
    socklen_t length = sizeof peer;
    if (s == FREERTOS_INVALID_SOCKET || FreeRTOS_setsockopt(s, 0, FREERTOS_SO_RCVTIMEO, &wait, sizeof wait) ||
        FreeRTOS_bind(s, &a, sizeof a) || FreeRTOS_listen(s, 1)) { network_result[3] = 2; for (;;) vTaskSuspend(NULL); }
    server_ready = 1;
    Socket_t c = FreeRTOS_accept(s, &peer, &length);
    if (c == NULL || c == FREERTOS_INVALID_SOCKET) { network_result[3] = 3; for (;;) vTaskSuspend(NULL); }
    (void)FreeRTOS_setsockopt(c, 0, FREERTOS_SO_RCVTIMEO, &wait, sizeof wait);
    static uint8_t buffer[4096];
    uint64_t got = 0, mismatches = 0;
    for (;;) {
        const BaseType_t n = FreeRTOS_recv(c, buffer, sizeof buffer, 0);
        if (n <= 0) break;
        for (BaseType_t i = 0; i < n; ++i) mismatches += buffer[i] != pattern((uint32_t)(got + (uint64_t)i));
        got += (uint64_t)n;
    }
    network_result[1] = got;
    network_result[2] = mismatches;
    network_result[3] = got == STREAM_BYTES && !mismatches ? 0 : 4;
    network_result[0] = 0x4e4554574f524bu;     /* "NETWORK": the result is complete */
    for (;;) vTaskSuspend(NULL);
}
static StaticTask_t server_state, client_state;
static StackType_t server_stack[2048], client_stack[2048];
static void client(void *unused)
{
    (void)unused;
    while (!os_session_admitted()) vTaskDelay(1);
    static NetworkInterface_t interface;
    static NetworkEndPoint_t endpoint;
    static const uint8_t ip[4] = {127, 0, 0, 1}, mask[4] = {255, 0, 0, 0}, none[4] = {0}, mac[6] = {2, 0, 0, 0, 0, 1};
    extern NetworkInterface_t *pxLoopback_FillInterfaceDescriptor(BaseType_t, NetworkInterface_t *);
    frames = sunstone_net_memory(sizeof *frames * ipconfigNUM_NETWORK_BUFFER_DESCRIPTORS);
    if (!frames) { network_result[3] = 1; for (;;) vTaskSuspend(NULL); }
    (void)pxLoopback_FillInterfaceDescriptor(0, &interface);
    FreeRTOS_FillEndPoint(&interface, &endpoint, ip, mask, none, none, mac);
    if (FreeRTOS_IPInit_Multi() != pdPASS) { network_result[3] = 1; for (;;) vTaskSuspend(NULL); }
    while (!network_up) vTaskDelay(1);
    if (!xTaskCreateStatic(server, "net-server", 2048, NULL, 2, server_stack, &server_state)) network_result[3] = 2;
    while (!server_ready) vTaskDelay(1);
    const TickType_t wait = pdMS_TO_TICKS(5000);
    Socket_t s = FreeRTOS_socket(FREERTOS_AF_INET, FREERTOS_SOCK_STREAM, FREERTOS_IPPROTO_TCP);
    struct freertos_sockaddr a = address();
    if (s == FREERTOS_INVALID_SOCKET || FreeRTOS_setsockopt(s, 0, FREERTOS_SO_SNDTIMEO, &wait, sizeof wait) ||
        FreeRTOS_setsockopt(s, 0, FREERTOS_SO_RCVTIMEO, &wait, sizeof wait) || FreeRTOS_connect(s, &a, sizeof a)) { network_result[3] = 5; for (;;) vTaskSuspend(NULL); }
    static uint8_t chunk[4096];
    for (uint32_t sent = 0; sent < STREAM_BYTES;) {
        for (uint32_t i = 0; i < sizeof chunk; ++i) chunk[i] = pattern(sent + i);
        const BaseType_t n = FreeRTOS_send(s, chunk, sizeof chunk, 0);
        if (n <= 0) { network_result[3] = 6; for (;;) vTaskSuspend(NULL); }
        sent += (uint32_t)n;                   /* a short send: the next chunk starts at the first unsent byte */
    }
    (void)FreeRTOS_shutdown(s, FREERTOS_SHUT_RDWR);
    for (;;) vTaskSuspend(NULL);
}

/* The radio owner and client are privileged by apps/board/main.c; these stand-ins are, through the same hook. The IP
 * task is not named here: the image's os_radio_task_privileged decides it. */
int __real_a733_storage_native_task_privileged(void (*entry)(void *), void *context);
int __wrap_a733_storage_native_task_privileged(void (*entry)(void *), void *context)
{ return (!context && (entry == client || entry == server)) || __real_a733_storage_native_task_privileged(entry, context); }

/* Started from the board's start (platform/qemu-os/board.c calls a733_smp_diagnostic_start once, before the scheduler). */
void __real_a733_smp_diagnostic_start(void);
void __wrap_a733_smp_diagnostic_start(void)
{
    configASSERT(xTaskCreateStatic(client, "net-client", 2048, NULL, 2, client_stack, &client_state));
    __real_a733_smp_diagnostic_start();
}
