# Design: one OS image, with services chosen at run time

Status: the foundation (granted set, session records, fixed service ids, refusal table, ungranted-service checks) is **implemented and host checked**. The CPU series (series 2: CPU clock grant, A76 placement and performance modes as run-time grants) and the service series (series 3: I2S capture and the radio in every image, the headset as a library that the application links, retired on 2026-12-13 for the Bluetooth controller's HFP gateway) and the NPU series (series 4: the service, its EL0 ring and its observer in every image) are **implemented**; the lifetime series (series 5) has its resident part **implemented** at EL3 and EL1, and `SUNSTONE_A733_OS_RESIDENT` is removed: the supervised lifetime is qualified on the board in the one image, and the resident lifetime is host-tested and **unqualified on the board**. The sizes in "Size" are measured on the all-in link and, for the headset library, on the headset fixture image.

Readers are assumed to know [os-image.md](../os-image.md), [app-abi.md](app-abi.md) (application placement, session extents, device bitmap) and [application-memory-layout.md](application-memory-layout.md).

## Problem

The OS is built from compile-time options. The integration gate builds 16 OS variants from eight `SUNSTONE_A733_OS_*` options, `A733_A76_ADMITTED` and the NPU catalogue and model variables (`VARIANTS` in `tools/integration-gate.py`). The options appear in 151 lines of CMake, and the C, header, Python and JSON files that depend on them number more than 70. No shipped configuration needs more than one OS. Each option multiplies builds and checks, and each pairing that the options forbid is a rule the build must enforce and a combination no check covers.

## Decision

One OS image contains every service. Three inputs decide at run time which services start:

1. **The application** states which services it uses by what it links: the services in `LIBRARIES` of `add_sunstone_application` and the NPU entry points it calls. Its placement call (`ss_main_task`) states its cores.
2. **The board description** states what the board has and allows: radio module present, I2S microphone wired, A76 cores present, the speed bin. The A733 values come from the fixed board topology, the SID words and the MIDR; they are compiled-in tables of the board port, not build options.
3. **The sealed session** carries the facts and approvals of each granted service as a typed extent (type, length, payload). The extent mechanism already exists: thermal (1), audio (2), NPU (3), CPU grant (4), JPEG (5), USB memory (6), DMA (7).

EL3 admission computes the **granted set** once: a service is granted when the image links it, the board description allows it, and the session carries a valid extent for it. The set is sealed in EL3 monitor memory. Every later decision reads the set.

## The rules that carry over

### Hardware is touched only when requested

The compile flag guaranteed that an unqualified driver contained no code that could run. The run-time form has to guarantee that no register of an ungranted service is accessed, even though its code is in the image. Four layers provide that:

1. **Start entries return first.** Every service start entry (`os_radio_start`, `os_audio_*`, `os_npu_start`, `os_cpu_clock_step`, the perf owner) begins with `os_granted(SERVICE)` and returns success without creating a task, unmasking an interrupt or reading a register when the service is not granted. The test is a read of the sealed set; it costs one load at start and nothing afterwards.
2. **Task creation and interrupt enabling follow the grant.** The generated tables list every service. The interrupt route table (`a733_irq_routes`) only sets the group, priority and target core of an INTID in the GIC distributor; the enable of the INTID is in the granted service's own start entry, so an ungranted INTID (97 NPU, 143 I2S and DMA0, 95 GPU) is routed but never enabled. INTID 143 is DMA0's one line for all its channels; when a session grants both the I2S stream and the RAM-copy service, the stream's pool is DMA0's one owner and carries the copy channels too (apps/os/dma.c), so the line has one handler.
3. **Approvals stay in the session.** Writes that need a coordinator approval stay behind the record that already authenticates them: the CPU grant record (`a733_cpu_clock_grant_load`: board epoch and generation, change count, approval hash binding the image, board, session and step), the radio profile digest and first-run BLDO5 guard, the NPU `command_admission` and thermal ALLOW. A service with no valid extent cannot be granted, so a session without a CPU grant cannot write DCDC3, DCDC5 or a CPU PLL, and a session without a radio profile cannot power the module. The record check moves nowhere: it still runs at EL3 admission (`os_session_valid`), now keyed by the granted set instead of by `#ifdef`.
4. **Host checks prove it.** For each service a check runs the real start entries against a session that does not grant it, and every call into the service stops the program (an unresolved-call trap in `checks/os-npu-service.py` case 32, a counted wrapper of the stream open in `checks/os-image-audio.py`, an unreadable profile and zero authorized pins in `checks/os-image-radio.py`). A mutation of the NPU guard fails case 32. The compile flag could not be tested this way; the run-time gate is.

One gap is closed by this work. Today the A76 cores are released by the cached SMP boot loop for every image (`platform/a733-smp-cached/boot.c`), so "A76 admitted" is a placement permission, not a power-on. The run-time form keeps that: the permission is the board description plus the application's placement, and an application placed on an A76 core on a board or session that does not allow it is refused at admission.

### No artificial caps

Any table that varied between variants is sized from the declaration at registration, not fixed at a maximum:

- **Session.** `os_session_extent` returns each record from the sealed copy.
  The encoded span must fit the upload range and the linked read-only data block.
  Admission allocates the grant spans and large-region slots from their encoded counts.
- **Service table.** `OS_SERVICE_*` ids become a fixed enum that includes every service (today the ids shift with the options). `services_state` already keeps a `required` mask; it extends to the granted set.
- **NPU.** Slots, graphs, links, graph bytes and tensor bytes already come from the declaration (`npu-declaration.c`). The remaining fixed pieces are removed: the model table (see NPU), the EL1 metadata arena (`os-npu-meta.h`, being deleted by `work/umem-dynamic-pool-1103`; this work builds on it once it lands and does not touch pool sizing, `SUNSTONE_OS_NPU_POOL_BASE` or `SUNSTONE_OS_NPU_POOL_BYTES`), and the queue depth. The depth sized `entry[]` in `struct ss_npu_queue`, an ABI shared with EL0 (`SS_NPU_QUEUE_MAX_DEPTH`, default 64). The ring's entries are now carved with its tables at admission, `in_flight` of them, and the constant is gone.
- **Audio.** The session's I2S0 frame count sizes the capture buffer at admission. It accommodates two 16-bit channels, rounds the PCM span to a whole DMA period and reserves 64 bytes of container headroom. The unified ledger holds the DMA service and stream state in private owner memory.
- **USB.** The input event queue takes its depth from `ss_input_open` and its storage from the unified ledger at that open (implemented). The device records and the serial slots are still fixed; [application status](../status/application.md) items 9 and 10 give what blocks them.
- **Placement.** `A733_SMP_APPLICATION_CORE` and `_WORKER_CORE` become run-time values read from the grant; the `_Static_assert`s in `apps/os/start.c` become admission checks.

## Inventory by option

Counts are tracked files that mention the option, including docs.

### `SUNSTONE_A733_OS_RESIDENT` (lifetime, removed)

- **Status: implemented; the option is removed.** Every OS image admits the supervised and resident lifetimes, and the returning one (next section), and selects one from the verified contract magic. Code that runs at EL3 or EL1 calls `os_lifetime()` (`apps/os/lifetime.c`): at EL3 it returns the lifetime of the contract under admission while that contract's session is decoded, and the EL3 lifetime word afterwards; at EL1 it returns the sealed copy and loads no monitor memory. EL1-only code tests `BOARD_RESIDENT()` (`apps/board/application.h`), a read of the sealed copy. The items in the next point are now run-time branches, except the held-policy steps and the boot patch, which the EL3 stage made run-time. The refused compositions carry the lifetimes they apply in. USB0 enumerates as `1f3a:efe8` in every lifetime, and the host tells the OS from the boot ROM by `bcdDevice` 0x0100 (`tools/usb-access.py`). The board's supervised radio bounds are compiled as `board_radio_profile_supervised` (`apps/os/radio_profile_supervised.c`) beside the resident ones. `platform/qemu-os` takes the lifetime from its scenario, so its resident cases run on the supervised cases' image.
- **Compiled in or out, before:** `SUNSTONE_BOARD_RESIDENT`: the contract magic (`A733_OS_RESIDENT_CONTRACT_MAGIC` against the supervised one) and the board timing validator in `apps/board/admission.c` (resident: no deadline, expiry at armed time plus 4 s, watchdog fields set; supervised: 60 s, zero watchdog fields); the `supervise()` renewal task and `apps/os/watchdog.c`; the run's lifetime and return-reserve checks (`session.c:161`) and `grant.finish_by_us` (`application.c:409`); the USB0 product id; the audio DMA established flag (0x3f against 0x5f); the NPU end-of-work cap; `radio_profile.c` timing (a 120 s bootstrap offset and the lifetime as the station's end, against 60 s); extra held-policy steps in `platform/a733/cpu_start.c`; `boot-resident.patch` (drops one EL3 readback). The stage-2 loader builds only the resident contract.
- **Why an option:** commit 5be126a5 says every board image ended at a fixed deadline and `SUNSTONE_BOARD_RESIDENT` admitted a contract with its own magic that arms the four-second watchdog. `os-image-history.md` keeps the supervised lifetime "for the first physical runs". It is risk containment, not a size or ISA reason.
- **Run-time form:** the lifetime is already encoded in the contract the loader or host writes: the magic. EL3 admission accepts the set of magics, and selects the timing validator and the watchdog expectation from the verified magic before any readback. Application, session decode, NPU, audio and radio code read the admitted lifetime from a sealed field, not a macro. The choice never comes from session or application bytes: a wrong choice would leave a watchdog armed with no renewer.
- **Stays a build option:** the stage-2 loader (a separate program, 32,608 bytes against a fixed limit). `boot-resident.patch` is the only EL3 boot difference and folds into a run-time branch on the magic. The resident lifetime adds no stop-path branch; the lifetime word it introduces is described in "Lifetime word and sealed session".

