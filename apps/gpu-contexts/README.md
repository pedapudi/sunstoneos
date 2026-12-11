# Independent raw GPU contexts

The application opens a primary context, then attaches a secondary context.
Both use the existing 65-element [vector-add program](../queue-add/README.md).
Each starts its own firmware fence sequence at 1. A primary job retains its
output until collection, so a secondary submission to the same range returns
`GPU_QUEUE_BUSY`. The secondary submits to a separate range. The application
collects that fence first and checks every sum from both jobs.

The application destroys the secondary and creates a replacement. The retired
handle returns `GPU_QUEUE_REFUSED`, and the replacement completes a third job.
The application then rewrites both input ranges and submits two jobs through the
primary with one kick. Each job updates the primary's timeline. The application
checks each output and closes both contexts. The return receipt counts five GPU
jobs. The result includes the three context generations, checksums and times
from kick to completion.

Select `SUNSTONE_APPLICATION=gpu-contexts` and `SUNSTONE_A733_OS_GPU=ON`. The
returning session grants the GPU and CPU clocks, uses `host.py` to decode the
result and reserves 72 result bytes. It has no input files. Each blocking queue
call has a one-second bound. Allow 25 seconds for the workload and five seconds
for verified return.

To check publication before the batch completes, set
`SUNSTONE_GPU_CONTEXTS_WRITEBACK_PROGRAM` to the directory containing a raw
`program.h` compiled from [writeback.cl](writeback.cl). The diagnostic compiler
uses Mesa `86c7176d` and selects `PCO_MCU_CACHE_MODE_ST_LAZY_WRITE_BACK` for
its raw DMA store without an access qualifier. The production compiler uses
write-through for that instruction. Use profile 3 with `--session`,
`--queue-program`, `--inline-arguments`, and `--predicated-cf`. The second job
executes a register-only recurrence with the same small data footprint. The
application verifies the first output, requires the second fence to be pending,
then checks the second output after its fence.
