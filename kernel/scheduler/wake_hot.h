/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SS_SCHEDULER_WAKE_HOT_H
#define SS_SCHEDULER_WAKE_HOT_H
/* Place hot scheduler wake-path functions contiguously in .text.wake and split
 * cold slow paths out of line so the wake path spans as few instruction cache
 * lines as possible. Host unit tests keep ordinary sections. */
#if defined(__aarch64__) && !defined(SS_WAKE_NO_SECTIONS)
#define SS_WAKE_HOT __attribute__((section(".text.wake")))
#define SS_WAKE_COLD __attribute__((noinline, cold))
#else
#define SS_WAKE_HOT
#define SS_WAKE_COLD __attribute__((noinline))
#endif
#endif
