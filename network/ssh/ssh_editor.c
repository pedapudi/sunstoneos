/* Shell tokenization and per-channel line editing (docs/designs/ssh.md, section 8). */
#include "ssh_editor.h"

static bool blank(char k)
{
    return k == ' ' || k == '\t';
}

static bool operator_byte(char k)
{
    return k == '|' || k == '&' || k == ';' || k == '<' || k == '>';
}

enum ssh_token ssh_shell_token(const char *line, size_t len, size_t *cursor, char *out, size_t *bytes,
                               bool incomplete)
{
    size_t i = *cursor;
    while (i < len && blank(line[i])) ++i;
    *bytes = 0;
    *cursor = i;
    if (i == len) return SSH_TOKEN_END;

    char k = line[i];
    if (operator_byte(k)) {
        *cursor = ++i;
        if (k == ';') return SSH_TOKEN_SEMI;
        if (k == '|') return SSH_TOKEN_PIPE;
        if (k == '<') return SSH_TOKEN_IN;
        if (i < len && line[i] == k) {
            ++*cursor;
            return k == '&' ? SSH_TOKEN_AND : SSH_TOKEN_APPEND;
        }
        return k == '&' ? SSH_TOKEN_INVALID : SSH_TOKEN_OUT;
    }

    size_t n = 0;
    char quote = 0;
    while (i < len) {
        k = line[i];
        if (!quote && (blank(k) || operator_byte(k))) break;
        ++i;
        if (quote) {
            if (k == quote) { quote = 0; continue; }
        } else if (k == '\'' || k == '"') {
            quote = k;
            continue;
        } else if (k == '\\') {
            if (i == len) {
                if (incomplete) break;
                *cursor = i;
                return SSH_TOKEN_INVALID;
            }
            k = line[i++];
        }
        if (!k) { *cursor = i; return SSH_TOKEN_INVALID; }
        if (out) out[n] = k;
        ++n;
    }
    *cursor = i;
    *bytes = n;
    if (out) out[n] = 0;
    return quote && !incomplete ? SSH_TOKEN_INVALID : SSH_TOKEN_WORD;
}
