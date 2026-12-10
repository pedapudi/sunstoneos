#include "port.h"
#include "py/cstack.h"
#include "py/gc.h"
#include "py/mphal.h"
#include "py/runtime.h"
#include "py/stream.h"
#include "shared/runtime/gchelper.h"
#include "shared/runtime/interrupt_char.h"
#include "shared/runtime/pyexec.h"
#include <setjmp.h>
#include <string.h>
#include "shared/readline/readline.h"

const struct ss_python_io *ss_python_io;
static jmp_buf disconnect;
static int end_status;
static bool live;

void ss_python_io_events(void)
{
    ss_python_poll();
    if (mp_interrupt_char >= 0) mp_handle_pending(true);
}

void gc_collect(void)
{
    gc_collect_start();
    gc_helper_collect_regs_and_stack();
    gc_collect_end();
}

void ss_python_poll(void)
{
    if (ss_python_io->cancelled()) {
        end_status = 130;
        longjmp(disconnect, 1);
    }
    if (mp_interrupt_char >= 0 && ss_python_io->interrupt(mp_interrupt_char))
        mp_sched_keyboard_interrupt();
}

int mp_hal_stdin_rx_chr(void)
{
    ss_python_poll();
    int c = ss_python_io->input();
    if (c < 0) {
        end_status = 0;
        longjmp(disconnect, 1);
    }
    return c;
}

mp_uint_t mp_hal_stdout_tx_strn(const char *s, size_t n)
{
    size_t sent = 0;
    while (sent < n) {
        ss_python_poll();
        size_t put = ss_python_io->output(s + sent, n - sent);
        if (!put) ss_python_io->wait(UINT64_MAX);
        sent += put;
    }
    return n;
}

uintptr_t mp_hal_stdio_poll(uintptr_t flags) { return ss_python_io->poll(flags); }
mp_uint_t mp_hal_ticks_ms(void) { return ss_python_io->now_us() / 1000; }
mp_uint_t mp_hal_ticks_us(void) { return ss_python_io->now_us(); }
mp_uint_t mp_hal_ticks_cpu(void) { return mp_hal_ticks_us(); }

static void delay(uint64_t us)
{
    uint64_t now = ss_python_io->now_us();
    uint64_t until = us > UINT64_MAX - now ? UINT64_MAX : now + us;
    while (now < until) {
        ss_python_poll();
        mp_handle_pending(true);
        ss_python_io->wait(until);
        now = ss_python_io->now_us();
    }
}
void mp_hal_delay_ms(mp_uint_t ms) { delay(ms > UINT64_MAX / 1000 ? UINT64_MAX : ms * 1000); }
void mp_hal_delay_us(mp_uint_t us) { delay(us); }

void nlr_jump_fail(void *unused)
{
    (void)unused;
    end_status = 1;
    longjmp(disconnect, 1);
}

int ss_python_run(const struct ss_python_io *io, void *heap, size_t bytes,
                  void *stack_top, size_t stack_bytes, const char *script, bool raw)
{
    if (bytes < MICROPY_BYTES_PER_GC_BLOCK * 2 || stack_bytes <= MICROPY_STACK_CHECK_MARGIN) return 1;
    ss_python_io = io;
    live = false;
    end_status = 0;
    pyexec_mode_kind = raw ? PYEXEC_MODE_RAW_REPL : PYEXEC_MODE_FRIENDLY_REPL;
    if (setjmp(disconnect) == 0) {
        for (;;) {
            memset(&mp_state_ctx,0,sizeof mp_state_ctx);
            mp_cstack_init_with_top(stack_top, stack_bytes);
            gc_init(heap, (char *)heap + bytes);
            mp_init();
            readline_init0();
            live = true;
            mp_hal_set_interrupt_char(-1);
            if (script) {
                end_status = pyexec_file(script) & 255;
                break;
            }
            int rc;
            do {
                rc = pyexec_mode_kind == PYEXEC_MODE_RAW_REPL ? pyexec_raw_repl() : pyexec_friendly_repl();
            } while (!rc);
            if (rc != PYEXEC_FORCED_EXIT || pyexec_mode_kind != PYEXEC_MODE_RAW_REPL) {
                end_status = rc & 255;
                break;
            }
            ss_python_close_files();
            mp_deinit();
            live = false;
            mp_hal_stdout_tx_strn("MPY: soft reboot\r\n", 18);
        }
    }
    ss_python_close_files();
    if (live) {
        /* Disconnect can unwind directly from the bytecode VM. */
        MP_STATE_THREAD(nlr_top) = NULL;
        mp_deinit();
    }
    ss_python_io = NULL;
    return end_status;
}
