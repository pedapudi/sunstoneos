# Design: CPU clock grants, A76 placement and performance modes at run time

Status: **implemented** (series 2; the design panel reviewed it before the code). This is series 2 of [one-os-image.md](one-os-image.md). It changes how the DCDC3 and DCDC5 rail writes and the CPU, DSU PLL writes are granted, so it is a voltage and power change under the review gate in `AGENTS.md`.

Readers are assumed to know [cpu-clock.md](../cpu-clock.md), [cpu-a76-dvfs.md](cpu-a76-dvfs.md), [performance-modes.md](performance-modes.md) and the foundation of one-os-image.md (the granted set `os_session.granted`, `os_granted()`, the refusal table in `apps/os/grants.c`).

## What the build options did, and the run-time form that replaced them

This table records the inventory the series started from. All four options are removed.

| Option | Effect |
| --- | --- |
| `A733_A76_ADMITTED` | `apps/os/cpu.c` `os_cpu_admit` (read-only: CPU-B PLL locked and decodable, else the thermal start refuses); PLL page mappings in `thermal.c`; placement constants `A733_SMP_APPLICATION_CORE` 6 and `_WORKER_CORE` 7 (2 and 3 without); `application.c` places the main task on the core that `ss_main_task` names. Without it an application that asks for an A76 core is placed on core 2 without a message. It changes nothing in the port, scheduler, GIC or MMU, and cores 6 and 7 are released by the boot loop in every image. |
| `SUNSTONE_A733_OS_CPU_CLOCK` | The 96-byte grant record in the session; the owner state machine `os_cpu_clock_step` in the thermal task, which requests each granted cluster's maximum once and then lets the driver follow the thermal level; USB0 operation 7; `ss_clock_ready`, `ss_activity_*`, `ss_clock_info`. This is the only code that writes DCDC3, DCDC5 and the CPU, DSU PLLs. |
| `SUNSTONE_A733_OS_PERF`, `_PERF_BOOT` | `perf.c`, `a733_perf_mode.c`, the NPU and GPU hooks, USB0 operation 8, speed-bin admission. `OS_PERF_BOOT_MODE` (1 high, 2 low) also sets the GPU start rate and the NPU boot profile. |

## What protects the writes today

1. The compile flag: an image without `CPU_CLOCK` has no code that writes.
2. The grant record, checked at EL3 admission by `a733_cpu_clock_grant_load`: magic, version, size, nonzero owner; for a grant that names clusters, the board session's epoch and generation, 1 to 64 changes, each admitted cluster's maximum equal to a row of the driver's table, zero for the others, and a **nonzero** approval hash. A record with no clusters must be all zero.
3. The driver: a transition needs a grant bit and an unused change; every write goes through a clock lease and a rail lease; the thermal policy lowers clusters at THROTTLE.
4. The host preparation (`tools/board_images.py`): a grant whose maxima are not the reviewed points (CPU-L 1794 MHz, CPU-B 2002 MHz) is refused unless the preparer passes `--approved-by coordinator`.

**The approval hash proves nothing today.** `cpu-clock.md` and `os-image-history.md` say the hash identifies a record that binds board, image, session and step. I found no code that builds such a record or checks the hash: the image tests only that it is nonzero, and the session builders copy a template's bytes. The tool that the older design promises (`apps/os/prepare.py` writing the approval and B1 records) does not exist, and the grep for the symbols finds only documents. So the gate for the rail writes is layers 1, 3 and 4, and layer 2 is a format check. In one image, layer 1 disappears, so the gate has to carry more weight.

## Decision

### The application names its placement; the session carries the grant

The application's placement is its init hook's `ss_main_task` call: a main
task or an init-hook task on a Cortex-A76 core makes the thermal start check
the CPU boot point (`os_cpu_admit`) and refuse the start when it fails. Nothing
in the application asks for a clock change. The session grants it.

The grant record is 96 bytes (extent type 4, record version 1). Its `clusters`,
`max_mhz`, `changes` and `perf` fields name what the session admits, and its
epoch and generation name the carrying board session
(`include/a733_cpu_clock.h`). A session without a record gets the read-only
behaviour below, and `ss_clock_ready()` returns 1 at once, as an image without a
grant does. The approval of a person is not in the record: the board queue's
`--approved-by coordinator` and the reviewed-points rule of
`tools/board_images.py` record the approver in the run's evidence record.

### The board description

A table in the board port (`platform/a733/board_caps.c`, a constant): the CPU clusters the board has with their core masks (A55 0x3f, A76 0xc0 for the A733), the DVFS speed-bin source (the SID word at 0x0300624c) and the cluster rails (DCDC5 for CPU-L and DSU, DCDC3 for CPU-B). The QEMU board port lists no A76 cores, which turns a host check of the refusal into a boot check. No run-time probing: the table is data of the port.

