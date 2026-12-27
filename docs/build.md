# Build SunstoneOS

## Build hello-compute from a fresh checkout

The [hello-compute application](../apps/hello-compute/) returns a checksum
of its input. These commands build the A733 image with the default devices
on x86-64 Linux. Building it requires neither a board nor QEMU.

Use Python 3.12 or later, CMake 3.24 or later, Clang, LLVM and LLD 21,
GNU Make, GNU patch and a host C compiler. On Ubuntu with those packages
available, install the tools and run the following commands in one shell.

```sh
set -e
sudo apt install build-essential ca-certificates clang-21 cmake git lld-21 llvm-21 patch python3
git clone https://github.com/pedapudi/sunstoneos.git
cd sunstoneos
export PATH="/usr/lib/llvm-21/bin:$PATH"
cache="$HOME/.cache/sunstoneos"
python3 tools/fetch-sources.py --cache "$cache/host" aarch64-newlib-toolchain
python3 tools/fetch-sources.py freertos tinyusb pcie-sunxi-cadence-combophy-c \
  gpu-firmware-license gpu-firmware wpa-supplicant lwip bluetooth-tinycrypt \
  bluetooth-security bluetooth-msbc
python3 tools/build-newlib-smp.py
build="$cache/build/hello"
python3 -B tools/configure.py . "$build" -DSUNSTONE_LLD="$(command -v ld.lld)" \
  -DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=hello-compute
cmake --build "$build" --target sunstone-a733-os-hello -j8
```

The image is `$build/sunstone-a733-os-hello.elf`. Repeat the last command
after editing the application. See the [image guide](os-image.md) for
device selection and [board runner](board-runner.md) for execution.

The fetcher verifies downloads against the [source records](sources.md).
The Arm toolchain belongs under `host/` because the newlib builder runs
its compiler there. The builder fetches newlib and builds the C library
with per-task state. Keep the Wi-Fi archive beside its extracted tree
under `sources/radio/stacks/` for verification at configuration time.
Review the [component notices](../NOTICE) and
`$cache/sources/gpu/LICENSE.powervr` before distributing an image.

## Check the kernel in QEMU

SunstoneOS cross-compiles on a Linux host for 64-bit Arm (AArch64) targets.
The smallest check target is `kernel-check`, a single-core FreeRTOS AArch64
kernel test built for the QEMU `virt` virtual machine. It runs at Exception
Level 1 (EL1, the operating system kernel privilege level) on one emulated
Cortex-A55 core with a Generic Interrupt Controller version 3 (GICv3), a
physical generic timer, and 128 MiB of RAM. It runs only in QEMU and cannot
boot an Orange Pi board. The [physical A733 check](a733-kernel.md) adds an
Exception Level 3 (EL3, the secure monitor privilege level) monitor and A733
interrupt and timer initialization, and [os-image.md](os-image.md) covers
full eight-core OS images built with `tools/configure.py`.

Use the host tools above and install `qemu-system-aarch64` (Ubuntu package
`qemu-system-arm`). This test needs only FreeRTOS and TinyUSB from the
[dependency manifest](../sources.lock.json).

```sh
set -e
cache="$HOME/.cache/sunstoneos"
freertos=$(python3 tools/fetch-sources.py freertos)
tinyusb=$(python3 tools/fetch-sources.py tinyusb)
cmake -S . -B "$cache/build/qemu-virt" \
  -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-clang.cmake \
  -DFREERTOS_DIR="$freertos" -DTINYUSB_DIR="$tinyusb"
cmake --build "$cache/build/qemu-virt" -j 8
python3 tools/check-kernel.py "$cache/build/qemu-virt/kernel-check.elf"
```