### Returning lifetime (formerly `SUNSTONE_A733_OS_CPU_RETURN`)

- **Status: implemented; the option is removed.** A configure drops `SUNSTONE_A733_OS_CPU_RETURN` from the cache with a warning, so a build directory configured before the removal still configures. `checks/removed-options.py` fails any tracked file that still tests this or another removed option. The returning lifetime has its own contract magic (`A733_OS_RETURN_CONTRACT_MAGIC`), its own result magic and the lifetime word value 3 (`A733_LIFETIME_RETURN`). Every OS image admits the supervised, resident and returning magics. An image built with the scanning radio, the GPU recovery test or the GPU bisect admits only the returning magic: CMake defines `SUNSTONE_A733_OS_RETURN_ONLY` for it, and its `os_contract_profile` names only the returning magic. An image with the USB class services refuses the returning magic, because the USB host stack has no returning retirement; CMake refuses the USB class services together with an option that requires the returning lifetime. The runner and the host admission launch the magic in the third word of `os_contract_profile` (`tools/host_admission.py` `returning_magic`), so the runner launches every image that admits the returning lifetime in it, and an image with the USB class services in the supervised lifetime.
- **Before:** 12 patch files (about 800 lines) over 11 units, applied only with the option: the EL3 stop handler (WDT0 shortened to 0.5 s and restarted so that the board returns to FEL), the vector and terminal code, the boot, `cpu-return*.c`, `cpu-return-el0.S`, the GPU park and retire path and the NPU retirement wait in `ss_finish`. Commit 6976bc48 made it an option to keep the other lifetimes unchanged while it was qualified.
- **EL1 branches:** `os_returning()` (`apps/os/cpu-return.h`) reads the sealed lifetime copy. The CPU clock entry check (`cpu.c`), the returning start (`start.c`), the thermal reports (`thermal.c`), the failure, panic and unexpected-interrupt returns (`main.patch`, `platform.patch`), the supervisor's renewal step, the core-7 affinity, the GPU park and retire path (`gpu.c`, `drivers/gpu/pvr_gpu_service.c`) and the retirement steps of `ss_finish` (`application.c`) branch on it. The admission rule of the returning lifetime (CPU clock grant; workload 2, or 3 in the scanning image; clusters 3; at least four changes; no performance mode) applies when the session's lifetime is returning, and the returning rows of the refusal table (`apps/os/grants.c`) carry that lifetime.

USB0 task creation follows the session's `usb-device` grant in every
lifetime. Applications without that grant do not wait for USB0 readiness.
The returning lifetime refuses the grant until USB0 shutdown is qualified.
- **EL1 vector:** the breadcrumb SVCs (0x5c0d, 0x5c0e) store the RTC words only when the sealed copy is returning; SVC 0x735 goes to the returning terminal under the returning lifetime and to the kernel's handler otherwise; an EL1 synchronous fault tries the EL0 failure return (`cpu-return-el0.S`) only under the returning lifetime. Each of these paths adds one load of the sealed copy. The EL1 table maps the sealed lifetime in the read-only data block. In the OS image `sunstone_crumb` reads the same copy (`os_crumb_lifetime`) and takes the breadcrumb SVC only under the returning lifetime, so a supervised or resident session makes no trap for the per-job breadcrumbs of the NPU and GPU services.
- **Linked in every image:** `cpu-return.c`, `cpu-return-el0.S`, `cpu-return-spi.c`, `cpu-return-entry.c`, the runtime and terminal units (`return-runtime.patch`, `return-terminal.patch`) and the breadcrumbs (`SUNSTONE_CRUMBS`). Under the supervised and resident lifetimes they are reached only through SVC 0x735 or the success dispatch, which both branch on the lifetime first.
- **EL3 branches:** these places read the EL3 lifetime word, never the EL1 copy:
  - EL3 admission's watchdog check has three arms: supervised requires WDT0 disarmed, resident requires the recorded arm values, returning requires mode 0xb1, configuration 1, output 2 and no reset redirect.
  - The breadcrumb start and the entry breadcrumb run before admission, when the word is 0, so `returning()` in the boot also accepts the word 0 with the returning contract magic staged. The breadcrumbs after admission (`RETURN_CRUMB`) and `a733_qualification_boot` with the SPI save run only when the word is returning.
  - `a733_smp_stop` stores its breadcrumb, then reads the WDT0 mode and shortens a host-armed WDT0 (0x16aa0001 to 0x02050014, then a restart), only under the returning lifetime. A supervised or resident stop adds one load of the word, and of the staged magic when the word is 0, and makes no MMIO access that it did not make before.
  - The EL3 fatal vector in `continue.S` loads the word once after the record store. Under the returning lifetime a status-0 SMC branches to `a733_qualification_success_dispatch`, and the RTC fault words at 0x07090110 to 0x0709011c are stored. Every other lifetime continues to storage adoption and `a733_smp_stop`.
  - The storage-maintenance stop hook (`main.patch`, `a733_storage_maintenance_stop`) leaves its EL3 failure note in the RTC words only under the returning lifetime.
