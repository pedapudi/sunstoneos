#ifndef SUNSTONE_SS_ACCOUNT_H
#define SUNSTONE_SS_ACCOUNT_H
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

/* A733 has eight physical CPUs and the GIC gives each CPU 32 private IDs. */
#define SS_ACCOUNT_CPUS 8u
struct ss_account_task;
struct ss_account_cpu {
    uint64_t ticks, task_id, irq_ticks, idle_ticks, frequency;
    bool task_time;
};
struct ss_account_irq {
    _Alignas(64) _Atomic uint64_t count;
    _Atomic uint64_t outer_ticks;
};
extern struct ss_account_irq ss_account_spi[];
enum ss_account_rt_path { SS_ACCOUNT_CONTROL_ISR, SS_ACCOUNT_CONTROL_TASK, SS_ACCOUNT_WAKE_IDLE, SS_ACCOUNT_WAKE_BUSY };
void ss_account_rt_publish(unsigned cpu, enum ss_account_rt_path path, uint64_t ticks,
                           uint64_t count, uint64_t worst, uint64_t jitter, uint64_t missed);
struct ss_obs_reader;
int ss_account_radio_task(struct ss_obs_reader *, const char **name, uint64_t *ticks);
int ss_account_radio_irq(struct ss_obs_reader *, uint64_t *count, uint64_t *ticks);
uint64_t ss_account_first_tick(void);
int ss_account_start(void);
int ss_account_cpu(unsigned core, struct ss_account_cpu *out);
/* An odd generation marks an update. A changed generation spans an IRQ or scheduler accounting update. */
unsigned ss_account_core0_generation(void);
struct ss_account_task *ss_account_task_create(const char *name);
void ss_account_task_bind(struct ss_account_task *, unsigned slot, uint64_t incarnation,
                          unsigned priority, uint64_t affinity);
void ss_account_task_affinity(struct ss_account_task *, uint64_t affinity);
void ss_account_task_retire(struct ss_account_task *);
bool ss_kernel_account_metadata(unsigned slot, uint64_t incarnation, unsigned *priority,
                                uint64_t *affinity, unsigned *state);
/* The port selects at exception return with PSTATE.I set. The ordinary
 * entry points also accept callers whose local IRQs are enabled. */
void ss_account_switch_out_masked(unsigned core, struct ss_account_task *);
void ss_account_switch_in_masked(unsigned core, struct ss_account_task *, bool idle);
void ss_account_switch_out(unsigned core, struct ss_account_task *);
void ss_account_switch_in(unsigned core, struct ss_account_task *, bool idle);
#ifdef SUNSTONE_ACCOUNT_IRQ_COMPARE
void ss_account_benchmark_irq_mode(bool original);
#endif
void ss_account_irq_dispatch(uint64_t intid, uint64_t nesting);
void ssKernelAccountFirst(void);
#endif
