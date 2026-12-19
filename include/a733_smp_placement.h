/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_A733_SMP_PLACEMENT_H
#define SUNSTONE_A733_SMP_PLACEMENT_H
/* Declared placement in cached eight-core images, as preprocessor constants for xTaskCreateStaticAffinitySet and
 * configTASK_DEFAULT_CORE_AFFINITY (docs/designs/service-placement.md, docs/designs/smp-heterogeneous.md). Cores 0-5
 * are Cortex-A55 and cores 6-7 Cortex-A76; cached entry checks MIDR_EL1 once. The build declares two sets of cores for
 * OS work (cmake/service-mask.cmake), and applications take the rest:
 * - the service cores (A733_SMP_SERVICE_MASK, default core 0): every OS service task created without an affinity, and
 *   on core 0 the tick, the supervisor and the interrupts of every movable service;
 * - the dedicated cores (A733_SMP_DEDICATED_MASK): one owner each, given a core because its measured load needs one;
 *   The network owner, the radio owner that runs the network task, has core 5 in builds that start the network.
 * - the application cores: every other core, which the real-time bar judges. A task created without an affinity runs
 *   on their A55 part (A733_SMP_APPLICATION_MASK). The A76 cores are application cores too, reserved for nothing, but
 *   only a placement names them. An A76 application's main task and first worker use the A76 pair (ss_main_task,
 *   apps/os/application.c). */
#define A733_SMP_A55_MASK 0x3Fu
#define A733_SMP_SERVICE_CORE 0u
#define A733_SMP_APPLICATION_CORE 6u
#define A733_SMP_APPLICATION_WORKER_CORE 7u
/* The service cores. A build sets them with the CMake variable SUNSTONE_SERVICE_MASK. They always hold core 0 and
 * never an A76 core. */
#ifndef A733_SMP_SERVICE_MASK
#define A733_SMP_SERVICE_MASK (1u << A733_SMP_SERVICE_CORE)
#endif
/* The network owner's core (apps/os/main.c) when pinned to a single core: the service core unless the build dedicates
 * another. In elastic pool mode (A733_SMP_ELASTIC_POOL), no core is dedicated and heavy movable owners share the
 * elastic A55 pool (A733_SMP_ELASTIC_MASK), with INTID 194 and INTID 35 routed statically to core 0. */
#ifndef A733_SMP_NETWORK_CORE
#define A733_SMP_NETWORK_CORE A733_SMP_SERVICE_CORE
#endif
/* The core INTID 194 is routed to: the service core in elastic pool mode or when split explicitly
 * (SUNSTONE_A733_RADIO_IRQ_ON_SERVICE_CORE), otherwise the radio owner's pinned core. The handler masks its line and
 * notifies the owner under the kernel's interrupt lock, which excludes the owner's critical sections on any core. */
#if defined(A733_SMP_ELASTIC_POOL) || defined(A733_SMP_RADIO_IRQ_ON_SERVICE_CORE)
#define A733_SMP_RADIO_IRQ_CORE A733_SMP_SERVICE_CORE
#else
#define A733_SMP_RADIO_IRQ_CORE A733_SMP_NETWORK_CORE
#endif
#define A733_SMP_DEDICATED_MASK (A733_SMP_NETWORK_CORE == A733_SMP_SERVICE_CORE ? 0u : 1u << A733_SMP_NETWORK_CORE)
#define A733_SMP_APPLICATION_MASK (A733_SMP_A55_MASK & ~A733_SMP_SERVICE_MASK & ~A733_SMP_DEDICATED_MASK)
/* Elastic A55 pool for heavy movable OS owners (cores 1..5 by default; apps/os/services.c further excludes declared
 * real-time cores and core 1 while the NPU is open or declared). */
#define A733_SMP_ELASTIC_MASK A733_SMP_APPLICATION_MASK
#ifdef A733_SMP_ELASTIC_POOL
#define A733_SMP_RADIO_OWNER_MASK A733_SMP_ELASTIC_MASK
#define A733_SMP_BLUETOOTH_IRQ_CORE A733_SMP_SERVICE_CORE
#else
#define A733_SMP_RADIO_OWNER_MASK (1u << A733_SMP_NETWORK_CORE)
#define A733_SMP_BLUETOOTH_IRQ_CORE A733_SMP_NETWORK_CORE
#endif
#if !((A733_SMP_SERVICE_MASK >> A733_SMP_SERVICE_CORE) & 1u) || (A733_SMP_SERVICE_MASK & ~A733_SMP_A55_MASK)
#error "the service mask must hold the service core and only A55 cores"
#endif
/* A dedicated A76 core would need the boot point check before the scheduler starts, which only an application's
 * placement asks for. */
#if (A733_SMP_DEDICATED_MASK & ~A733_SMP_A55_MASK) || (A733_SMP_DEDICATED_MASK & A733_SMP_SERVICE_MASK)
#error "a dedicated core must be an A55 core outside the service mask"
#endif
#if !A733_SMP_APPLICATION_MASK
#error "the service and dedicated cores leave no A55 core to applications"
#endif
#ifdef configNUMBER_OF_CORES
#if (A733_SMP_A55_MASK >> configNUMBER_OF_CORES) || (A733_SMP_APPLICATION_CORE >= configNUMBER_OF_CORES) || \
    (A733_SMP_APPLICATION_WORKER_CORE >= configNUMBER_OF_CORES) || !((A733_SMP_A55_MASK >> A733_SMP_SERVICE_CORE) & 1u)
#error "A733 application placement names a core the scheduler does not start"
#endif
#endif
#endif