- **Stop-path rule:** a change to the EL3 stop handler or the fatal vector is allowed when a host check proves it trace-identical for the other lifetimes. `checks/el3-stop-trace.py` runs `a733_smp_stop` for statuses 0 to 16 and 54 with WDT0 disarmed, in mode 0x41 and in mode 0xb1, and the fatal vector for a status-0 SMC, a status-4 SMC and an EL3 exception, on cores 0 and 3, with the EL3 map checks passing and failing. It runs them under the words 1, 2 and 3, and under the word 0 with each magic staged (stops only). It compares every MMIO store and load and the stores to the result and fault records with a reference recorded from the tree before the change (`checks/data/el3-stop-trace.json`, from commit d8a6b513: its supervised image for the supervised and resident cases, its CPU-return latency image for the returning ones). It requires that the stop paths load the EL3 word and never the EL1 copy; the model sets the EL1 copy to a different lifetime, so a path that read it would also change its trace. Three mutations must fail it, and the check applies them to the supervised image on every run: ungating the breadcrumb store in `a733_smp_stop`, dropping the returning success-dispatch branch, and pointing the stop handler's lifetime load at the EL1 copy. The check found the ungated EL3 failure note of the storage-maintenance hook before the change landed.

### Lifetime word and sealed session

**Status: implemented at EL3 and EL1.** Every OS image admits the three OS magics, except a returning-only image, which admits the returning one. EL3 admission writes the lifetime word, the boot reads it for the watchdog readback, the result magic and the held start, and `apps/os/sealed.c` seals the session with the lifetime copy. The supervised lifetime ran on the board in this form (`ret-npu-load`: run `1793940886685882479-99c7d548` after the EL3 stage and run `1793943016757588735-a94fc5b2` after the EL1 stage, all functional predictions met). The resident lifetime is unqualified on the board: it has the host checks `checks/os-lifetime-admission.py` (which also requires that the decode applies the contract's lifetime and that `os_lifetime` at EL1 loads no monitor word), `checks/board-lifetime-admission.py`, `checks/os-sealed-session.py`, the resident cases of `checks/qemu-os-boot.py`, `checks/os-image-audio.py`, `checks/os-image-radio.py` and (until the headset's retirement) `checks/os-image-headset.py`, and the held runs of `checks/a733-cpu-start.py` and `checks/a733-cpu-entry.py`. No resident run boots from the microSD card; a FEL-launched resident run needs the four pieces listed in [application status](../status/application.md) (open work 7).

- **EL3 lifetime word:** EL3 admission writes it once, after it verifies the contract magic, in `.bss.a733_smp_monitor` inside the monitor interval at 0x42000000. EL1 has no mapping of that interval (level-2 slot 16 is invalid in the EL1 tables). The stop handler, the fatal vector, the watchdog check and the returning boot steps read only this word.
- **EL1 copy:** the application, the session decode and the services read the lifetime from a copy in the sealed session section. EL3 writes the copy together with the session; EL1 and EL0 never write it, and EL3 never reads it back.
- **Placement.** The `.sealed` section holds the length, ready flag, lifetime
  and session bytes in the read-only data block. The linker limits its payload
  to the smaller of the remaining block and the staging range. The session
  producer reads these bounds from the image's symbols.
- **Publication.** EL3 flushes the Secure alias of the metadata and admitted
  payload, copies and authenticates the bytes and writes the length and lifetime
  before setting the ready flag. It cleans and invalidates the written lines
  again. On entry to EL1, each core flushes the Nonsecure metadata before it
  reads the length and flushes the indicated payload. The first cached read then
  misses to DRAM. See [CPU coherence](../cpu-coherence.md).
- **Stale lines:** a second session in the same boot cannot exist: `board_session_prepare` refuses a second attempt, and EL3 admission refuses a result record that already carries the contract's generation. A line from the previous boot is excluded by reset-state cache invalidity, the condition [CPU coherence](../cpu-coherence.md) already requires for all image memory. The flushes in steps 1, 3 and 4 remove a clean stale line. A dirty line surviving reset would break that condition for every page of the image, not only this section. The rules relied on are architectural: with SCTLR_ELx.M = 0, data accesses are Device-nGnRnE, and DC CIVAC by address reaches the point of coherency. No copy of the Arm Architecture Reference Manual or of the Cortex-A55 and Cortex-A76 technical reference manuals is pinned in the repository.
- **Cache-order check** (`checks/os-sealed-session.py`, with the page-table check): the instruction models have no cache, so they check the order of operations: every occupied 64-byte line receives DC CIVAC at EL3 before the first store and after the last store, each core issues DC CIVAC over the Nonsecure metadata and payload before it enables translation, and no store reaches the section at EL1 or EL0. Three mutations must fail it: removing the first flush, replacing the second flush with the DC CVAC publication, and removing the EL1 flush. The check applies them to the linked image in the model.
- **Page-table check:** it walks the EL1 regime's tables as admission leaves them and requires every descriptor whose output range covers the section to be invalid or to have AP[2] set (read-only). The walk covers:
  - the level-1 table and every level-2 block from 0x40000000 to 0x48000000, including slot 14 (0x41c00000), whose attributes admission rewrites, and the GPU read-only output and GPU-written blocks;
  - the level-3 tables of the USB memory alias (`a733_cached_usb_el1_l3`) in images with the generic USB host;
  - the DRAM blocks above the boot image (`dram_map`), at level 1 and level 2;
  - every application address space that `apps/os/large.c` builds from `os_kernel_l1_head` and `os_kernel_l2_slot1`, and the ranges the unified allocator maps into it.
  
  Two mutations must fail it: the section placed in `.bss` (the check walks a range of the same size at `__bss_start`), and clearing AP[2] on the CODE block. Device MMU mappings (GPU, NPU, IOMMU) are outside this check.
