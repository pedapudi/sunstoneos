/* The ring writer runs in the owner task. Only publication on core 0 wakes followers. */
#include "sunstone_log_owner.h"
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>
#include <string.h>

extern uint64_t os_log_boot_words[];
extern const size_t os_log_boot_capacity;

void os_log_boot_start(void)
{
    os_log_storage_init(&ss_log_image_storage, os_log_boot_words, os_log_boot_capacity);
    os_log_boot_append(SS_LOG_INFO, OS_LOG_START);
}
void os_log_boot_ready(void)
{
    os_log_boot_append(SS_LOG_INFO, OS_LOG_READY);
    os_log_boot_seal();
}
uint64_t os_log_ticks(void)
{
    return ss_counter_ticks();
}

#define MILESTONE_TEXT (OS_LOG_MILESTONE_BYTES + 1u)
static size_t milestone_text(char out[MILESTONE_TEXT], const char *event, uint64_t ticks)
{
    static const char suffix[] = " ticks=";
    char digits[20];
    size_t n = 0, d = 0;
    do digits[d++] = (char)('0' + ticks % 10u); while ((ticks /= 10u) && d < sizeof digits);
    for (; *event && n < MILESTONE_TEXT - sizeof suffix - sizeof digits; ++event) out[n++] = *event;
    for (size_t i = 0; i < sizeof suffix - 1; ++i) out[n++] = suffix[i];
    while (d) out[n++] = digits[--d];
    out[n] = 0;
    return n;
}
void os_log_milestone_at(const char *event, uint64_t ticks)
{
    char text[MILESTONE_TEXT];
    size_t n = milestone_text(text, event, ticks);
    os_log_append(portGET_CORE_ID(), SS_LOG_INFO, SS_LOG_BOOT, text, n);
}
void os_log_milestone(const char *event) { os_log_milestone_at(event, os_log_ticks()); }
void os_log_boot_milestone(const char *event, uint64_t ticks)
{
    char text[MILESTONE_TEXT];
    (void)milestone_text(text, event, ticks);
    os_log_boot_append(SS_LOG_INFO, text);
}

void os_log_radio(unsigned level, const char *event)
{
    os_log_append(portGET_CORE_ID(), level, SS_LOG_RADIO, event, strlen(event));
}
void os_log_ssh(void *context, const char *line)
{
    (void)context;
    os_log_append(portGET_CORE_ID(), SS_LOG_INFO, SS_LOG_SSH, line, strlen(line));
}

/* Each service task owns its count of armed channels. A task lives through arm and disarm changes,
 * so a notification already in flight after disarm can only cause an extra condition check. */
static struct {
    _Atomic(TaskHandle_t) task;
    unsigned channels;
} followers[SS_LOG_CONSUMERS];

void os_log_disarm(struct ss_log_waiter *w)
{
    if (!w || !w->armed || w->consumer >= SS_LOG_CONSUMERS) return;
    w->armed = 0;
    if (!--followers[w->consumer].channels)
        atomic_store_explicit(&followers[w->consumer].task, NULL, memory_order_release);
}
int os_log_arm(struct ss_log_waiter *w, const struct ss_log_cursor *c)
{
    if (!w || !c || w->consumer >= SS_LOG_CONSUMERS) return 0;
    if (!w->armed) {
        w->armed = 1;
        if (!followers[w->consumer].channels++)
            atomic_store_explicit(&followers[w->consumer].task, xTaskGetCurrentTaskHandle(), memory_order_release);
    }
    /* Pair with the publisher: at least one side sees the other's publication. */
    atomic_thread_fence(memory_order_seq_cst);
    if (os_log_local_changed(c)) {
        os_log_disarm(w);
        return 0;
    }
    return 1;
}
void os_log_wake_local(void)
{
    atomic_thread_fence(memory_order_seq_cst);
    for (unsigned i = 0; i < SS_LOG_CONSUMERS; ++i) {
        TaskHandle_t t = atomic_load_explicit(&followers[i].task, memory_order_acquire);
        if (t) xTaskNotifyGive(t);
    }
}
