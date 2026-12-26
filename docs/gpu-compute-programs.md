# Offline compute context programs

The native context-program builder
([include/pvr_compute_programs.h](../include/pvr_compute_programs.h),
[drivers/gpu/pvr_compute_programs.c](../drivers/gpu/pvr_compute_programs.c))
generates the Unified Shading Cluster (USC) shader binaries, Programmable Data
Sequencer (PDS) launch programs, and seven static switch-register images
required to save and restore a private A733 compute context. It is checked
byte-for-byte against pinned Mesa output and is linked into every GPU-enabled
OS image (`SUNSTONE_GPU=ON`), where board runs on ports 3-1 and 3-3 exercise
it whenever a compute context is created or reopened.
[GPU status](status/gpu.md)

The USC executes two embedded shared-register helper kernels (store and load).
Four PDS programs supply buffer addresses and dispatch those store and load
kernels for each of two shared-register state buffers (A and B), and a fifth
PDS program terminates the context task and releases shared register partitions.

## Programs and allocation requirements

`pvr_compute_programs_build` accepts only A733 BVNC `36.56.104.183` and the
single-core (`MC1`) construction profile (`execution_cores == 1`). That
feature profile uses conditional USC dispatch, ordinary compute barriers, and
no compute Morton mode.

| Allocation | Emitted content | Required allocation bytes |
| --- | --- | ---: |
| `PVR_PROGRAM_USC_STORE` | 624 code bytes, 10 temporary registers | 704 |
| `PVR_PROGRAM_USC_LOAD` | 568 code bytes, 10 temporary registers | 640 |
| `PVR_PROGRAM_PDS_STORE_A/B`, `LOAD_A/B` | 64 data bytes and 24 code bytes each | 128 each |
| `PVR_PROGRAM_PDS_TERMINATE` | 16 data bytes and 20 code bytes | 64 |
| `PVR_PROGRAM_SHARED_A/B` | 48 management bytes and 16,384 shared-register bytes each | 16,448 each |
| `PVR_PROGRAM_CDM_RESUME` | Four-core maximum Compute Data Master (CDM) resume layout | 512 |

Every GPU allocation starts on a 64-byte boundary. Both USC allocations include
the hardware-required 32 bytes of zeroed instruction prefetch space. Sizes are
rounded up to 64-byte cache lines and all padding is zeroed, totaling 35,328
bytes across the ten regions. CPU byte views may be unaligned, while the
configuration and result structs require standard C alignment.

The two embedded USC binaries come from Mesa's `cs_store_sr_1024_common` and
`cs_load_sr_256_common` OpenCL kernels (`drivers/gpu/pvr_compute_usc.inc`),
preserving the compiler's temporary-register metadata. The builder emits the
PDS address constants (stored low 32-bit word first so `DOUTW` loads the low
half into even registers) and fixed PDS instructions natively without invoking
a runtime compiler. The seven resulting 64-bit register words match the exact
order expected by [pvr_compute_context_build](gpu-compute-context.md).

PDS switch registers encode offsets relative to the PDS heap base, USC
dispatch encodes an offset relative to the USC heap base, and shared-state
constants hold full 40-bit GPU virtual addresses. The CDM resume address is
returned in `struct pvr_compute_program_result` for compute job submission.

## Admission and ownership

The caller provides three disjoint GPU virtual heaps (PDS, USC, and general
memory) within the 40-bit GPU virtual address space, with PDS and USC heap
sizes bounded to 32-bit offsets. Shared-state allocations live in the PDS heap
and resume state lives in general memory.

The caller also passes up to 16 exclusion ranges (`excluded`), starting with
the five MIPS-heap objects (compute context, register state, CCCB control,
CCCB ring, and VM record). The builder validates disjointness, alignment,
exact allocation lengths, heap bounds, and input/output separation before
writing any bytes.

Because logical range checks cannot detect physical page aliases or verify GPU
page-table permissions, `pvr_compute_programs_build` requires a privileged
`admit` callback and nonzero `admission_token`. Before returning `1`, that
callback must verify the following conditions.