- **QEMU:** `platform/qemu-os` seals at EL1 under its own link script and places `.sealed` in writable RAM. It is a host model and enforces no protection. It runs the EL3 admission at EL1, so `platform/qemu-os/lifetime.c` replaces `apps/os/lifetime.c`: the sealed copy once the session is sealed, and before that the lifetime under admission or the admitted word.

### I2S capture (formerly `SUNSTONE_A733_OS_AUDIO`)

- **Status: implemented.** Every OS image links `audio.c`, the DMA service and the I2S and audio-lease drivers.
- **Grant:** the session grants the service when `devices` has `SS_DEVICE_AUDIO_I2S` and the audio record validates. When it is not granted, `os_audio_pins`, the DMA0 open and the interrupt enable do nothing.
- **Memory.** For an I2S0 session, the ledger reserves the application's PCM extent before building its page tables and maps it for EL0. The audio owner keeps the original extent, geometry and DMA state in EL1 memory. Applications post format and capture sequence requests and read the completed PCM. Recorded input takes its own ledger extent when the application opens it.
- **Refusals.** Admission refuses the grant with the NPU, in an image with the USB camera decoder, in a supervised GPU image and with resident CPU grants. Returning capture requires the dedicated image that establishes and restores Secure DMA0 authority. [Returning OS capture](os-i2s-return.md)

### Wi-Fi station (formerly `SUNSTONE_A733_OS_RADIO`)

- **Status: implemented.** Every OS image links `radio.c`, `wifi_credential.c` and the progress reports of `main.patch` for `OS_SERVICE_RADIO` and `OS_SERVICE_NETWORK`; every image links the radio profile bounds of both lifetimes (`apps/os/radio_profile.c`). The board's `main.c` holds `.bss.radio` (354,832 bytes), so it is in every image.
- **Grant:** the device bit `SS_DEVICE_RADIO` (bit 8; `SS_DEVICE_ALL` is `(1u<<9)-1`). The radio has no session record, because the sealed board prefix already carries the profile's address, size and digest. The decode computes the board prefix's workload from the device bits: the radio adds bit 0 to the USB host's workload (1 with the USB host, 3 without), and a workload that differs from the computed one is refused.
- **Fixed addresses:** radio profile at 0x43000000 (1,872 bytes), credential record at 0x43004000 (256 bytes), firmware span from 0x43010000 (0xf0000 bytes).
- **Power-on:** unchanged. The module is powered only after the profile digest matches, the `platform_authority` and owner token check passes and the BLDO5 first-run guard holds.
- **Credential:** a session that grants the radio wipes the credential record at its end and on a failure; any other session neither waits for the record nor writes it. The runner refuses a credential for an application that does not declare the radio device and for a session that does not grant it (`tools/board.py`, `tools/board_images.py`).
- **Scanning (formerly `SUNSTONE_A733_OS_RADIO_SCAN`, removed 2026-12-13):** every image links the scan publication and the module shutdown with readbacks, and the one stop routine steps the radio's quiesce in every lifetime, so the radio is granted in every lifetime, with or without the USB host.
- **Refusals:** admission refuses the Wi-Fi station with the NPU, and the radio owner in an image with the USB camera decoder and with resident CPU grants. The radio owner serving the Bluetooth controller alone (station off) is admitted beside the NPU: that composition was measured ("The two NPU rows" below).

### Headset and mSBC (formerly `SUNSTONE_A733_OS_HEADSET` and `SUNSTONE_A733_OS_MSBC`)

