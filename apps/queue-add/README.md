# Vector addition through the GPU queue

This application adds two 65-element vectors of 32-bit unsigned integers through the SunstoneOS GPU compute queue (`include/gpu_queue.h`). Its init hook places the main task on Cortex-A55 core 2 (`SS_CORE(2)`). The default build runs one job, and defining `QUEUE_ADD_JOBS` selects one to eight serial jobs on one context and program. Each job completes and passes element-by-element verification before the next submission. Input values test unsigned 32-bit wraparound, and the 65-element grid spans three 32-lane workgroups so the third workgroup activates only one lane.

Each job rotates both input vectors by one element. Checking all 65 output words against the rotated reference catches stale output from an earlier job while preserving the constant checksum of 8,840.

## Memory, shader, and inline arguments

The application allocates separate input (520 bytes, CPU read/write and GPU read) and output (260 bytes, CPU read and GPU write) buffers through `ss_memory_acquire`. One context holds one program, two memory leases, and at most one job in flight.

The shader guards indices below 65. Binding 0 supplies the output buffer address, and binding 1 supplies the input buffer address followed by the 4-byte element count. The program uses the inline argument Application Binary Interface (`GPU_QUEUE_ABI_GRID_INLINE`), in which the Pixel Data Sequencer (PDS) loads the 12-byte argument block into unified registers once per task rather than once per lane.

`main.c` includes `program.h`, which stores the compiled PowerVR Unified Shading Cluster instructions and `gpu_queue_program` descriptor generated from `vector_add.cl` (MIT license). [sources.json](sources.json) pins the host Mesa revision, compiler and program hashes, resource metadata, and license. Reproduce `program.h` with the command below and confirm a byte-identical descriptor.

```sh
tools/gpu-program-compile.py compile --profile 3 --queue-program --inline-arguments \
  --source apps/queue-add/vector_add.cl --mesa-src MESA_SRC --mesa-build MESA_BUILD \
  --ninja NINJA --out OUT_DIR
```

## Parking, faults, and result layout

During startup thermal admission, `gpu_queue_submit` may return `GPU_QUEUE_PARKED` without taking ownership of a job. The application yields one scheduler tick per attempt for up to 500 ticks (`WAIT_TICKS`) until accepted or the OS stops. Any other non-OK submission result calls `ss_fail(0x400 | (sequence << 4) | result)`, packing the job index (bits 7:4) and public queue error code (bits 3:0) into the retained fault value.

The published result is 48 little-endian bytes (`struct queue_add_result`).

| Byte offset | Field | Eight-job expected value |
| --- | --- | --- |
| 0 | Completed jobs | 8 |
| 4 | Elements per job | 65 |
| 8 | Last job checksum | 8,840 |
| 12 | Last completion sequence | 8 |
| 16 | Eight `kick_to_done_us` durations | Measured GPU worker kick-to-done microseconds (entries 1 to 7 are 0 in the one-job build) |

`kick_to_done_us` measures from the worker's GPU kick to its observed timeline update. Submit-to-kick delay requires separate coordinator instrumentation.

## Building and verification

Build with `SUNSTONE_A733_OS=ON`, `SUNSTONE_GPU=ON`, `SUNSTONE_APPLICATION=queue-add`, and `-DCMAKE_C_FLAGS=-DQUEUE_ADD_JOBS=8` for the eight-job variant (target `sunstone-a733-os-queue-add`). The application takes no input files, and its first queue call starts the GPU service (an absent GPU refuses context creation).

Run `checks/queue-add.py --build DIR` to compile both the one-job and eight-job variants for host and AArch64 and execute 52 sanitizer-instrumented checks covering lease and argument records, copied output, injected refusals, timeouts, corruption, stale output, completion faults, parked retries across tick wrap, and compile-time rejection of job counts 0 and 9. Run `checks/gpu-queue-program.py --build DIR` to verify descriptor reproduction, metadata validation, and code bounds. These host checks establish application and descriptor behavior. Standalone `queue-add` board runs are not recorded, though the same 65-element inline-argument shader has passed on boards 3-1 and 3-3 in GPU lifecycle and compute-queue runs ([GPU status](../../docs/status/gpu.md)).
