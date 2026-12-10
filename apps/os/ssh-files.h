#ifndef SUNSTONE_OS_SSH_FILES_H
#define SUNSTONE_OS_SSH_FILES_H
#include "ssh_file_request.h"

struct ssh_files;

/* Start after mounting and before accepting clients. The mounted files and their buffers outlive stop.
 * SSH calls the queue from its poll loop. SFTP and the interpreter use the blocking interface to the same worker. */
int os_ssh_files_start(struct ssh_files *files);
const struct ssh_file_ops *os_ssh_file_queue(void);
const struct ssh_fs *os_ssh_file_system(void);
long os_ssh_file_call(struct ssh_file_request *request);
void os_ssh_file_worker(void *unused);
/* Closes admission, drains accepted requests and closes every remaining descriptor before unmount. */
int os_ssh_files_stop(void);
#endif