- **Status: retired (2026-12-13).** The headset object library (`apps/os/headset.c` with the standalone image's `apps/bluetooth` stack), its `headset-fixture` application and the gate's `headset` variant are gone. A Bluetooth headset is now a Hands-Free peer of the bluetooth device: the Bluetooth controller service on the radio owner (`apps/os/bluetooth.c`) runs the HFP gateway, mSBC included (`include/sunstone_classic.h`, [Bluetooth bring-up](bluetooth-bringup.md)), and the application, not the OS, frames segments and WAV. The `audio-headset` device bit (3) stays defined and is refused in every session; grant bit 5 and quiesce owner 5 stay unused.
- **Codec:** mSBC is in the core with the Classic profiles (`drivers/bluetooth/bt_msbc.c` and the pinned libsbc, in every image since `SUNSTONE_A733_OS_CLASSIC_PROFILES` was removed on 2026-12-13); the HFP codec negotiation chooses CVSD or mSBC.

### `SUNSTONE_A733_OS_NPU`, `_NPU_QUEUE`, `_NPU_OBSERVE`

- **Compiles in or out:** the NPU runtime, service and client (`apps/os/npu*.c`, `drivers/npu/*`, `runtime/npu_app.c`): +102 KB `.text`, +2.3 KB `.data`, +233 KB `.bss` at the same commit (728,212 against 626,260 bytes of text with no NPU, on the umem-core build). The 296-byte `os_npu_session`; service `OS_SERVICE_NPU`; route `{97,OS_NPU_CORE,0xd8,os_npu_irq}`; the pool link script. The queue adds the EL0 ring (`npu-queue.c`, `runtime/npu_app_queue.c`) and forces the main core to 1 and refuses the A76 cluster. OBSERVE adds diagnostic sampling and needs CPU_RETURN.
- **Why an option:** commits 70403fba ("an optional supervised OS profile … work in progress"), a600b85d (queue), defb4947 (observe). `docs/designs/npu-resources.md` already says a graph named in a build list "is an optional convenience".
- **Hardware first touched:** `os_npu_start` binds the interrupt and tasks only; the first clock, reset, power-domain and SRAM-route writes come from the bootstrap task, and only after the thermal gate is ALLOW and the session extent validated.
- **Run-time form:** the session's NPU bounds (`--npu`) are the declaration. The extent keeps owner, `command_admission`, supervisor, `pck_client` and the evidence digests, but loses `catalogue` and `client_model`. The core-1 rule of the queue becomes an admission rule (the queue image refuses an A76 main task), not a macro. OBSERVE is a diagnostic: it moves to the `observe` flag of the bounds in the same extent; it stays refused outside a returning lifetime.

*Status: implemented. Every image links the service, the ring and the observer.*

- *Grant.* The session grants the NPU (`os_granted(OS_GRANT_NPU)`) only when the session carries NPU bounds, which an application that links an NPU entry point needs (`NPU_ENTRY_POINTS` in `tools/sunstone_abi.py`, read by the host tools). Every NPU entry point returns first when the NPU is not granted.
- *Ring.* A declaration of more than one job in flight selects the ring (`os_npu_session_queued`); the admission then puts the main task on core 1 and refuses the A76 cluster. The ring's entries are carved with its tables, `in_flight` of them; the application reads the depth as `<NAME>_NPU_IN_FLIGHT` from its generated header.
- *Observer.* `"observe": true` in the `npu` section sets `OS_NPU_OBSERVE` in the extent's flags word, which named the client model before (always zero, so the record keeps version 4). The image build and the admission refuse it outside the returning lifetime, and `ss_npu_observe` refuses an application that does not declare it. Each observation site is one load and one branch on the service's observer pointer, set once before the scheduler starts: on the image's compile flags, 2 instructions per register write, 2 each in the job start and the settle, at most 2 per worker iteration and 3 in the synchronous interrupt path, about 13 instructions for a synchronous job with its two register writes. The ring's submissions and its direct interrupt path pay none.
- *Size.* The supervised image with no application, before the series and after it: text 764,028 and 898,764 bytes, data 2,752 and 2,768, `.bss` 7,144,944 and 7,259,632, heap end 0x414b7d80 and 0x414d3a80. Of the 114,688 bytes the series added to `.bss`, 102,864 were the `npu` state in `apps/os/npu.c`.
- *Memory.* The NPU's runtime, its startup record, and its bootstrap and client tasks with their stacks (102,752 bytes, `struct os_npu_device`) come from the unified ledger when a session that grants the NPU is admitted: `device_take` in `apps/os/npu.c` takes one write-back extent that only EL1 can reach ([unified memory](unified-memory.md), Device owners). The `npu` static keeps the control words, the pointer to that extent and four signal words, 144 bytes in all (it was 35,632 bytes with the runtime). The signal words are the ones the application's own task reads at EL0 while it waits for retirement (`ss_finish` calls `os_npu_retirement_check`): the interrupt pending word, the interrupt stopped word, the parked word and the runtime failure word (`struct npu_service_signals` in `include/npu_service.h`). The service reaches them through `npu_service.signals`, which the owner sets before the runtime is prepared; an owner that does not set it gets words inside the service. With the whole runtime in the ledger, board run `1793936685988479024-ab3ea6c2` faulted at EL0 reading the interrupt pending word (FAR 0x48000368), because the application's tables do not map the kernel's ledger extents. Two other placements were rejected. An EL0-readable ledger extent would cost a 2 MiB block for 16 bytes, since application tables map whole blocks. A wait that enters EL1 would add a trap to every retirement check. The words in the image cost one more load per interrupt and per worker step, the load of the pointer. The image's `.bss` is writable at EL0, so the application can write these words. It could write the whole runtime, its pointers included, while the runtime was in the image; now it reaches only these four words of the NPU's state. Board run `1794464613159170511-919b9552` (mimus recognition at 512 frames on the NPU) returned with the reference transcript and CRCs and a compute time of 422.9 ms against 422.8 ms. In the integration gate's `sup` image (the supervised image with no application), the `.bss` output section that `size -A` reports shrinks by 35,520 bytes from bringup 27703d63, from 1,934,912 to 1,899,392, and the heap end moves from 0x414d9640 to 0x414d0b80.

#### The model catalogue goes

*Status: the OS image links no graph. Stage 2 removed the model table, the metadata, the linked vectors, the diagnostic client, the generator and the build options (`SUNSTONE_OS_NPU_MODELS`, `_CATALOGUE`, `_CLIENT_MODEL`, `_ALL_MODELS`, `_QUEUE_MODELS`, `_MODEL_NAME`, `_EXTERNAL_MODELS`); applications register graphs with `ss_npu_register_graph`. Step 1 copies each registered graph once into kernel memory and removes both hashes. The seal does not run at the first queue open, as first designed: the runtime's prepare, bind and service-worker creation require the scheduler not to have started, and moving them would rewrite the qualified service start. Instead the NPU bounds' `graph_input` names the session input that holds the application's graphs behind an index; admission copies them and prepares before the scheduler with each slot sized by its own graph (the encoder's pool: 33,554,432 bytes against 123,731,968 for uniform bounds). A registration after admission is refused as `SS_NPU_REGISTER_SEALED`. See docs/designs/npu-resources.md. The session's client-model word is now its flags; only the NPU report still names `os_npu_client_model`, always zero.*

`SUNSTONE_OS_NPU_CATALOGUE`, `apps/os/npu-models.json`, `apps/os/npu-catalogue.py` and the generated `npu-models.c` exist to link a reviewed allowlist of graph hashes into the image. The policy is now to run graphs as compiled, confined by the NPU page tables (proven on the board), with no program allowlist. The OS runtime already admits by structure and address (`os_npu_register`, `ss_npu_register_graph`, external models by address). So:

- **The OS links no graph and no model list.** `os_npu_models`, `os_npu_model_info`, `os_npu_model_count`, `os_npu_client_entry`, `os_npu_client_model`, `os_npu_catalogue_digest`, `os_npu_inputs` and `os_npu_references` leave the image. `SUNSTONE_OS_NPU_CLIENT_MODEL`, `_QUEUE_MODELS`, `_MODEL_NAME`, `_ALL_MODELS`, `_EXTERNAL_MODELS` and `_CATALOGUE` go with them. The session's `catalogue` digest (compared in `admission.c`) is removed.
- **Applications supply graphs by address**, as application data in an INPUT or large region, or by file once the SDK file API exists. The runtime reads tensor counts and sizes from the graph header, which it already does for registered graphs, so the model-info metadata needs no separate table. The runtime table is grown at registration.
- **The reviewed compiler outputs, with their reference inputs and outputs, become fixtures** (`tools/npu-fixtures.json` renamed for what it is, plus the artifact map) for host and board checks. Fixtures are not part of any image build.
- **The diagnostic client.** `os_npu_client_task` and its reference-vector comparison are application behavior. `npu-graphs` and `cpu-npu-concurrency` are the applications that take it over. The first step of the NPU series checks that `npu-client.c` (the SDK back end) needs nothing from the linked vectors.

Checks and tools that depend on linked models, and where each gets its graph afterwards:

| Check or tool | Today | Graph afterwards |
| --- | --- | --- |
| `checks/os-npu-service.py` and `.c` | synthetic 400-entry catalogue cycling five graphs; `--artifacts` runs an image's catalogue | the test registers the five fixture graphs with `os_npu_register`, 400 times, from fixture bytes |
| `checks/os-npu-fault.py` | runs `npu-catalogue.py` to make `npu-models.c` | links the fixture graph as test data and registers it |
| `checks/os-npu-graphs.py` | every catalogued graph through LOAD and SUBMIT on the host | iterates the fixture list and registers each graph |
| `checks/npu-runtime-bounds.py` | bounds from the catalogue models | bounds from the fixture list |
| `checks/npu-session-runtime.c` | five catalogue models on two QEMU cores | fixture graphs passed by address |
| `checks/npu-source-output.py` | writes a fixture `npu-models.json` | fixture list directly |
| `checks/npu-pool-size.py` | invokes `npu-catalogue.py` | deleted by `work/umem-dynamic-pool-1103`; not touched here |
| `apps/npu-sdk/catalogue-check.py` and `.c` | data-selected catalogues against the decoder and the real SDK bind | fixtures against the decoder and the SDK bind |
| `apps/npu-graphs` (`cmake/application.cmake`, `vectors.py`, `queue-aliases.py`) | needs `ALL_MODELS` and `CATALOGUE` | graphs in session inputs, loaded by the application |
| `apps/cpu-npu-concurrency` (`cmake/application.cmake`, `vectors.py`) | needs `MODEL_NAME=shufflenet-v2-published` and `NPU_OBSERVE` | the 964,224-byte graph in a session input; observe from the NPU bounds |
| `checks/cpu-npu-return-chain.py`, `checks/npu-app-queue.py`, `checks/npu-sdk-events.py`, `checks/npu-nocaps.py` | define `SUNSTONE_A733_OS_NPU=1` and the meta size | define nothing; run on the single image |
| `tools/host_admission.py` and `.c` | read `os_npu_client_model`, `os_npu_model_count`, `os_npu_catalogue_digest` from the ELF | read the declaration from the session |
| `tools/gate_session.py` | builds the NPU extent from image symbols | builds it from the session's NPU bounds |
| `checks/integration-gate.py` (`npu` variant test), `checks/gate-inputs.json` (`ret-npu-load`) | pass the catalogue and model name | no catalogue arguments |

#### The older finite session driver

`drivers/npu/npu_session.c`, `apps/npu-board`, `include/npu_admitted_models.h`, `tools/npu-session-catalogue.py` and `tools/npu-fixtures.json` still use the allowlist. Their only image is the `SUNSTONE_A733_NPU_BOARD` composition (`cmake/a733-npu-board.cmake`), with the host tools `tools/check-a733-npu-board-supervised.py` and `checks/npu-board-capture.py`. The OS NPU runtime (`a733_npu_runtime.c`) is the successor and shares the NPU startup sequencer and IRQ file with it (`platform/a733/npu_irq.c` is included by both `apps/os/npu-irq.c` and `apps/npu-board/irq.c`).

I propose retiring it: delete `npu_session.c`, `apps/npu-board`, `npu_admitted_models.h`, the NPU board cmake and its two checks, after confirming that no evidence record needs to be re-run from the board image (the runs in `docs/evidence/npu-board.jsonl` stay as records). Open points I have not resolved: `apps/npu-convolution` and `tools/check-a733-npu-supervised.py` and `check-a733-accelerators-supervised.py` read `tools/npu-models.json`, a separate list, so they depend on the older catalogue tooling and not on the OS one; they need their own look. `apps/npu-finite` also reads it. Retirement is a separate series after the OS catalogue is out, and I will ask before deleting anything in that group.

### `A733_A76_ADMITTED`, `SUNSTONE_A733_OS_CPU_CLOCK`, `SUNSTONE_A733_OS_PERF`, `SUNSTONE_A733_OS_PERF_BOOT`

Implemented (series 2). The four options are removed: every OS image links the CPU clock owner, the performance-mode service and the A76 placement, and a session grants them at run time ([one-os-image-cpu.md](one-os-image-cpu.md)). The inventory below records what each option compiled in.

