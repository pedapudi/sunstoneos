# C and C++ runtime on FreeRTOS

SunstoneOS provides a bare-metal C and C++23 runtime on FreeRTOS using
newlib (an embedded C standard library) and `libstdc++` (the GNU C++
standard library), with no Linux runtime dependency. Clang 21 compiles
project and application sources, while the pinned AArch64 bare-metal
distribution supplies standard library headers, static archives, and
compiler support routines (`libgcc.a`).

Two runtime configurations exist in this repository.

- **Eight-core OS images** link the rebuilt symmetric multiprocessing (SMP)
  newlib archive (`NEWLIB_SMP_ROOT`) together with `runtime/newlib.c`,
  `runtime/newlib_smp.c`, `runtime/newlib_syscalls_smp.c`,
  `runtime/new_delete.cc`, and `runtime/cxx_terminate.cc`. In this
  configuration, `__getreent()` reads the current task control block (TCB)
  directly from `TPIDRRO_EL0` so every task has its own `errno` and stdio
  state across all eight cores, recursive FreeRTOS mutexes serialize library
  locks, and `_sbrk_r()` grows the heap beyond its linked base from the OS
  memory ledger (`runtime_heap_grow()`). See [smp-runtime.md](smp-runtime.md)
  and [application-memory-layout.md](designs/application-memory-layout.md#heap-stacks-and-constructors).
- **The single-core C++ runtime check** (`a733-cxx-check` and its QEMU
  model `a733-cxx-model`) links the stock single-core `libc.a` from
  `NEWLIB_ROOT` with a fixed 4 MiB heap. The sections below describe this
  runtime model, its safe copy and fill routines, and its bounded checks.

## Allocation and task state

`runtime/newlib.c` provides `_sbrk` (and `_sbrk_r` in SMP builds) to manage
the C heap and routes `stdout` and `stderr` writes (`_write` on file
descriptors 1 and 2) to the retained RAM log via `platform_puts`. Allocation
from interrupt service routines (ISRs) is unsupported. In the single-core
check image (`cmake/cxx-runtime.cmake`), the linker reserves a 4 MiB heap
after code, static data, and stacks, and `__malloc_lock` serializes heap
calls by suspending the single-core scheduler with `vTaskSuspendAll()`. In
integrated OS images, `runtime_heap_grow()` requests 4 KiB-aligned
extensions from the memory ledger (growing by at least one quarter of the
current extent to keep extension count logarithmic) while FreeRTOS recursive
mutexes serialize concurrent allocations across cores.

In single-core builds with `SUNSTONE_NEWLIB`, FreeRTOS swaps newlib's
reentrancy structure on each task switch so tasks keep separate `errno`
values. That single-core `libc.a` is unsuitable for multi-core execution,
because it reads the global `_impure_ptr` variable that FreeRTOS updates on
context switches. Two cores switching tasks would overwrite the same global
pointer even though each task owns a private reentrancy struct. Rebuilding
newlib for SMP (`NEWLIB_SMP_ROOT`) fixes this by compiling `libc.a` against
`__getreent()` and retargetable recursive locks (`runtime/newlib_smp.c`).

Startup clears zero-initialized data (BSS) and calls `runtime_init()` before
starting tasks, running C++ global constructors from `__init_array_start`
to `__init_array_end`. C++ compilation disables exceptions
(`-fno-exceptions`), run-time type information (`-fno-rtti`), and lock
guards for concurrent function-local statics (`-fno-threadsafe-statics`).
Initialize any shared function-local static object before multiple tasks
reach it. Scoped destructors and standard container allocations work
normally. Because exception unwinding is disabled, `runtime/new_delete.cc`
returns `nullptr` from `std::nothrow` overloads on exhaustion and stops the
system through `platform_exit(1)` on unchecked `operator new` failure. Use
checked allocations wherever out-of-memory must be handled cleanly.

The standalone syscall adapter in `runtime/newlib.c` supports only text
output on descriptors 1 and 2 and returns standard errors for unavailable
file, process, signal, and clock calls. Integrated OS images supply volume
file operations through `sunstone_storage.h` and `sunstone_fs.h`.

## Memory copy and fill routines

Integrated OS images, `kernel-check`, the single-core A733 checks, and the
QEMU SMP models link `runtime/memory.c` and `runtime/memmove.c` to provide
`memcpy`, `memmove`, and `memset`. Because those object files appear before
`libc.a` on the link line, the linker resolves those symbols locally and
never pulls newlib's assembly routines from `libc.a`. The same applies to
`memcmp`, `strlen`, `strcmp`, `strchr`, `strcpy`, `strncpy`, and
`strcasecmp` in `runtime/memory.c`. The radio network model links only
`runtime/memmove.c`.

Two single-core RAM-monitor targets do not link `runtime/memory.c` and
still pull `memcpy`, `memmove`, and `memset` from `libc.a`. Those targets
are the C++ runtime check and model in
[cxx-runtime.cmake](../cmake/cxx-runtime.cmake), and the legacy RAM-monitor
Mimus targets `a733-mimus` and `a733-mimus-usb` in
[mimus.cmake](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/cmake/mimus.cmake).
The ELF hazard check below rejects images built that way.

Early boot C code at Exception Level 3 (EL3, the secure monitor level) calls
`memset` and `memcpy` before enabling the Memory Management Unit (MMU). With
address translation disabled, AArch64 treats every data access as
Device-nGnRnE (strictly ordered, unaligned-access-faulting memory), where
any unaligned load or store or a `DC ZVA` (Data Cache Zero by Virtual
Address) instruction raises an alignment fault. Newlib's tuned AArch64
routines use single-instruction, multiple-data (SIMD) vector registers,
overlapping unaligned 16-byte stores, and `DC ZVA`, so they fault at EL3.
The SunstoneOS implementations satisfy five constraints.

- They use general-purpose integer registers only. The
  `__attribute__((target("+nofp")))` attribute keeps floating-point and SIMD
  instructions out even in builds without `-mgeneral-regs-only`.
- `memcpy` and `memmove` copy individual bytes until the destination is
  8-byte aligned. When source and destination share the same offset modulo
  8, they copy aligned 8-byte words and finish any trailing bytes. When the
  offsets differ modulo 8, they copy byte by byte.
- `memset` writes single bytes up to 8-byte alignment, fills aligned 8-byte
  words carrying the repeated byte, and finishes any trailing bytes.
- Every access stays strictly inside the caller's source and destination
  ranges. `memmove` copies backward from the high end whenever destination
  overlaps above source.
- `-fno-builtin` prevents the compiler from rewriting the loops into
  recursive calls to `memcpy` or `memset`.

Application code in OS images also calls these routines. Copies between
buffers whose addresses differ modulo 8 run byte by byte (roughly one cycle
per byte), and the string functions in `runtime/memory.c` remain byte loops.
The impact on recognition time and uncached USB bounce-buffer copies has
not been measured separately on the board.

Two host checks verify these routines without hardware access.

```sh
python=$HOME/.cache/sunstoneos/venv/bin/python
"$python" checks/runtime-string-routines.py --output BUILD_DIRECTORY/runtime-string
"$python" checks/elf-memory-hazards.py BUILD_DIRECTORY/*.elf
```

`checks/runtime-string-routines.py` compiles `runtime/memory.c` and
`runtime/memmove.c` both with and without `-mgeneral-regs-only` and executes
them under Unicorn CPU emulation. It tests every source and destination
alignment modulo 16, every length from 0 to 40 plus 47, 63, 64, 65, 100,
127, 128, 129, 255, 256, and 300 bytes, and overlapping `memmove` in both
directions, confirming exact byte output, natural alignment, and strict
bounds on every memory access.

`checks/elf-memory-hazards.py` disassembles final Executable and Linkable
Format (ELF) images and fails if `memcpy`, `memmove`, or `memset` uses a
SIMD or floating-point register, executes `DC ZVA`, or calls another
function. It runs the same instruction check across every function reachable
by direct branches from the EL3 boot entry and fault functions (stopping at
`a733_cached_el1`, where EL1 translation is active).

- The C boot entries `local_boot`, `monitor_init`, `a733_smp_boot`,
  `a733_cached_prepare`, `a733_cpu_*`, and the stage-2 loader's
  `a733_stage2_main` (which is allowed to reach `storage_sha256_ce` after
  explicitly enabling SIMD for 8-byte-aligned hashing blocks).
- The cached images' EL3 fault handlers `a733_cached_el3_fault` and
  `a733_cached_cold_fault`.

Indirect branches are counted without being followed, and literal data
words embedded in code sections are skipped. Scalar alignment in boot code
depends on `-mstrict-align`, which the hazard script does not verify.

## Build and bounded checks

Use the Clang toolchain and FreeRTOS source from [build.md](build.md). The
optional bare-metal C++ toolchain is pinned by archive hash in
[sources.lock.json](../sources.lock.json). Fetch it once and build the
single-core runtime targets.

```sh
set -e
cache="$HOME/.cache/sunstoneos"
newlib=$(python3 tools/fetch-sources.py aarch64-newlib-toolchain)
cmake -S . -B "$cache/build/qemu-virt" -DNEWLIB_ROOT="$newlib"
cmake --build "$cache/build/qemu-virt" \
  --target a733-cxx-model a733-cxx-check -j 8
llvm-objcopy -O binary "$cache/build/qemu-virt/a733-cxx-check.elf" \
  "$cache/build/qemu-virt/a733-cxx-check.bin"
```

Run the QEMU model using the same secure-monitor machine configuration as
the A733 kernel check.

```sh
timeout 20 "$cache/host/usr/bin/qemu-system-aarch64" \
  -machine virt,secure=on,virtualization=on,gic-version=3 \
  -cpu cortex-a55 -smp 1 -m 128M -nographic -monitor none -serial none \
  -semihosting-config enable=on,target=native \
  -device loader,file="$cache/build/qemu-virt/a733-cxx-model.elf",cpu-num=0
```

A passing run exits with status 0 and prints `PASS C++ runtime:`. For
physical board execution, first meet the
[DDR and recovery prerequisites](a733-kernel.md). The loader verifies the
uploaded bytes and boot ROM identity over FEL, waits for automatic USB
reconnection, and reads the retained result.

```sh
python3 tools/check-a733-kernel.py \
  --fel "$cache/build/sunxi-a733/sunxi-fel" \
  --image "$cache/build/qemu-virt/a733-cxx-check.bin" \
  --expect 'PASS C++ runtime:'
```

`checks/cxx-runtime.cc` runs two tasks for 100 rounds each. Every round
allocates a `std::vector`, a 64-byte-aligned object, and a zeroed buffer
that is later grown with `realloc`. After a context switch, each task checks
the stored data and its task-local `errno` before freeing the memory. The
test also exercises global constructors, `std::expected`, `std::sqrt`,
bounded formatting, rejection of oversized C and aligned C++ allocations,
and recovery of subsequent allocations after a failed one. Long-running
allocator stress testing remains open.

## Evidence

Both the QEMU model and one physical board session passed on 2026-10-15. The
physical run reported stage 5, status 0, and about 0.101 s from monitor
entry to completion. The board returned to boot ROM and regained USB access
automatically without writing persistent storage.

The physical raw binary is 74,056 bytes with SHA-256
`03920786c595d4f836715a37e13a492849be94e6dd220021d06ab503b6de5e09`. Its ELF
sections contain 70,481 bytes of code and read-only data, 3,560 bytes of
initialized data, and 4,317,392 bytes of reserved RAM including the 4 MiB
heap. The retained result buffer uses a separate 16 KiB reservation.

Raw evidence lives under `~/.cache/sunstoneos/evidence/`. The emulator
record is `cxx-runtime-model.json`, and the physical directory is
`cxx-runtime-native-allocation-20261015` (holding the transaction log,
returned memory, upload readback, and source and toolchain hashes). Reuse
these records while the underlying inputs remain unchanged.

## Mimus integration

The [Mimus application](mimus.md) builds on this runtime with external clock
and task-identity hooks. Its status and evidence files record model
declarations, recorded-audio runs, CPU parity results, and open
qualification work.