On the reference development host, LLD (`1:21.1.8-6ubuntu1`) and QEMU
(`1:10.2.1+ds-1ubuntu3.2`) are extracted from Ubuntu packages into
`~/.cache/sunstoneos/host` so no system-wide package installation is needed.
Before configuring, prepend `$HOME/.cache/sunstoneos/host/usr/lib/llvm-21/bin`
to `PATH`, and pass
`--qemu "$HOME/.cache/sunstoneos/host/usr/bin/qemu-system-aarch64"` to
`tools/check-kernel.py`. The host operating system supplies their shared
libraries.

The central `CMakeLists.txt` always configures USB targets that patch
TinyUSB, so configuration refuses to proceed when `TINYUSB_DIR` is missing,
even if you build only `kernel-check` or `a733-power-probe`. Those targets
do not link TinyUSB code. During configuration, CMake also verifies the
FreeRTOS and TinyUSB source files that the build compiles against
`sources.lock.json` by running
`tools/fetch-sources.py <name> --verify <directory>`. Any mismatch stops
configuration, and editing a verified file later triggers re-verification.

The toolchain file `cmake/aarch64-clang.cmake` preserves explicitly passed
`CMAKE_C_COMPILER`, `CMAKE_ASM_COMPILER`, and `CMAKE_CXX_COMPILER` paths.
Set `-DSUNSTONE_LLD=/path/to/ld.lld` when selecting a linker outside `PATH`
so CMake passes the same linker to its compiler probe steps. Start in a
fresh build directory when switching toolchains, because CMake caches
compiler and linker flags from the first run.

## Reuse compatible host builds

Use the configured paths for the virtual environment's Python and for
`ld.lld`. Supply compiler and dependency paths on first configuration.
For manual work, use `tools/configure.py SRC BUILD [cmake args]` under
`~/.cache/sunstoneos/build/`, then `cmake --build BUILD --target TARGET`.
Isolate incompatible configurations and concurrent writers. Keep the first
error if configuration fails and reuse the directory after correction when
the cache is trustworthy. Trace unnecessary rebuilds to their dependencies.
Generators should preserve timestamps when bytes are unchanged.