- **Compiles in or out:**
  - `A733_A76_ADMITTED`: `apps/os/cpu.c` and the CPU clock driver in read-only form (`os_cpu_admit`: CPU-B on its locked PLL at 1014 MHz, else the thermal start refuses); PLL page mappings in `thermal.c`; core 6 and 7 placement constants in `a733_smp_placement.h` (2 and 3 without); `grant.main_core` in `application.c`. It does not change the FreeRTOS port, the scheduler (the default affinity is core 0 for an OS service and the A55 mask for an application's task in every build), the GIC, the MMU tables or core bring-up; cores 6 and 7 are released by the boot loop in every image.
  - `CPU_CLOCK`: the 96-byte grant record in the session, the owner state machine (`os_cpu_clock_step`) in the thermal task, USB0 operation 7, `ss_clock_*` and `ss_activity_*`. This is the code that writes DCDC3, DCDC5 and the CPU PLLs.
  - `PERF`: `perf.c`, `a733_perf_mode.c`, GPU and NPU hooks, USB0 operation 8, and the speed-bin admission. `PERF_BOOT` sets `OS_PERF_BOOT_MODE` (1 high, 2 low), which also changes the GPU start rate and the NPU boot profile.
- **Why options:** `cpu-a76-dvfs.md`: "Both options are off by default. Without the second option no image writes a CPU clock register or a CPU rail voltage." `cpu-clock.md`: a grant must record the user's approval for that change. Commit af049839 for A76 placement; d3a44665 for the grant; 580e6e8b for performance modes (whose design records "loadable bytes equal to the base" for default images, a size argument that no longer holds under one image).
- **Hardware first touched and protection:** the first rail and PLL writes happen in `a733_cpu_clock_request`, called from the thermal task. Protected today by the compile flag and by the grant record (magic, version, size, epoch and generation equal to the session's, 1 to 64 changes, cluster maxima in the table, nonzero approval hash). A grant with `clusters == 0` already means "inspect only", so the record check is partly run time.
- **Run-time form:** granted when the session carries the CPU grant extent, and the board description lists the cluster. Without a grant the thermal task does the read-only inspection that `clusters == 0` gives today and nothing else. `PERF` is granted by the grant extent's `perf` field with its boot mode (`high` or `low`). The speed bin is read from the SID word 0x0300624c as today.
- **Defect to fix in this series:** an application placed on an A76 core must be refused when the board description or the grant does not allow it.
- **Gap, found while reading:** `docs/designs/cpu-a76-dvfs.md` says the approval and B1 record tools are not implemented in `apps/os/prepare.py`, while `os-image-history.md` says preparation writes them. I found no `cpu_clock_approval` code in `apps/` or `tools/`. The series design says whether the approval record exists and, if not, what replaces it, and goes to the design panel (it changes how the DCDC3, DCDC5 and CPU PLL writes are granted) before any code.
- **EL3 against EL1:** no code today checks the grant at EL3. `os_session_valid` runs there and calls `a733_cpu_clock_grant_load`, so the check happens at EL3 admission; the register writes happen at EL1. The design keeps that split.

## Mutual exclusions

Today's rules, and what each becomes at admission:

| Rule | Kind | Run-time form |
| --- | --- | --- |
| DMA and AUDIO | one DMA0 owner and INTID 143 | the I2S stream's pool serves both: the RAM-copy channels are jobs after the stream's on the one worker and handler; admission requires the two records to name the same owner and platform and disjoint channels |
| Radio or bluetooth device | one AIC8800 owner, the radio owner | either device grants the radio owner (`OS_GRANT_RADIO`, the radio workload); the Wi-Fi station runs only with the radio device, so a Bluetooth-only session's radio profile stops at the firmware stage. The refusals below that name the radio apply to the Bluetooth controller too; those that name the station do not |
| Resident with CPU grant and audio or radio | policy: "recorded-card session profile" | admission refuses it until a measurement lifts it |
| NPU with audio or Wi-Fi station | policy: "recorded recognition" | admission refuses it until a measurement lifts it; the Bluetooth controller alone was measured and is admitted |
| CPU return with resident, audio, radio, USB classes | return path not qualified | admission refuses it |
| NPU with GPU or DMA in a returning session | retirement not qualified | admitted: the threaded host cases of checks/accelerator-shared-owner.py (8 and 9 for the GPU, 10 for the DMA0 owner) run the retirements together |

"Radio" in these rows is the radio owner, so it covers the Bluetooth controller as well as the Wi-Fi station. "Wi-Fi station" is `OS_GRANT_STATION`, which the radio device grants and the Bluetooth device alone does not. The headset rows (AUDIO and HEADSET, one recognizer source; Bluetooth and headset, both on UART1; the headset in the NPU, resident CPU, USB JPEG, returning and supervised GPU rows) went with the headset library on 2026-12-13: the headset device is refused in every session.

The refusals are one table in the admission code, each row with its reason. A refusal that is a convenience becomes a candidate for removal once checks cover the combination; this design does not remove them.

**The two NPU rows.** "The NPU with the radio" and "the NPU with I2S capture" conflict with the robotics target, where a robot runs models on the NPU while it talks over Wi-Fi and listens. They stay for now.

- *Original reason.* The rows are the build's refusal of 24 October ("The NPU OS profile requires recorded recognition and a supported GPU/CPU composition"), added with the first NPU profile (commits 70403fba and d7112328, "work in progress"). The profile was qualified with recorded input only, and the build refused everything it had not been run with. I found no recorded hardware conflict, failure or shared-resource analysis behind either row; they were a scope limit of the first profile.
- *What the two compositions share.* DRAM bandwidth (NPU graphs and Wi-Fi DMA or I2S DMA), the thermal gate (the NPU's ALLOW and STOP come from the one thermal owner), the supervisor's windows (radio and network 1 s, audio 1 s, NPU 5 s), the interrupt cores, and the DMA0 channel of I2S. They share no rail: the NPU is PCK600 domain 4 and the PLL_NPU clock, the radio module is BLDO5 behind SDC1, and I2S is PB5, PB6 and PB8.
- *The measurement that lifts the NPU and radio row.* On the board at the approved top clocks, run an NPU graph stream and a Wi-Fi TCP exchange together for the length of a recognition session (at least 10 minutes) against the same two alone. Pass when (a) no supervisor window is missed and the worst radio poll and network step latency with the NPU running are within 10 percent of the radio alone at the 99.9th percentile, (b) the NPU's job latency distribution (p50, p99, maximum) with the radio running is within 5 percent of the NPU alone, (c) the thermal level never reaches STOP from the added load, and (d) the TCP exchange loses no data. The record is an evidence record with the prediction written first.
- *The measurement that lifts the NPU and I2S row.* The same, with a capture loop in place of the Wi-Fi exchange: pass when the I2S ring (4,096-byte periods, 64 entries) records no overrun and no late period over at least 10 minutes with the NPU saturating DRAM, the worst DMA0 service latency is within 10 percent of the capture alone, and (b) and (c) above hold.
- *What a pass changes.* The row is removed from `refused_compositions`, with the evidence record named in the commit, and the `all` image is then the configuration under test.
- *The Bluetooth measurement (2026-12-13).* The robot's first composition is mimus's: models on the NPU while the Bluetooth controller carries a hands-free (HFP) voice stream, Wi-Fi off. That narrower composition was measured on its own from FEL (returning lifetime), and the NPU row was narrowed from the radio owner to the Wi-Fi station; the station beside the NPU is not measured yet. The resident CPU row still refuses the radio owner: the resident card boot of the composition (1797207788747197845-abb568fa) failed at the Bluetooth controller's start, before any load, because boot0's console UART0 was still open. In practice a resident NPU session still meets the resident row, because the NPU record requires the CPU clock grant. `apps/compose-measure` runs shufflenet jobs back to back on the NPU and serves the HFP gateway from the same task between 250 us job polls, at the raised CPU clocks of the session grant, with repeated voice-recognition activations of 6 s each, for 600 s. Back-to-back jobs load the NPU and DRAM more than mimus does, which runs one recognition at a time. Runs on port 3-3, returning lifetime (`docs/evidence/one-os-image.jsonl`): (a) the NPU and raised clocks alone, twice (1797198404622135378-4211f553, 1797199087375170148-93d38bdc); (b) the HFP stream alone (1797205441004132672-e3febf52); (c) both together (1797206565152816682-e84cf507).
  - *Threshold, written before (c).* NPU p50, p99 and maximum within the spread of the two (a) runs, which is one histogram bin (about 0.01 ms), because the two runs agreed to the bin; HFP loss counts within n ± 3√(n+1) of (b)'s counts scaled to (c)'s frames, the Poisson band of the baseline, with 0 dropped and 0 outages; no supervisor window missed; thermal level as in (a) within one 1 s sample, never STOP.
  - *Result.* (a): p50 3.780 ms, p99 3.788 ms, max 4.806 ms in both. (c): p50 3.780 ms, p99 3.788 ms, max 4.794 ms, 159,657 jobs, 0 mismatches; p99.9 rose from 3.788 to 3.844 ms, the late timing of a job that completes while the task serves HFP. HFP in (b) and (c): 91 segments, 60,440 and 60,514 wideband frames, 7 and 6 controller loss indications, 0 lost, 0 dropped, 0 outages, every tone check passing. No supervisor window missed; NORMAL for all 601 samples in every run, peak 51.2 C in (a) and 50.7 C in (c).

## Size

Existing builds from the wifi-stages gate (`~/.cache/sunstoneos/build/gate-os-*-wifi-stages-1103-3798495c50`), `.text` + `.rodata` / `.data` / `.bss` in bytes:

| Image | text + rodata | data | bss |
| --- | --- | --- | --- |
| sup | 634,308 | 2,680 | 1,759,168 |
| res | 635,820 | 2,680 | 1,759,168 |
| resaud | 713,260 | 2,680 | 1,879,232 |
| resradio-headset | 789,724 | 2,680 | 2,668,608 |
| headset | 787,436 | 2,680 | 2,700,096 |
| npu | 742,788 | 5,000 | 1,866,944 |
| cpu-clock | 651,076 | 2,680 | 1,793,920 |

The all-in link (`all` in `VARIANTS` until series 4, whose `sup` links the NPU and so replaces it): audio, radio, NPU with the queue, A76 admission, CPU clock grants and performance modes in one supervised image, with no application. Measured with `aarch64-none-elf-size` and the linker symbols:

| Image | text + rodata | data | bss | RAM end |
| --- | --- | --- | --- | --- |
| `sup` | 635,284 | 2,680 | 1,759,872 | 0x416af000 |
| `all` | 867,100 | 7,944 | 2,038,912 | 0x416f4000 |
| `headset` (separate, for comparison) | 788,476 | 2,680 | 2,700,800 | 0x41795000 |

The symbol-union estimate in the first version of this document (0.96 MB) was high; the link is 0.87 MB.

The headset library, measured on the service series with `aarch64-none-elf-size`: the supervised image with no application against the same image with the `headset-fixture` application, and the sum of the library's objects:

| Build | text + rodata | data | bss | heap end |
| --- | --- | --- | --- | --- |
| `sup` at the service series | 764,028 | 2,752 | 7,144,944 | 0x414b7d80 |
| `headset` (`sup` with `headset-fixture`) | 954,196 | 2,808 | 8,422,896 | 0x415ef500 |
| difference | +190,168 | +56 | +1,277,952 | +0x137780 |
| library objects | 201,421 | 8 | 948,008 | |

The library's objects include sections that the link discards. Most of the `.bss` difference beyond the library is the fixture's capture buffer: 160,000 mono 16-bit frames, rounded up to 4,096-byte pages, plus a 64-byte header (323,648 bytes). Both now come from the ledger at admission: the headset fixture image's `.bss` fell from 3,210,688 bytes at bringup 27703d63 to 1,905,296, and what the headset keeps in the image is the 832-byte profile, which EL3 copies before any ledger exists, and a few words and pointers.

Fit:

- **Code and read-only data:** the `CODE` region is 2 MiB, shared with the application. The all-in OS takes 0.83 MiB and leaves 1.17 MiB. The headset library with mSBC, when an image linked it, added 0.18 MiB (measured above; the library is retired).
- **Data, bss, heap and device pool:** `RAM` is 10 MiB (0x41200000 to 0x41c00000). The all-in image ends at 0x416f4000, 5.0 MiB in. The retired headset library added 0.90 MiB of `.bss`; the headset fixture image ended its heap at 0x415ef500.
- **Fixed regions untouched:** the NPU pool, the monitor interval and the uncached block keep their addresses. The pool is sized by the umem branch.
- **If something does not fit,** the first candidate is the audio ring, which the "no artificial caps" section moves to allocation at the grant, and then object libraries that an application links, like `sunstone-a733-os-sd`.

## Real-time cost

A disabled service costs one load at start and its code size. Nothing polls. Granted services are created exactly as they are today; their tasks, interrupts and windows are unchanged. The supervisor's `required` mask is computed once. Service ids are fixed, so `board_service_progress` indexes the same arrays.

## Implementation order

One option family per commit series. Each series lands on its own, passes its checks and removes its variants from `VARIANTS` before the next is built on it:

1. **Foundation (done).** The granted set (`struct os_session` holds every record and `granted`; the wire form carries a record only for a granted service and the thermal record's size follows the records present), the fixed service ids, the refusal table (`apps/os/grants.c`), the start-entry guards of the NPU, I2S and radio, the EL3 identity hook reading the radio profile and chip ID only for workload 1, the `all` variant and the ungranted-service checks. No option removed yet; the options now decide only which code is linked.
2. **CPU family** (`A76_ADMITTED`, `CPU_CLOCK`, `PERF`): implemented. It removes `cpu-clock`, `perf` and `perf-npu-low`. See [its design](one-os-image-cpu.md).
3. **Services** (`AUDIO`, `RADIO`, `HEADSET`, `MSBC`): implemented. It removes `resaud`, `resradio`, `resradioaud`, `radio-headset` and `resradio-headset`; `headset` and `resheadset` build the headset fixture application. The radio has its device bit, the I2S gate is an admission check (device bit and record together), and the headset and mSBC are the object library that the application links.
4. **NPU** (`NPU`, `NPU_QUEUE`, `NPU_OBSERVE`, the catalogue): implemented. It removes `npu`, `npu-queue` and `all`; `sup` links the NPU service, the ring and the observer.
5. **Lifetime** (`RESIDENT`, then `CPU_RETURN`): implemented. `RESIDENT` removed `res` and `resheadset`; `CPU_RETURN` became the returning lifetime with its own magic, and the returning images are the OS image with an application. The EL3 diffs (`boot.c`, `continue.S`, admission) are reviewed before any board run. After landing, one supervised and one returning run each predict their stop record from the latest record of that lifetime; the resident run stays deferred.

After the series the gate builds one OS image (`sup` becomes `os`). The images that stay are separate programs, not OS variants:

- `stage2`: the stage-2 loader, a separate 32 KB boot program.
- `storage-read`, `storage-read-p1`: raw storage probes (no OS).
- `ret-gpu`, `ret-latency`, `ret-npu-load`, `ret-radio-scan`: the OS image plus an application, launched in the returning lifetime. `ret-gpu` adds the GPU service and `ret-radio-scan` the scanning radio, which are build options.
- The probe and diagnostic images built by `cmake/a733-*.cmake` (standalone boot, memtest, SMP observe, hw-facts and similar) stay as probe programs under the [probe contract](../board-probe-contract.md), because each is a raw program with its own interrupt table and cannot share the OS's.

Options outside the 16 variants (`GPU`, `DMA`, `USB_CLASSES`, `USB_JPEG`, `SD_WRITE`, `GPU_RECOVERY_TEST`) follow the same mechanism. `GPU`, `DMA`, `USB_CLASSES` and `SD_WRITE` are removed (2026-12-13): every image links the GPU queue, the RAM-copy service, the USB input, serial and camera services and the SD0 owner's write path, and the session's gpu device, USB class device bits and card-write device grant them in every lifetime. The RAM-copy service needs no session term: the OS owns DMA0 from startup and runs it in every session (`apps/os/dma-open.c`).

## Risks

- The session layout change touches the EL3 admission code and the host tools that build sessions (`apps/os/host.py`, `tools/gate_session.py`, `tools/host_admission.py`). Every session format change has to be checked against the stage-2 loader's rules (the encoded length and every extent must fit the staging range).
- Lifetime selection from the contract magic puts a branch in EL3 code that arms or leaves the watchdog, and the returning lifetime adds lifetime branches to the EL3 stop handler and fatal vector. The trace-equality check of the returning lifetime (`checks/el3-stop-trace.py`) guards the supervised and resident stop paths.
- Two other streams change files this work touches: `work/gate-streamline-1103` (`checks/gate-inputs.json`, `tools/land.py`) and `work/timing-checks-1103` (QEMU checks). I merge `main` before each series.
