# Independent raw GPU contexts

The application opens a primary context, then attaches a secondary context.
Both use the existing 65-element [vector-add program](../queue-add/README.md).
Each starts its own firmware fence sequence at 1. A primary job retains its
output until collection, so a secondary submission to the same range returns
`GPU_QUEUE_BUSY`. The secondary submits to a separate range. The application
collects that fence first and checks every sum from both jobs.

The application destroys the secondary and creates a replacement. The retired
handle returns `GPU_QUEUE_REFUSED`, and the replacement completes a third job.
The application destroys the replacement and closes the primary. The GPU return
receipt must count three jobs. The result includes the three context generations,
checksums and times from kick to completion.

Select `SUNSTONE_APPLICATION=gpu-contexts` and `SUNSTONE_A733_OS_GPU=ON`. The
session grants the GPU, uses `host.py` to decode the result and reserves 56 result
bytes. It has no input files. The nine waits each have a one-second bound. Allow
12 seconds for the application, including input preparation and output checks,
plus the standard five-second return reserve.