### Admission (EL3, `os_session_valid`)

The grant check (`apps/os/admission.c`) runs these steps:

1. Magic, version, size, owner, epoch and generation (`a733_cpu_clock_grant_load`).
2. A grant with `perf` names both clusters (the performance service switches both, or none), and the SID speed bin has an entry in the performance table.
3. A returning session carries a grant of both clusters with at least four changes and no performance service.
4. A main task or init-hook task on an A76 core makes `os_cpu_admit` run at the thermal start; it refuses the application's start when the CPU-B PLL is not locked at the boot value.

A refusal names its reason in the decode sub-term space (`A733_DECODE_SERVICE`).

### Run time (EL1)

`os_cpu_clock_step` begins with `os_granted(OS_GRANT_CPU_CLOCK)` and returns 0 without a register access, **not even the read-only inspection**: an ungranted session reads nothing of the CPU clock tree. A record with `clusters == 0` (granted, nothing admitted) keeps today's inspection pass, which is read-only. `os_cpu_admit` runs only when the application is placed on an A76 core or the session grants the CPU clock. The perf service is created only when the grant names it; USB0 operations 7 and 8 answer "not provided" otherwise (today they are absent from the image; their op numbers are not reused). The GPU and NPU performance hooks are already guarded by `config.performance_begin` pointers in the GPU service and by `perf` state in `npu.c`; the series replaces `#ifdef SUNSTONE_A733_OS_PERF` there with the pointer being null, so a disabled service costs the null test it already pays.

The boot mode is the grant's `perf` field, which the GPU service and `npu.c` read.

### What stays the same

The driver, the lease and rail coordination, the thermal policy, the order of requests, the 2 us mux wait, the readbacks, the fault records. The series moves where the decision is made, not how a transition is performed.

## Measurable budgets

| Budget | Before | Limit after |
| --- | --- | --- |
| Register accesses of an ungranted session, CPU clock tree, rails and PMIC | not testable (code absent) | zero, by a trap in the host model (below) |
| Cost of an ungranted thermal step | no code | one load of `granted` |
| Thermal step with a grant | measured by `checks/os-thermal-cadence.py` | unchanged within the check's tolerance; the check runs before and after |
| Instructions of the GPU job path with performance modes off | `#ifdef` removed code | the null test already in `pvr_gpu_service.c`; the series counts the instructions of the submit and completion paths with `llvm-objdump` before and after and records both |
| Image size | `all` 867,100 bytes of text + rodata | within +2 KiB for the board table |

An unexplained regression in any row blocks the series.

## Checks

- `checks/os-cpu-clock-owner.c` and `checks/cpu-clock-model.c` (existing models): add the grant's bounds.
- New cases in `checks/os-session-grants.py`: a table of grants (both clusters, one cluster, perf without both clusters, a record for another session, too few changes); each refusal must come with its sub-term.
- Ungranted trap: the real `os_cpu_clock_step` against an ungranted session with the clock, rail and PMIC providers replaced by functions that stop the program; a mutation that removes the guard must fail it (as case 32 of `os-npu-service.py` does for the NPU).
- A76 placement: a main task on an A76 core against a board table without A76 is refused at admission; a silent placement on core 2 is a failing case.
- `checks/perf-mode.py` against the grant's boot mode, and `checks/os-cpu-clock-native.py`, run on the one image.
- Host tools: `tools/session.py` writes the grant; `tools/board_images.py` rejects a grant at an unreviewed point; both are exercised by `checks/os-session-host.py`.

## Effects outside the OS

- Done: the three variants `cpu-clock`, `perf` and `perf-npu-low` leave `VARIANTS`; the options `A733_A76_ADMITTED`, `SUNSTONE_A733_OS_CPU_CLOCK`, `_PERF` and `_PERF_BOOT` leave the CMake; the `ret-npu-load`, `ret-gpu` and `ret-latency` recipes drop three flags each.
- `include/a733_smp_placement.h` loses its `#ifdef`: the application core comes from the placement call, and the `_Static_assert`s in `apps/os/start.c` become the admission check.
- The queue-mode NPU rule (the A76 cluster is refused because the ring's route is core 1) is an admission row of the refusal table (NPU queue with an A76 main task), unchanged in effect.

## Questions for the panel

1. **Hardware performance:** the ungranted thermal step does one load and no register access; a granted session does what it does today. Is there a path where the one image costs a granted session more than the CPU-clock build does? I found none.
2. **Correctness:** the record does not prove a person's approval, because EL3 cannot see the person. If the panel wants an approver identity in the record, the record gets a field and the queue's approver is written into it.
