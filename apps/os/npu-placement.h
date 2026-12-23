#ifndef SUNSTONE_NPU_PLACEMENT_H
#define SUNSTONE_NPU_PLACEMENT_H
#ifndef OS_NPU_CORE /* the host build of the queue's open path (checks/os-npu-service.py) has one core */
#define OS_NPU_CORE 1u
#endif
/* The core that the NPU's interrupt is routed to and on which the EL0 queue accepts a submission. It is the one source of
 * ss_npu_core (apps/os/application.c) and of the queue's own test (apps/os/npu-queue.c). */
static inline unsigned os_npu_queue_core(void){return OS_NPU_CORE;}
/* The affinity of the NPU's boot, client and runtime tasks (apps/os/npu.c): the interrupt's core, since the callbacks of
 * platform/a733/npu_irq.c refuse any other. */
#define OS_NPU_AFFINITY (1u<<OS_NPU_CORE)
#endif
