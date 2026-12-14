/* Exercise the OS CPU register adapter, including its actual MMIO accessors.
 * Unicorn supplies register storage; no CPU or PMIC hardware is accessed. */
#include "../apps/os/cpu.c"
/* The performance service is outside this adapter. */
int os_perf_step(struct a733_cpu_clock *c,const struct a733_thermal_policy *p,int burst){(void)c;(void)p;(void)burst;return -1;}
uint32_t os_perf_fault_word(int burst){(void)burst;return 0;}
int os_stop_requested(void){return 0;}
int os_cpu_return_failing(void){return 0;}
/* A readiness publication wakes the application's main task (apps/os/application.c); no application runs here. */
void os_application_wake_main(void){}
uint32_t os_cpu_return_entry_refusal;
int os_cpu_return_entry_guard(const struct a733_cpu_clock *c,const struct a733_thermal_policy *p,uint64_t now,
    int (*read)(void *,uintptr_t,uint32_t *),void *context){(void)c;(void)p;(void)now;(void)read;(void)context;return -1;}
uint32_t os_cpu_adapter_value;
int os_cpu_adapter_check(unsigned mode,uintptr_t address,uint32_t value)
{
    if(mode==0)return clock_read(&owner,address,&os_cpu_adapter_value);
    if(mode==1)return clock_write(&owner,address,value);
    if(mode==2)return clock_read(NULL,address,&os_cpu_adapter_value);
    if(mode==3)return clock_write(NULL,address,value);
    if(mode==4)return os_cpu_admit();
    return 0;
}
