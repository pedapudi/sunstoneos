#ifndef SUNSTONE_SSH_FILE_COMMANDS_H
#define SUNSTONE_SSH_FILE_COMMANDS_H

#include "ssh.h"
#include "sunstone_file_request.h"

struct ssh_chan;

/* Return 0 while pending, 1 with the result when complete. Starting CLOSE or CLOSEDIR transfers the descriptor. */
int ssh_file_call(struct ssh_chan *ch, void **ticket, struct os_file_request *request, long *result);
void ssh_file_cancel(struct ssh_chan *ch, void **ticket);
void ssh_file_abandon(struct ssh_chan *ch, int fd, bool directory);

const struct ssh_command *ssh_file_builtin(const struct ssh_server *server, size_t index);
int ssh_cat_files(struct ssh_cmd *cmd);
void ssh_file_stop(struct ssh_cmd *cmd);

/* A redirection opens before the user pipeline starts; append also obtains the initial offset. */
extern const struct ssh_command ssh_file_source, ssh_file_sink;
int ssh_file_prepare(struct ssh_cmd *cmd);

#endif
