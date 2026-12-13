/* SSH shell line editing and tokenization. */
#ifndef SUNSTONE_SSH_EDITOR_H
#define SUNSTONE_SSH_EDITOR_H

#include <stdbool.h>
#include <stddef.h>

enum ssh_token {
    SSH_TOKEN_END, SSH_TOKEN_WORD, SSH_TOKEN_PIPE, SSH_TOKEN_AND, SSH_TOKEN_SEMI,
    SSH_TOKEN_IN, SSH_TOKEN_OUT, SSH_TOKEN_APPEND, SSH_TOKEN_INVALID
};
/* Advance over one token, skipping leading blanks. A word is NUL-terminated in out (len+1 bytes)
 * if out is supplied. bytes receives its decoded length. Completion accepts an unfinished quote or escape. */
enum ssh_token ssh_shell_token(const char *line, size_t len, size_t *cursor, char *out, size_t *bytes,
                               bool incomplete);
/* The shell's word separators and operator bytes (ssh_shell.c). */
static inline bool ssh_shell_blank(char k) { return k == ' ' || k == '\t'; }
static inline bool ssh_shell_operator(char k) { return k == '|' || k == '&' || k == ';' || k == '<' || k == '>'; }

struct ssh_completion;
struct ssh_edit_bytes { char *data; size_t size, capacity; };
struct ssh_editor {
    struct ssh_edit_bytes display;
    size_t sent;
    char *history, *draft;
    size_t used, recalled, draft_bytes;
    struct ssh_completion *completion;
    unsigned escape;
    bool submit, overflow;
};

struct ssh_chan;
void ssh_edit(struct ssh_chan *);
void ssh_editor_free(struct ssh_chan *);
#endif
