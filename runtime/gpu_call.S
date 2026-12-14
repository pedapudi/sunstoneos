/* The exception handler selects only these fixed continuations. C executes
 * on SP_EL0 after ERET to EL1t, with ordinary task IRQ/preemption support.
 * A task that already runs at EL1t (every task of an OS image: the application
 * and the OS are one trust domain, docs/designs/app-abi.md) calls the
 * dispatcher directly, where the gateway would only refuse it: TPIDRRO_EL0
 * bit 56, which the port sets from the task's SPSR and an EL0 task can read,
 * says which. */
.text
.balign 4
.global pvr_gpu_call
.type pvr_gpu_call, %function
pvr_gpu_call:
    mrs x16, tpidrro_el0
    tbz x16, #56, 1f
    b pvr_gpu_call_dispatch
1:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    svc #124
.global pvr_gpu_call_enter_site
.hidden pvr_gpu_call_enter_site
pvr_gpu_call_enter_site:
    b pvr_gpu_call_user_resume
.global pvr_gpu_call_kernel
.hidden pvr_gpu_call_kernel
pvr_gpu_call_kernel:
    bl pvr_gpu_call_dispatch
    svc #125
.global pvr_gpu_call_exit_site
.hidden pvr_gpu_call_exit_site
pvr_gpu_call_exit_site:
    /* A refused exit must never return through caller-controlled LR at EL1. */
    brk #125
.global pvr_gpu_call_user_resume
.hidden pvr_gpu_call_user_resume
pvr_gpu_call_user_resume:
    ldp x29, x30, [sp], #16
    ret
.size pvr_gpu_call, .-pvr_gpu_call

/* Port users without a GPU dispatcher retain a bounded refusal. */
.weak pvr_gpu_call_dispatch
.type pvr_gpu_call_dispatch, %function
pvr_gpu_call_dispatch:
    mov w0, #-1
    ret
.size pvr_gpu_call_dispatch, .-pvr_gpu_call_dispatch
