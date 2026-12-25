# Running Mesa's release driver in an A733 application

This directory implements `sunstone-mesa-runtime`, the CMake static library
that supplies POSIX threads (`pthread`) synchronization, optional worker
threads, monotonic time, and standard I/O bridging for the static PowerVR
Vulkan driver running inside a SunstoneOS A733 application.

## Allocator, standard I/O, and build integration

The static PowerVR Vulkan driver uses SunstoneOS's newlib heap allocator and
standard I/O ([runtime/newlib.c](../../../runtime/newlib.c)). Newlib expands
the application heap through the OS memory ledger, routes `stdout` and `stderr`
writes to the image's `platform_puts` hook (returning `ENOSYS` when no hook is
linked), and leaves Mesa's on-disk shader cache disabled.

`sdk/mesa/runtime/CMakeLists.txt` builds `sunstone-mesa-runtime` from
`locks.c`, `stdio.c`, `threads.c`, and `time.c`, and prepends
`sdk/mesa/runtime/include` ahead of newlib's headers for both C and C++
compilation so every translation unit sharing a mutex or condition variable
sees identical pointer-width `pthread` types. When cross-compiling Mesa
([tools/gpu-conformance.py](../../../tools/gpu-conformance.py)), build Mesa's
`src/c11/impl/threads_posix.c` and `src/c11/impl/time.c` with `HAVE_PTHREAD`
and `HAVE_STRUCT_TIMESPEC` defined while leaving `HAVE_THRD_CREATE` and
`HAVE_FUTEX` undefined so Mesa routes synchronization through these mutex-based
paths.

## Synchronization and monotonic time

Each `pthread_mutex_t` allocates its underlying FreeRTOS semaphore from the
application heap. Condition-variable waits (`pthread_cond_wait` and
`pthread_cond_timedwait`) enqueue a semaphore node on the waiting task's stack
under the Symmetric Multiprocessing (SMP) scheduler lock. Signaling removes one
waiter and wakes that task, and broadcasting wakes all queued waiters. Because
the same scheduler lock orders signal delivery against timeout removal, a
signal can never dereference a retired stack frame. Using FreeRTOS semaphores
keeps the task's FreeRTOS notification indices free for OS deadline waits and
application code.

Mesa's timed GPU waits query `CLOCK_MONOTONIC` through
`src/util/cnd_monotonic.c` backed by `runtime/wallclock.c`. Both
`CLOCK_MONOTONIC` and the shim's relative sleeps derive time from the 24 MHz
A733 architectural system counter.

## Optional Mesa worker threads and TLS

Immediate queue submission runs directly on the calling task without spawning
helper threads. An image that enables joinable Mesa worker threads defines
`SUNSTONE_MESA_THREAD_STACK_BYTES` in CMake. Each worker inherits its creator's
core affinity and application address space, allocating its FreeRTOS Task
Control Block (TCB) and stack from the shared linked portion of the heap so the
scheduler can access its scheduling records across tasks. `pthread_create`
returns `EAGAIN` if `SUNSTONE_MESA_THREAD_STACK_BYTES` is unset and `ENOMEM` if
shared heap storage is exhausted. `pthread_join` frees both allocations after
the scheduler retires the worker task. Detached threads, per-task CPU clocks,
and per-task POSIX signal masks are unsupported and return `ENOTSUP`.

C and C++ thread-local variables rely on SunstoneOS's per-task `TPIDR_EL0`
register and the image's linked Thread-Local Storage (TLS) template
([docs/designs/app-abi.md](../../../docs/designs/app-abi.md)). The static SDK
schedules Mesa's static constructors to run inside the application task after
its TLS block and FreeRTOS task identity exist, which satisfies Mesa's PCO
printf serializer and `u_call_once` initializer
(`src/util/u_call_once.c:15–29` in Mesa `86c7176d`), which access thread-local
state before acquiring a mutex.

## Host verification

Run `tests/locks.py --output DIRECTORY` with the project Python environment to
test `sunstone-mesa-runtime` on three QEMU CPUs. The virtual OS runs an
application task and two worker tasks through a contended once initializer, a
barrier with concurrent readers, exclusive writers, condition-variable signals
and timeouts, and recursive mutex locking using SunstoneOS's SMP newlib
allocator.
