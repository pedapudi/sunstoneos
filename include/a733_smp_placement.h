/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_A733_SMP_PLACEMENT_H
#define SUNSTONE_A733_SMP_PLACEMENT_H
/* Default application placement in cached eight-core images, as preprocessor
 * constants for xTaskCreateStaticAffinitySet and configTASK_DEFAULT_CORE_AFFINITY
 * (docs/designs/smp-heterogeneous.md, docs/designs/cpu-a76-dvfs.md). Cores
 * 0-5 are Cortex-A55 and cores 6-7 Cortex-A76; cached entry checks MIDR_EL1
 * once. No task created without an affinity runs on an A76 core.
 * An A76 application's main task and first worker use the A76 pair; the
 * main task's affinity (ss_main_task) chooses it at run time (apps/os/application.c). Core 0
 * is the service core: shared peripheral interrupts and the PMIC task run
 * there, and every OS service task created without an affinity runs on the
 * service mask below (include/os_space.h, os_space_default_affinity). An application's task
 * created without an affinity may run on any A55 core but the service core (A733_SMP_APPLICATION_MASK). */
#define A733_SMP_A55_MASK 0x3Fu
#define A733_SMP_SERVICE_CORE 0u
#define A733_SMP_APPLICATION_CORE 6u
#define A733_SMP_APPLICATION_WORKER_CORE 7u
/* The cores on which an application's task created without an affinity runs, and its main task without a placement call:
 * the A55 cores other than the service core. The network runs in the radio owner on the service core
 * (docs/network-task.md), so an application task that uses the network does not compete with it there. A76 cores need
 * the boot point check, so only a placement names them. */
#define A733_SMP_APPLICATION_MASK (A733_SMP_A55_MASK & ~(1u << A733_SMP_SERVICE_CORE))
/* The cores on which an OS service task created without an affinity may run (docs/designs/service-placement.md).
 * The default is the service core alone; a build sets another mask with the CMake variable SUNSTONE_SERVICE_MASK
 * (cmake/service-mask.cmake). The mask always holds the service core, which takes the tick, the supervisor and the
 * interrupts of every movable service, and never an A76 core. */
#ifndef A733_SMP_SERVICE_MASK
#define A733_SMP_SERVICE_MASK (1u << A733_SMP_SERVICE_CORE)
#endif
#if !((A733_SMP_SERVICE_MASK >> A733_SMP_SERVICE_CORE) & 1u) || (A733_SMP_SERVICE_MASK & ~A733_SMP_A55_MASK)
#error "the service mask must hold the service core and only A55 cores"
#endif
#ifdef configNUMBER_OF_CORES
#if (A733_SMP_A55_MASK >> configNUMBER_OF_CORES) || (A733_SMP_APPLICATION_CORE >= configNUMBER_OF_CORES) || \
    (A733_SMP_APPLICATION_WORKER_CORE >= configNUMBER_OF_CORES) || !((A733_SMP_A55_MASK >> A733_SMP_SERVICE_CORE) & 1u)
#error "A733 application placement names a core the scheduler does not start"
#endif
#endif
#endif
