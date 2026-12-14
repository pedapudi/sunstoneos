# A second trusted GPU application

This vector-add application joins the owner application's GPU context. Its
entry runs as a separate task in the owner's address space. The owner
explicitly links `GPU_QUEUE_PEER_COMPOSITION` to consent to the shared program
and its GPU memory. Admission places the peer on the owner's first worker core,
so the owner's main task needs a fixed core (`ss_main_task`).

The peer runs in the owner's address space and finds the owner's two GPU
allocations in the leases that `gpu_queue_context_join` returns. It reads and
writes at byte offset 1024 in them. Its
job has sequence one and verifies all 65 sums before publishing completion.
The primary lifecycle application uses the beginning of those allocations and
waits for the peer before closing the device. Each task owns its submission
slot and completion queue. Global create, open, close, recovery and the
application's finish belong to the owner.

The applications are trusted and share the program and GPU address space.
Independent write ranges prevent a data race in this composition.

This is an implementation and software-test consumer. GPU execution, concurrent
completion and fault recovery need physical qualification on the A733 board.