- The selected device and `MC1` construction profile match the supported branch,
  and physical [core-count admission](gpu-compute-mode.md) is required before
  execution.
- The context is unattached and all ten backing buffers are exclusively owned.
- CPU views and GPU mappings refer to the same physical pages with appropriate
  permissions and no conflicting aliases.
- Heap base addresses match the programmed USC and PDS hardware heap bases.

The callback must remain bounded, leave inputs and outputs unchanged, and keep
its own context disjoint from all output buffers. Publication, cache
maintenance, context attachment, and shutdown remain separate steps managed by
the compute queue and GPU service.

## Compiler reproduction and source comparison

The embedded USC binaries come from Mesa revision
`86c7176d2dd0065555521bf8c61f208bf53c75d6`
([source archive](https://gitlab.freedesktop.org/mesa/mesa/-/archive/86c7176d2dd0065555521bf8c61f208bf53c75d6/mesa-86c7176d2dd0065555521bf8c61f208bf53c75d6.tar.gz),
SHA-256 `ca5e3ac4b61b8dc659cc489c7eb3c7bcc750f6820fbf39f0b831ac87fb00da58`),
retaining the applicable MIT license notices.

Host compiler builds use LLVM/Clang 21.1.8, SPIR-V Tools 2026.1,
LLVM-SPIRV-Translator 21.1.5, Meson 1.12.1, Ninja 1.13.2, and Python 3.14 in a
private host cache. Configure Mesa with the following Meson options and build
only `src/imagination/pco/uscgen/pco_uscgen_programs.c` with Ninja.

```text
-Dbuildtype=release -Dgallium-drivers=[] -Dvulkan-drivers=[]
-Dtools=imagination -Dplatforms=[] -Dglx=disabled -Degl=disabled
-Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=enabled
-Dshared-llvm=enabled -Dmesa-clc=enabled -Dprecomp-compiler=enabled
-Dinstall-mesa-clc=true -Dbuild-tests=false -Dvideo-codecs=[]
-Dshader-cache=disabled -Dglvnd=disabled --wrap-mode=nodownload
```

Compiling the patched `common.cl` to SPIR-V with `mesa_clc` and lowering with `pco_clc`
under `PCO_DEBUG=no_pred_cf` produces the two embedded USC binaries below.

| Program | SHA-256 |
| --- | --- |
| Store (`cs_store_sr_1024_common`) | `bf1f40eb1de160100891561f4261bdcf43bfe2bb1f4d06bbfcfe37da9d2ac40c` |
| Load (`cs_load_sr_256_common`) | `451feeb7990b38a441b7fb8e3c1089171877e01c55cce332e09a413cba51c73f` |

For user compute shaders, the offline application compiler
(`tools/gpu-program-compile.py`) follows Mesa's default predicated control flow
(`src/imagination/pco/pco_cf.c:55–114`). Pass `--no-predicated-cf` to reproduce
shaders compiled with `PCO_DEBUG=no_pred_cf`.

Run the focused host comparison check against an existing host Mesa build
without triggering an automatic compiler rebuild.

```sh
python3 checks/pvr-compute-programs.py \
  --mesa-source ~/.cache/sunstoneos/gpu-producer-build/mesa \
  --mesa-build ~/.cache/sunstoneos/gpu-producer-build/build \
  --evidence "$(mktemp -d)"
```

The check applies the [context switch fixes](../sdk/mesa/winsys/context-switch.patch)
to temporary copies of two pinned sources. It regenerates the kernels using
the existing compiler, then compares all 35,392 bytes (ten allocations and
the 64-byte result) at ordinary and near-limit heap offsets. Both paths use
low-word-first addresses and stop after the final partial burst. See the
[board results](status/gpu.md) for the faults these changes address.

`drivers/gpu/pvr_compute_programs.c` is linked into `sunstone-a733-os-core`
when `SUNSTONE_GPU=ON` and into the QEMU `gpu-service-model` targets. Board
runs on ports 3-1 and 3-3 exercise these context-switch allocations on every
compute workload, while multicore shared-register addressing remains
unimplemented because A733 silicon is single-core (`MC1`).
