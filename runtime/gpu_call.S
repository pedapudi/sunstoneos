/* Bounded GPU work in the calling task (include/pvr_gpu_call.h). Every task of
 * an OS image runs at EL1t: the application and the OS are one trust domain
 * (docs/designs/app-abi.md), so the call is a plain call of the dispatcher. */
.text
.balign 4
.global pvr_gpu_call
.type pvr_gpu_call, %function
pvr_gpu_call:
    b pvr_gpu_call_dispatch
.size pvr_gpu_call, .-pvr_gpu_call

/* An image without a GPU dispatcher refuses every call. */
.weak pvr_gpu_call_dispatch
.type pvr_gpu_call_dispatch, %function
pvr_gpu_call_dispatch:
    mov w0, #-1
    ret
.size pvr_gpu_call_dispatch, .-pvr_gpu_call_dispatch
