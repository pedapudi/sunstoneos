/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_A733_SMP_PLACEMENT_H
#define SUNSTONE_A733_SMP_PLACEMENT_H
/* Default application placement in cached eight-core images, as preprocessor
 * constants for xTaskCreateStaticAffinitySet and configTASK_DEFAULT_CORE_AFFINITY
 * (docs/designs/smp-heterogeneous.md, docs/designs/cpu-a76-dvfs.md). Cores
 * 0-5 are Cortex-A55 and cores 6-7 Cortex-A76; cached entry checks MIDR_EL1
 * once. No task created without an affinity runs on an A76 core.
 * An A76 application's main task and first worker use the A76 pair; the
 * main task's affinity (ss_main_task) chooses it at run time (apps/os/application.c).
 *
 * The image declares the cores that carry OS work (docs/designs/service-placement.md): the service mask, core 0 by
 * default, and in a build that starts the network the network core. Core 0 is the service core: shared peripheral
 * interrupts and the PMIC task run there, and every OS service task created without an affinity runs on the service
 * mask (include/os_space.h, os_space_default_affinity). An application's task created without an affinity runs on the
 * other A55 cores (A733_SMP_APPLICATION_MASK), the cores the real-time bar judges. */
#define A733_SMP_A55_MASK 0x3Fu
#define A733_SMP_SERVICE_CORE 0u
#define A733_SMP_APPLICATION_CORE 6u
#define A733_SMP_APPLICATION_WORKER_CORE 7u
/* The cores on which an OS service task created without an affinity may run (docs/designs/service-placement.md).
 * The default is the service core alone; a build sets another mask with the CMake variable SUNSTONE_SERVICE_MASK
 * (cmake/service-mask.cmake). The mask always holds the service core, which takes the tick, the supervisor and the
 * interrupts of every movable service, and never an A76 core. */
#ifndef A733_SMP_SERVICE_MASK
#define A733_SMP_SERVICE_MASK (1u << A733_SMP_SERVICE_CORE)
#endif
/* The network core: in a build that starts the network (cmake/service-mask.cmake), the network service runs alone on
 * this A55 core: the IP task (drivers/net/aic8800_network.c), or the radio owner where the network task runs inside it
 * (A733_SMP_RADIO_CORE). On core 0 the radio owner, which preempts the IP task, held 93% of the core in an upload and
 * the IP task waited ready for 94% of an echo's time in its queue (docs/designs/service-placement.md). */
#ifdef A733_SMP_NETWORK_CORE
#define A733_SMP_NETWORK_MASK (1u << A733_SMP_NETWORK_CORE)
#else
#define A733_SMP_NETWORK_MASK 0u
#endif
/* The core of the radio owner and of its interrupt, INTID 194 (apps/os/image-tables.c, apps/os/main.patch): the
 * service core, or the network core in a build whose network task runs in the radio owner (cmake/service-mask.cmake).
 * The owner starts only on the core its interrupt is routed to (a733_radio_events_begin). */
#ifndef A733_SMP_RADIO_CORE
#define A733_SMP_RADIO_CORE A733_SMP_SERVICE_CORE
#endif
/* The cores on which an application's task created without an affinity runs, and its main task without a placement call:
 * the A55 cores that carry no OS work, outside the service mask and the network core. A task that uses the network there
 * runs beside the network service instead of competing with it (docs/radio-network.md). A76 cores need the boot point
 * check, so only a placement names them. */
#define A733_SMP_APPLICATION_MASK (A733_SMP_A55_MASK & ~A733_SMP_SERVICE_MASK & ~A733_SMP_NETWORK_MASK)
#if !((A733_SMP_SERVICE_MASK >> A733_SMP_SERVICE_CORE) & 1u) || (A733_SMP_SERVICE_MASK & ~A733_SMP_A55_MASK)
#error "the service mask must hold the service core and only A55 cores"
#endif
#if (A733_SMP_NETWORK_MASK & ~A733_SMP_A55_MASK) || (A733_SMP_NETWORK_MASK & A733_SMP_SERVICE_MASK)
#error "the network core must be an A55 core outside the service mask"
#endif
/* An application's task created without an affinity needs an A55 core: A76 cores take only an explicit placement. */
#if !A733_SMP_APPLICATION_MASK
#error "the service mask and the network core leave no A55 core to applications"
#endif
#if A733_SMP_RADIO_CORE != A733_SMP_SERVICE_CORE && !((A733_SMP_NETWORK_MASK >> A733_SMP_RADIO_CORE) & 1u)
#error "the radio core must be the service core or the network core"
#endif
#ifdef configNUMBER_OF_CORES
#if (A733_SMP_A55_MASK >> configNUMBER_OF_CORES) || (A733_SMP_APPLICATION_CORE >= configNUMBER_OF_CORES) || \
    (A733_SMP_APPLICATION_WORKER_CORE >= configNUMBER_OF_CORES) || !((A733_SMP_A55_MASK >> A733_SMP_SERVICE_CORE) & 1u)
#error "A733 application placement names a core the scheduler does not start"
#endif
#endif
#endif
