/* Modeled UHS-I card and controller additions on top of the accepted card
 * model (struct model, read32 and write32 from checks/sunxi-mmc.c): S18A,
 * CMD11 with DAT low and switch-done, CMD6 function group 1 and CMD19 tuning
 * blocks that pass only inside configured sample-delay windows. */
#ifndef SUNSTONE_CHECK_MMC_UHS_CARD_H
#define SUNSTONE_CHECK_MMC_UHS_CARD_H
#include <stdlib.h>
#include "sunxi_smhc.h"
#define VSW (1u << 28)
#define VSD (1u << 10)
#define S18R (1u << 24)
static const uint8_t pattern[64] = {
    0xff, 0x0f, 0xff, 0x00, 0xff, 0xcc, 0xc3, 0xcc, 0xc3, 0x3c, 0xcc, 0xff, 0xfe, 0xff, 0xfe, 0xef,
    0xff, 0xdf, 0xff, 0xdd, 0xff, 0xfb, 0xff, 0xfb, 0xbf, 0xff, 0x7f, 0xff, 0x77, 0xf7, 0xbd, 0xef,
    0xff, 0xf0, 0xff, 0xf0, 0x0f, 0xfc, 0xcc, 0x3c, 0xcc, 0x33, 0xcc, 0xcf, 0xff, 0xef, 0xff, 0xee,
    0xff, 0xfd, 0xff, 0xfd, 0xdf, 0xff, 0xbf, 0xff, 0xbb, 0xff, 0xf7, 0xff, 0xf7, 0x7f, 0x7b, 0xde };
/* Card switch phases: 0 3.3 V, 1 CMD11 answered (DAT low), 2 clock stopped,
 * 3 clock restarted at 1.8 V (DAT high), 4 failed restart (DAT stays low). */