For a [single ELF](os-image.md#build-an-os-image), use
`tools/configure.py --once SRC PATH/TARGET.elf -D...`. Keep the ELF until
submission freezes it. Extend the maintained tools for new options.
Keep one-off scripts, toolchains and build trees out of evidence directories.
Use [focused checks](validation.md#find-the-checks-that-cover-a-change) and
let the gate own its build slots, space checks and temporary storage.

At handoff preserve unique inputs, failure evidence and recovery files.
Preview `tools/clean-generated.py worktrees NAME` for a flat checkout or
`codex/NAME` for a desktop checkout. Omit names to preview all. Add
`--apply` after review. Use `--recent` only for named checkouts after
confirmed handoff. Retain branches and unlink retired chat attachments.

## Build patches apply exactly

Several images compile generated C or assembly files created by applying
reviewed patches to repository or upstream files, sometimes in a chain.
`apply_build_patch` in [cmake/patch.cmake](../cmake/patch.cmake) invokes GNU
`patch` with `--fuzz=0`, which requires every hunk's context lines to match
verbatim. Default GNU `patch` accepts up to two mismatched context lines,
which could let an upstream edit silently shift a patch beside unreviewed
code. Configuration stops with the patch error report when context lines do
not match, and no `.rej` file is written. A hunk whose exact context has
shifted by a few lines (an offset) is still accepted. When regenerated text
is unchanged, `apply_build_patch` preserves the existing output timestamp to
avoid unnecessary rebuilds.

The central `CMakeLists.txt` and the standalone CMake projects
(`apps/latency` and `apps/latency-cost`) all include `cmake/patch.cmake`.
Run the host safety check to exercise exact, offset, and rejected fuzzy
patches along with reproducible path-mapping rules.

```sh
PATH="$HOME/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH" \
  python3 checks/audit-build-safety-configure.py --output "$cache/build/patch-check"
```

## Reproducible images

An assertion macro such as `configASSERT` embeds `__FILE__` strings into
compiled code, and DWARF debug records embed directory paths. Without path
remapping, identical source trees checked out at different paths would
produce different binary images. The central build attaches
`-ffile-prefix-map` flags to every target through the `sunstone-path-maps`
interface library (`cmake/aarch64-clang.cmake`), rewriting each absolute
root to a fixed logical name.

| Root | Name |
| --- | --- |
| Repository checkout | `src` |
| Build directory | `build` |
| `FREERTOS_DIR`, `TINYUSB_DIR` | `freertos`, `tinyusb` |
| `SUNSTONE_RSN_DIR`, `SUNSTONE_NETWORK_C_HEADERS` | `rsn`, `c-headers` |
| Checkouts in `SUNSTONE_EXTERNAL_APPLICATIONS` in list order | `application-0`, `application-1`, … |
| `NEWLIB_ROOT`, `NEWLIB_SMP_ROOT` | `newlib`, `newlib-smp` |
| `SUNSTONE_SOURCE_CACHE` (default `~/.cache/sunstoneos/sources`) and its parent | `sources`, `cache` |

With these maps, central targets such as `kernel-check` and integrated OS
images built from two checkouts at different paths produce the same build
identities and carry no host `/home` path inside loadable Executable and
Linkable Format (ELF) segments. The maps live on the interface library
instead of individual target `COMPILE_OPTIONS` because image build
identities hash those compile options, and hashing the map flags would
re-introduce the raw paths. Standalone CMake projects (`apps/latency` and
`apps/latency-cost`) do not go through the central `CMakeLists.txt` and do
not receive `sunstone-path-maps`.

Each OS image build directory records `build-id.txt` and
`build-id-inputs.txt`. The file `build-id-inputs.txt` lists the text
components of the build identity first (one per line), followed by
`<sha256>  <path>` lines for every hashed input file and static library in
canonical portable-path order. Joining the text lines with `;` and appending
the 64-character hex digests forms the exact string whose SHA-256 is
`build-id.txt`, so two disagreeing builds can be compared line by line with
`diff`. Run `checks/build-id-inputs.py` (with `--build DIRECTORY` for a
configured image) to verify that the record reproduces `build-id.txt`.

Two additional host checks test build identity behavior without running a
board. `checks/build-id-checkout-path.py` configures copies of the checkout
at two different directory depths and verifies that every generated
`build-id.txt` matches while a one-byte source edit changes the OS image ID.
`checks/build-identity.py` checks that OS image identities change when
linked headers, flags, or options change, and stay unchanged when unrelated
emulator-only sources change. Pass the central cache options after `--`.

```sh
python3 checks/build-identity.py --work "$cache/build/identity-check" -- \
  -DFREERTOS_DIR="$freertos" -DTINYUSB_DIR="$tinyusb" ...
```

For USB3 physical layer (PHY) register tables, the OS build locates the
pinned Cadence PHY source at its lock archive path under
`SUNSTONE_SOURCE_CACHE`, where
`tools/fetch-sources.py pcie-sunxi-cadence-combophy-c` places it. Older
caches holding the extracted board-kernel path
`pcie/kernel/bsp/drivers/phy/sunxi-cadence-combophy.c` are still accepted,
and `drivers/usb/host/cadence-source.py` verifies the pinned digest on
whichever copy is present.

### Shared helper for returning-platform builds

`tools/returning_build.py` provides `ReturningPlatform` for builders that
link new translation units against prebuilt platform objects (monitor, boot,
I2C, FreeRTOS, and power management integrated circuit (PMIC) provider units
matching `a733-power-probe` and `checks/pmic-provider-probe`). When reusing
accepted objects from earlier evidence (defaulting to
`pmic-provider-probe-20261018`), `ReturningPlatform` checks every recorded
header dependency against the current checkout and refuses to link if any
header changed or still points into another Git worktree, because reused
objects retain their original struct layouts. Passing
`--platform-build <dir>` against a central build directory configured from
this checkout with `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` builds
`a733-power-probe` and compiles the provider units from current source with
`-Werror`, removing any dependence on earlier evidence. The older standalone
`apps/*-returning` and `apps/npu-finite` builder scripts have been retired
in favor of the integrated OS image.

### Building the patched FEL recovery tool

Allwinner's FEL protocol is the USB recovery loader built into the A733 boot
ROM. Build the patched host `sunxi-fel` binary from the locked `sunxi-tools`
archive with one command (host-only, no USB access).

```sh
python3 tools/build-sunxi-fel.py --output "$cache/build/sunxi-fel-rebuild"
```

The script extracts the locked `sunxi-tools` archive, applies the four
patches listed in [the source record](sources.md#local-compatibility-patches)
with `--fuzz=0`, runs `make sunxi-fel`, and writes `build.json` recording
the compiler version and binary SHA-256 without executing the tool. If the
output path already exists, the script creates a unique child directory and
prints the resulting binary and record paths. When the host lacks system
`libusb-1.0` or `libfdt` development packages, append make variables such as
`LIBUSB_CFLAGS=-I<dir>/usr/include/libusb-1.0 LIBUSB_LIBS=-l:libusb-1.0.so.0`.
The reference host build used GCC 15.2.0 with headers from
`libusb-1.0-0-dev` `2:1.0.29-2build1` and `libfdt-dev` `1.7.2-2ubuntu1`,
producing SHA-256
`4a54cdc179baafbdecac47eb85714c3745d6d9952e05b482c7016afd4b22bf3e`.

## What the check establishes

`checks/kernel.c` creates three statically allocated tasks to verify the
AArch64 FreeRTOS port under QEMU. A producer task (priority 3) sends
integers 1 through 100 over a four-entry queue. A higher-priority consumer
task (priority 4) receives and verifies every value in order. A
lower-priority busy task (priority 1) loops without yielding, forcing timer
preemption to give the other tasks CPU time.

Both the producer and consumer preserve distinct values in callee-saved
floating-point registers across context switches (`checks/fp-context.S`).
The run passes after 100 ordered exchanges, at least 100 kernel ticks, and
nonzero progress by the busy task. Any missing interrupt, corrupted queue
value, register mismatch, failed assertion, or 10-second timeout fails the
check.

The `kernel-check` ELF uses identity mappings (virtual address equals
physical address) with Normal Cacheable attributes for RAM and Device
attributes for peripherals. In this minimal QEMU target, code and data share
writable and executable mappings. Separate section permissions, symmetric
multiprocessing (SMP), dynamic allocation, and physical A733 services belong
to the full OS image ([os-image.md](os-image.md)) and its memory layout
([application-memory-layout.md](designs/application-memory-layout.md)).

The recorded reference image from 2026-10-15 has SHA-256
`d0fcaa3f5985c4ad726000399e5eaeaed53064e27ed3789b7aa1ef7c81ce7787` and
completed 100 exchanges in 100 ticks. Its ELF sections total 18,168 bytes of
code and read-only data, 8 bytes of initialized data, and 71,024 bytes of
reserved RAM including stacks and page tables.

`tools/check-kernel.py` saves raw output and input digests to
`~/.cache/sunstoneos/evidence/kernel-check.json`. When the ELF, QEMU binary,
QEMU's shared libraries, command line, and checker script all match a prior
passing run, the checker reuses the stored result instead of re-running QEMU.

The separate [SMP target](smp.md) exercises multi-core scheduling with
shared memory, queues, and mutexes in QEMU. Select `smp-kernel-model`
explicitly to build it, while `kernel-check` and the single-core A733 checks
keep their single-core port.

The integrated OS image composes its sources, options, and USB host objects
in `cmake/sunstone-os-core.cmake` on the cached eight-core platform, and its
storage service handles microSD card writes. When `SUNSTONE_RADIO=ON` (the
default), it requires `SUNSTONE_RSN_DIR` for the authenticated
`wpa_supplicant` source. Every OS image runs until stopped, and
`add_sunstone_image` takes only the `APPLICATION` argument.
