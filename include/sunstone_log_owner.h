#ifndef SUNSTONE_LOG_OWNER_H
#define SUNSTONE_LOG_OWNER_H
#include "sunstone_log.h"

/* Owner side. The native startup has one CPU writing the boot prefix before scheduling;
 * seal it before live writers or readers run. All storage has image lifetime. */
void os_log_storage_init(const struct ss_log_storage *live, uint64_t *boot, size_t boot_words);
void os_log_boot_append(unsigned level, const char *text);
void os_log_boot_seal(void);
int os_log_append(unsigned core, unsigned level, unsigned subsystem, const void *text, size_t bytes);
uint64_t os_log_ticks(void);
void os_log_wake_local(void);
void os_log_boot_start(void);
void os_log_boot_ready(void);
void os_log_radio(unsigned level, const char *event);

/* The 60-second SSH workload opens 22 connections. Their successful logins
 * and TCP EOFs need 3,344 bytes, plus 144 bytes for the radio lifecycle. */
#if defined(SUNSTONE_A733_OS_SSH) && !defined(SUNSTONE_LOG_BYTES_PER_CORE)
#define SUNSTONE_LOG_BYTES_PER_CORE 4096u
#endif

#define OS_LOG_START "OS services starting"
#define OS_LOG_READY "OS services ready"
/* The longest milestone line, "EVENT ticks=N" (apps/os/obs-log.c); the boot prefix holds one, the stage-2 handoff. */
#define OS_LOG_MILESTONE_BYTES 63u
#define OS_LOG_SCANNED "scan completed"
#define OS_LOG_DOWN "radio down"
#define OS_LOG_FAILED "radio failure"
#endif
