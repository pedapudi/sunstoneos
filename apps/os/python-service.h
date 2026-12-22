#ifndef OS_PYTHON_SERVICE_H
#define OS_PYTHON_SERVICE_H
#include "ssh.h"
struct os_file_system;
extern const struct ssh_command os_python_command;
int os_python_configure(size_t heap_bytes,size_t stack_bytes,size_t ring_bytes,
                        const struct os_file_system *,void (*wake_ssh)(void));
bool os_python_reserve(struct ssh_cmd *,bool input_is_channel,bool output_is_channel);
bool os_python_bind(struct ssh_cmd *);
void os_python_stop(void);
#endif
