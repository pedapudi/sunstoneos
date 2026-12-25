# Concurrent C and C++ runtime in FreeRTOS

SunstoneOS provides a thread-safe C and C++ standard library runtime
(`runtime/newlib.c`, `runtime/newlib_smp.c`, `runtime/newlib_syscalls_smp.c`,
and `runtime/new_delete.cc`) used by both the standalone two-core Quick
Emulator (QEMU) test target (`smp-runtime-model`) and every eight-core native
A733 OS image (`cmake/sunstone-os-core.cmake`). Task-local library state
survives migration across cores, and shared library structures synchronize
through FreeRTOS recursive mutexes.

## Library state belongs to the running task

The runtime rebuilds [newlib 4.5.0.20241231](https://sourceware.org/pub/newlib/)
(pinned in [sources.lock.json](../sources.lock.json)) with dynamic reentrancy
(`__DYNAMIC_REENT__=1`) and retargetable locking (`tools/build-newlib-smp.py`).
Dynamic reentrancy routes library calls through `__getreent()` to fetch a
per-task `struct _reent` (holding `errno`, `strtok` state, and standard stream
pointers) instead of reading one global `_impure_ptr`
([newlib dynamic reentrancy design](https://sourceware.org/pipermail/newlib/2002/001523.html)).

FreeRTOS initializes one `struct _reent` directly inside every task's control
block (TCB) without updating a global pointer on context switches. Once a core
has resumed its first task, `__getreent()` in
[runtime/newlib_smp.c](../runtime/newlib_smp.c) extracts the current task's
TCB pointer from bits `[47:0]` of `TPIDRRO_EL0` (readable at both Exception
Level 0 and Exception Level 1, maintained by the
[SMP port](smp.md#port-operations-avoid-supervisor-calls-and-shared-lines))
and returns the address of the embedded `struct _reent` at the compile-time
checked offset in `StaticTask_t` (`xDummy17`). Because a task's TCB address
never changes when it migrates between cores, reading `TPIDRRO_EL0` needs no
interrupt mask or lock. Before a core resumes its first task, the TCB field
reads zero and `__getreent()` issues Supervisor Call 118 (`SVC #118`) to return
the global initialization state used by core 0 during boot. The `SVC` handler
compiles with `-mgeneral-regs-only` so it never clobbers floating-point or
SIMD registers.

Compiler-generated C and C++ `thread_local` variables (`.tdata` and `.tbss`)
are supported separately through the per-task `TPIDR_EL0` thread pointer
managed by the SMP port (`prvThreadLocalBlock()` in
`patches/freertos-smp-c.patch`, documented in
[Each task keeps its own thread pointer](smp.md#each-task-keeps-its-own-thread-pointer)).

The rebuilt newlib omits global-`errno` syscall wrappers.
[runtime/newlib_syscalls_smp.c](../runtime/newlib_syscalls_smp.c) implements
reentrant syscalls (`_write_r`, `_fstat_r`, `_isatty_r`, `_close_r`,
`_read_r`, `_lseek_r`, `_getpid_r`, `_kill_r`, and `_gettimeofday_r` forwarding
to `wallclock_timeval` when linked) that record errors directly into the
supplied `struct _reent`. [patches/newlib-reclaim.patch](../patches/newlib-reclaim.patch)
lets task cleanup distinguish the global initialization structure without
referencing `_impure_ptr`.

The linker wraps `_impure_ptr` (`-Wl,--wrap=_impure_ptr`) so any accidental
reference to the unsafe global pointer fails the link. Objects in prebuilt
`libstdc++` that still touch `_impure_ptr` (such as general `iostream`,
`locale`, C++ `<thread>`, and process exit handlers) remain excluded from this
runtime. Standard containers (`std::vector`, `std::string`, etc.), `new` and
`delete`, and reentrant C library functions are supported.

## Shared library data uses FreeRTOS mutexes

[runtime/newlib_smp.c](../runtime/newlib_smp.c) provides newlib's retargetable
locking hooks (`__retarget_lock_*`) and eight statically allocated recursive
FreeRTOS mutexes (`__sfp`, `__atexit`, `__at_quick_exit`, `__malloc`, `__env`,
`__tz`, `__dd_hash`, and `__arc4random`). Dynamic per-stream locks (three per
task using standard streams plus one per open `FILE`) are allocated from the
heap in `__retarget_lock_init()` and freed in `__retarget_lock_close()` after
asserting no task holds the mutex.

### Initialization order and caller rules

1. Call `runtime_smp_init()` once on core 0 before `runtime_init()` and before
   creating tasks. This initializes the eight static recursive mutexes.
2. Call `runtime_init()` to run static C++ constructors. Before the scheduler
   starts, lock acquisitions succeed immediately on core 0 without blocking.
3. Never call `malloc`, `free`, or locking standard library functions from an
   interrupt service routine (ISR).
4. Concurrent writes to the same `FILE` object are serialized by its lock,
   whereas direct platform logging or distinct `FILE` streams sharing one
   device need external coordination.

## Build and focused evidence

With the [Clang build environment](build.md) and pinned bare-metal GCC/newlib
toolchain cached under `~/.cache/sunstoneos`, build and run the two-core
runtime check.

```sh
cache="$HOME/.cache/sunstoneos"
toolchain=$(python3 tools/fetch-sources.py aarch64-newlib-toolchain)
newlib_smp=$(python3 tools/build-newlib-smp.py --toolchain "$toolchain")
cmake -S . -B "$cache/build/qemu-virt" \
  -DNEWLIB_ROOT="$toolchain" -DNEWLIB_SMP_ROOT="$newlib_smp"
cmake --build "$cache/build/qemu-virt" --target smp-runtime-model -j 8
python3 tools/check-smp.py "$cache/build/qemu-virt/smp-runtime-model.elf" \
  --case runtime --qemu "$cache/host/usr/bin/qemu-system-aarch64" \
  --evidence "$cache/evidence/smp-runtime-check.json"
```

`tools/build-newlib-smp.py` caches source, build, and output hashes under
`~/.cache/sunstoneos` and verifies installed archive digests before reusing a
build.

In `checks/smp-runtime.cc`, two tasks synchronize on opposite cores for 128
rounds each (256 migrations total). Every round exercises C++ containers,
aligned/zeroed/resized allocations, retained buffers, distinct per-task
`errno`, and active `strtok` continuations across core migration while
verifying that `__getreent()` stays constant. Each round also opens and closes
a private memory stream (testing dynamic lock allocation and reclamation) and
appends to a shared memory stream (verifying all 256 intact records in
per-writer order), plus global constructor execution and bounded out-of-memory
recovery.

An archived acceptance run passed on 2026-10-16 within the 10-second host
limit (ELF SHA-256
`4744c9c8010de9bf059c62f6a39503fa99fc2b4f38c1ef97514089c121053184`, 96,401
bytes code/rodata, 2,960 bytes initialized data, 4,354,448 bytes RAM including
a 4 MiB heap, newlib `libc.a` SHA-256
`00cc54d2917bb193763518a5c41a9f74e8e79a00f69e4ca95005522d4511ee8d`, archived
under `~/.cache/sunstoneos/evidence/smp-runtime-20261016/final.json`).

## Task deletion reclaims library state before static storage reuse

Configuring a separate build directory with `-DSUNSTONE_SMP_RUNTIME_CLEANUP=ON`
builds `checks/smp-runtime-cleanup.cc` into `smp-runtime-model` (run with
`tools/check-smp.py --case cleanup`).

The check sequentially creates two tasks inside the same static TCB and stack
buffers. Each task allocates newlib decimal-conversion state, installs a
private cookie stream as its task-local `stdout`, migrates across cores while
checking `__getreent()`, `errno`, and `strtok`, and deletes itself. Core 0's
idle task executes `_reclaim_reent`, and a linker wrapper
(`-Wl,--wrap=_reclaim_reent`) signals completion only after reclamation
returns. The controller verifies the stream close callback, full heap
reclamation back to baseline, and fresh library state in the reused task slot.
(Ordinary application-opened streams still require explicit `fclose()`, as
newlib cleanup only closes standard streams.)

A compile-time guard enforces static allocation and disabled MPU wrappers so
the kernel touches no TCB fields after `_reclaim_reent` finishes. One session
passed on 2026-10-18 within a 1-second guest deadline per task and the
10-second host limit (archived under
`~/.cache/sunstoneos/evidence/smp-runtime-cleanup-20261018/`).

On physical A733 hardware, native eight-core OS images compile and link this
exact SMP runtime (`runtime_smp_init()` called in `apps/os/main.c` before task
creation, and `runtime_init()` called in `apps/os/application.c` after the
memory ledger attaches the application heap). Broader long-duration C++
workloads and fault containment across all eight physical cores remain tracked
under [CPU status](status/cpu.md).