struct uhs {
    struct model base;
    uint8_t scr[8], sw[64], data[64];
    unsigned caps, s18a, phase, bank, bank_polls, queries, sets, polls, module_calls, divisor;
    unsigned width, sdr, sdr104, sdr104_busy, set_refuses, cmd11_timeout, no_dat_low, no_dat_high;
    unsigned pending_done, no_cc, no_vsd, set_fails, bad_caps, fatal_delay, cmd19, cmd11, cmd6_uhs, cmd6_hs;
    unsigned win200_start, win200_width, switches200;
    unsigned window[2][2], s18r_seen, cmd11_before_cmd2, cid_seen, dat0_masked;
    unsigned restart_reads, restart_stuck, restart_gap, cmd0_at_18, read_fail, read_fail_fast, read_fail_always, sdr50, set_refuses50, nohs, win50_start, win50_width, tune_kinds, stuck, stuck_always, dat0_busy, prog_busy, unfixable, card_err_next, hang_always;
    /* Fuzz injection (see fuzz in sunxi-mmc-uhs.c): one fault, armed by the driver before attempt inj_nth of delay inj_delay, of kind inj_mode with
     * the bit mask inj_bits. Write-side kinds (interrupt bits, R1 bits, no completion, stuck command) apply to the next CMD19; read-side kinds
     * (one read of the controller control register; the status register until the controller is reset). */
    unsigned inj_on, inj_mode, inj_bits, inj_delay, inj_nth, inj_fired, inj_armed, sweep_ready;
    /* A marginal delay (when marginal is set): inside its window, but only the first CMD19 ever sent at marginal_delay matches. */
    unsigned marginal, marginal_delay, marginal_seen;
    uint64_t answered, gated, restarted, clock_started, done_delay;
};
static unsigned passes(struct uhs *u, unsigned d)
{
    if (u->divisor == 1) return d >= u->win200_start && d < u->win200_start + u->win200_width;
    if (u->sdr == 2 && u->win50_width) return d >= u->win50_start && d < u->win50_start + u->win50_width;
    for (unsigned i = 0; i < 2; ++i)
        if (u->window[i][1] && d >= u->window[i][0] && d < u->window[i][0] + u->window[i][1]) return 1;
    return 0;
}
static int uhs_read(void *v, uint32_t off, uint32_t *out)
{
    struct uhs *u = v; struct model *m = &u->base;
    /* Completion advances with elapsed time, independently of which register
     * software reads. START can require several reads to clear. */
    if (u->phase == 3 && u->pending_done && m->now-u->clock_started >= (u->done_delay ? u->done_delay : 1000)) {
        u->pending_done = 0; m->reg[0x38/4] |= (u->no_vsd ? 0 : VSD) | (u->no_cc ? 0 : 4);
    }
    if (off == 0x18 && u->clock_started && (u->restart_reads || u->restart_stuck)) {
        if (u->restart_reads) --u->restart_reads;
        *out = 1u << 31; return 1;
    }
    if (off == 0x200 && m->data_command && ((m->data_command & 63) == 51 || (m->data_command & 63) == 6 ||
                                            (m->data_command & 63) == 19)) {
        assert(++m->fifo_this_poll <= SUNXI_MMC_FIFO_WORDS && m->fifo_pos < m->fifo_total);
        unsigned c = m->data_command & 63; const uint8_t *src = c == 51 ? u->scr : c == 6 ? u->sw : u->data;
        *out = 0;
        for (unsigned b = 0; b < 4; ++b) *out |= (uint32_t)src[m->fifo_pos++] << (8 * b);
        return 1;
    }
    int r = read32(m, off, out);
    if (u->inj_armed && u->inj_mode == 4 && off == 0 && !(*out & 7u)) { *out ^= u->inj_bits; u->inj_armed = 0; }   /* the first read of the control register after its resets are done */
    if (u->inj_armed && u->inj_mode == 5 && off == 0x3c) *out ^= u->inj_bits;
    if (off == 0x3c) {
        unsigned low = u->phase == 1 || u->phase == 2 || u->phase == 4;
        if (!low || (u->phase == 1 && u->no_dat_low)) *out |= SUNXI_SMHC_STATUS_DAT3;
        if (low && !(u->phase == 1 && u->no_dat_low)) *out |= 1u << 9; /* DAT0 held low. */
    }
    return r;
}
static inline int uhs_read_fifo(void *v, uint32_t *w, unsigned n)
{for (unsigned i = 0; i < n; ++i) if (uhs_read(v, 0x200, &w[i]) != 1) return 0; return 1;}
static void reply(struct model *m, unsigned cmd, uint32_t value, uint32_t arg)
{
    if (cmd != 19) { assert(m->command_count < 64); m->commands[m->command_count] = cmd; m->args[m->command_count++] = arg; }
    m->reg[0x18/4] = value & ~(1u << 31); m->reg[0x38/4] = 4; m->reg[0x20/4] = 0x900;
    m->data_command = 0; m->fifo_total = m->fifo_pos = 0;
}
static int uhs_write(void *v, uint32_t off, uint32_t value)
{
    struct uhs *u = v; struct model *m = &u->base;
    if (off == 4 && (value & (1u << 31))) u->dat0_masked = 1;
    if (off == 0 && (value & 1) && u->inj_mode >= 4) u->inj_armed = 0;   /* a soft reset ends a read-side fault */
    if (off == 0 && u->stuck && (value & 7) && !u->unfixable) { u->stuck = 0; u->card_err_next = 1; m->reg[0x18/4] &= ~(1u << 31); }     /* a controller reset ends a stuck command */
    if (off != 0x18) return write32(m, off, value);
    unsigned cmd = value & 63, arg = m->reg[0x1c/4];
    if ((value & (1u << 21)) && u->sdr >= 2) u->sweep_ready = 1;
    if (value & (1u << 21)) {
        if (value & VSW) {
            assert(u->phase == 1 || u->phase == 2);
            assert(m->reg[4/4] & (1u << 31)); /* DAT0 is masked while the card holds it low. */
            if (u->phase == 1) {
                assert(m->reg[4/4] == (1u << 31) && m->now - u->answered >= 1000); /* Linux waits 1 ms. */
                u->phase = 2; u->gated = m->now;
            }
            else {
                assert(u->bank == 2 && m->reg[4/4] == ((1u << 16) | (1u << 31)));
                assert(m->now - u->restarted >= 10000); /* Clock gated 10 ms after the bank switch. */
                u->clock_started = m->now;
                if (u->no_dat_high) u->phase = 4;
                else { u->phase = 3; u->pending_done = 1; }
            }
            m->reg[0x18/4] = 0; return 1;
        }
        assert(u->phase == 0 || u->phase == 3);
        /* A card that still holds DAT0 low after a failed read: a clock update waits for DAT0 unless the clock control masks it (the vendor masks DAT0 in every
         * clock update for this reason). The wait ends when the update is made with the mask set. */
        if (u->dat0_busy && !(m->reg[4/4] & (1u << 31))) { m->reg[0x18/4] = value; return 1; }
        u->dat0_busy = 0;
        /* A card programming after an aborted write holds DAT0 low until it is reset by CMD0 (specification 4.3: CMD0 terminates programming): a clock update waits for
         * DAT0 unless it is masked, and the mask applies to each update, not once. */
        if (u->prog_busy && !(value & VSW) && (value & (1u << 21)) && !(m->reg[4/4] & (1u << 31))) { m->reg[0x18/4] = value; return 1; }
        if (u->unfixable && u->stuck) { m->reg[0x18/4] = value; return 1; }       /* a controller that stays stuck through reset and update */
        return write32(m, off, value);
    }
    assert(!(value & VSW) || cmd == 11);
    if (cmd == 41) {
        assert(m->app && arg == (0x40300000u | (u->caps & 1 ? S18R : 0)));
        if (arg & S18R) u->s18r_seen = 1;
        reply(m, 41, value, arg); m->app = 0; ++m->ocr_calls;
        m->reg[0x20/4] = 0x00300000u | (m->sector ? 1u << 30 : 0);
        if (m->ocr_calls == 2) {
            m->reg[0x20/4] |= 1u << 31; m->state = 1;
            if ((arg & S18R) && u->s18a) m->reg[0x20/4] |= S18R;
        }
        return 1;
    }
    if (cmd == 11) {
        assert(value & VSW && !arg && m->state == 1 && !u->phase && !u->cid_seen && u->s18a);
        reply(m, 11, value, arg); ++u->cmd11; m->reg[0x20/4] = 0x200;
        if (u->cmd11_timeout) { m->reg[0x38/4] = 1u << 8; return 1; }
        m->reg[0x38/4] = VSD;
        u->phase = 1; u->answered = m->now; return 1;
    }
    if (cmd == 0) { u->prog_busy = 0; u->cid_seen = 0; u->sdr = 0; if (u->base.command_count > 40) u->base.command_count = 0; }   /* the log is bounded; a restart begins with CMD0 */
    if (cmd == 2) { u->cid_seen = 1; if (u->cmd11) u->cmd11_before_cmd2 = 1; assert(u->phase == 0 || u->phase == 3); }
    if (m->selected && (cmd == 55 || cmd == 51 || cmd == 6 || cmd == 19)) {
        reply(m, cmd, value, arg);
        /* A transfer aborted by a controller reset leaves the card reporting COM_CRC_ERROR (bit 23) in the next response, once. */
        if (cmd == 19 && u->card_err_next) { m->reg[0x20/4] |= 1u << 23; u->card_err_next = 0; }
        if (cmd == 55) { assert(arg == 0x12340000); m->app = 1; m->reg[0x20/4] |= 1u << 5; }
        else if (cmd == 51) {
            assert(m->app && !arg && m->reg[0x10/4] == 8); m->app = 0; m->data_command = value; m->fifo_total = 8;
        } else if (cmd == 6 && !(value & (1u << 9))) { assert(m->app && arg == 2); m->app = 0; u->width = 4; }
        else if (cmd == 6) {
            assert(!m->app && u->width == 4 && m->reg[0xc/4] == 1 && m->reg[0x10/4] == 64);
            m->data_command = value; m->fifo_total = 64; memset(u->sw, 0, 64);
            u->sw[13] = (u->nohs ? 1 : 3) | (u->phase == 3 ? (u->sdr104 ? 8 : 0) | (u->sdr50 ? 4 : 0) : 0);   /* functions 2 to 4 are reported only at 1.8 V (specification Table 4-11 text) */ u->sw[29] = u->sdr104_busy ? 8 : 0;
            if ((arg & 0xf) == 3 || (arg & 0xf) == 2) {
                unsigned f = arg & 0xf;
                assert(u->phase == 3 && (arg == (0x00fffff0u | f) || arg == (0x80fffff0u | f))); ++u->cmd6_uhs;
                if (f == 3) u->sw[16] = u->sdr104 && !u->sdr104_busy ? 3 : 0xf;
                else u->sw[16] = u->sdr50 ? 2 : 0xf;
                if (arg >> 31) { if (f == 3 ? u->set_refuses : u->set_refuses50) u->sw[16] = 0xf; else if (u->sw[16] == f) u->sdr = f; }
            } else {
                assert(arg == 0x00fffff1 || arg == 0x80fffff1); ++u->cmd6_hs; u->sw[16] = 1;
                if (arg >> 31) u->sdr = 1;
            }
        } else {
            unsigned d = m->reg[0x144/4] & 63;
            assert(u->sdr >= 2 && u->phase == 3 && !arg && m->reg[0x10/4] == 64 && (m->reg[0x144/4] & 0x80));
            assert(!(m->reg[0x5c/4] & (1u << 31)) && (m->reg[0x100/4] & 0x1fff0001u) == ((64u << 16) | 1u));
            assert(m->reg[8/4] == 0x040000ffu);
            ++u->cmd19; m->data_command = value; m->fifo_total = 64; memcpy(u->data, pattern, 64);
            if (d == u->fatal_delay) m->reg[0x38/4] |= 1u << 18;   /* terminal in a sweep, unlike a sampling error (the vendor driver does not look at it either) */
            else if (!passes(u, d) || (u->marginal && d == u->marginal_delay && u->marginal_seen++)) {
                /* What a wrong sample point does on the board (the vendor kernel counts every one of these as a failed delay): a data CRC error,
                 * a wrong pattern with a clean CRC, no data, a FIFO run error (bit 11), start and end bit errors (bits 13 and 15). The kinds
                 * 3 and 4 were absent from the first model, and the core treated the FIFO run error as terminal. */
                unsigned kind = u->hang_always ? 9 : u->stuck_always ? 5 : u->tune_kinds ? d % u->tune_kinds : d % 3;
                if (kind == 0) m->reg[0x38/4] |= 1u << 7;      /* Data CRC error. */
                else if (kind == 1) u->data[5] ^= 0x10;         /* Wrong pattern, clean CRC. */
                else if (kind == 2) { m->reg[0x38/4] = 1u << 9; m->data_command = 0; m->fifo_total = 0; } /* No data. */
                else if (kind == 3) m->reg[0x38/4] |= 1u << 11; /* FIFO run error. */
                else if (kind == 6) m->reg[0x38/4] |= 1u << 12; /* Hardware locked. */
                else if (kind == 7) m->reg[0x38/4] |= 1u << 10; /* Data starvation. */
                else if (kind == 9) { m->reg[0x38/4] = 0; m->reg[0x18/4] = 0; m->data_command = 0; m->fifo_total = 0; } /* No completion and no error. */
                else if (kind == 5) { m->reg[0x38/4] |= 1u << 9; m->reg[0x18/4] |= 1u << 31; u->stuck = 1; u->dat0_busy = 1; } /* The command never completes: START stays set until the controller is reset. */
                else m->reg[0x38/4] |= (1u << 13) | (1u << 15); /* Start and end bit errors. */
            }
            if (u->inj_armed && u->inj_mode < 4) {
                u->inj_armed = 0;
                if (u->inj_mode == 0) m->reg[0x38/4] |= u->inj_bits;
                else if (u->inj_mode == 1) m->reg[0x20/4] |= u->inj_bits;
                else if (u->inj_mode == 2) { m->reg[0x38/4] = 0; m->reg[0x18/4] = 0; m->data_command = 0; m->fifo_total = 0; }   /* never completes, START clear */
                else { m->reg[0x38/4] |= 1u << 9; m->reg[0x18/4] |= 1u << 31; u->stuck = 1; u->dat0_busy = 1; }                  /* never completes, START set */
            }
        }
        return 1;
    }
    /* A read that fails with a data CRC error: the next read_fail reads, every read while the mode is SDR50 or SDR104, or every read. */
    if ((cmd == 17 || cmd == 18) && (u->read_fail || (u->read_fail_fast && u->sdr >= 2) || u->read_fail_always)) {
        if (u->read_fail) --u->read_fail;
        int r = write32(m, off, value); m->reg[0x38/4] |= 1u << 7; return r;
    }
    return write32(m, off, value);
}
#endif
