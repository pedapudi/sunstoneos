/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_TASK_CAPACITY_H
#define SUNSTONE_TASK_CAPACITY_H

/* Each linked task-storage declaration contributes its capacity to the OS
 * image. A task waiting to retire still occupies its storage until reaped. */
#ifdef SUNSTONE_IMAGE_TASK_COUNTS
#define SS_LINKED_TASK_COUNT(name, count) \
    __attribute__((used, section("sunstone_task_counts"))) \
    static const unsigned ss_task_count_##name = (count)
#define SS_LINKED_TASKS(name, storage) SS_LINKED_TASK_COUNT(name, sizeof(storage) / sizeof(StaticTask_t))
#else
#define SS_LINKED_TASK_COUNT(name, count)
#define SS_LINKED_TASKS(name, storage)
#endif

#endif
