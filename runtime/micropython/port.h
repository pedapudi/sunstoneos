#ifndef SUNSTONE_PYTHON_PORT_H
#define SUNSTONE_PYTHON_PORT_H
#include "sunstone_file_request.h"
struct ss_python_io {
    const struct os_file_system *fs;
    const char *cwd;
    int (*input)(void);             /* byte, or -1 for EOF */
    size_t (*output)(const char *, size_t);
    unsigned (*poll)(unsigned);
    bool (*interrupt)(int ch);      /* consume a pending INT signal or input control byte */
    bool (*cancelled)(void);
    uint64_t (*now_us)(void);
    void (*wait)(uint64_t absolute_us);
};
extern const struct ss_python_io *ss_python_io;
int ss_python_run(const struct ss_python_io *, void *heap, size_t bytes,
                  void *stack_top, size_t stack_bytes, const char *script, bool raw);
void ss_python_close_files(void);
void ss_python_poll(void);
void ss_python_io_events(void);
#endif
