# A second trusted GPU application

This vector-add application joins the owner application's GPU context. Its
immutable manifest and entry run as a separate admitted task with a GPU-only
grant. The owner explicitly links `GPU_QUEUE_PEER_COMPOSITION` to consent to the
shared program and its GPU memory. Admission consumes one of the owner's granted
worker cores and checks that both manifests describe the same regions, which
here are none.

The peer runs in the owner's address space and finds the owner's two GPU
allocations in the leases that `gpu_queue_context_join` returns. It reads and
writes at byte offset 1024 in them. Its
job has sequence one and verifies all 65 sums before publishing completion.
The primary lifecycle application uses the beginning of those allocations and
waits for the peer before closing the device. Each task owns its submission
slot and completion queue. Global create, open, close, recovery and session
completion belong to the owner.

The applications are trusted and share the program and GPU address space.
Independent write ranges prevent a data race in this composition. The fixed
peer manifest repeats the primary's regions, which are none; admission refuses a
different declaration.

This is an implementation and software-test consumer. GPU execution, concurrent
completion and fault recovery need physical qualification on the A733 board.
