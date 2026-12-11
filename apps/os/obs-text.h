#ifndef SUNSTONE_OS_OBS_TEXT_H
#define SUNSTONE_OS_OBS_TEXT_H
#include <errno.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

struct text {
    char *s;
    size_t len, capacity;
    int error;
};
/* Exponential growth amortizes resizing. The required item count, then size_t
 * arithmetic and the allocator determine whether another item fits. */
static inline void *grow(void *data, size_t required, size_t item, size_t *capacity)
{
    if (required <= *capacity) return data;
    if (required > SIZE_MAX / item) return NULL;
    size_t n = *capacity <= SIZE_MAX / item / 2 ? *capacity * 2 : required;
    if (n < required) n = required;
    void *p = realloc(data, n * item);
    if (p) *capacity = n;
    return p;
}

static inline void append(struct text *t, const char *s, size_t n)
{
    if (t->error || !n) return;
    if (n > SIZE_MAX - t->len - 1) { t->error = -EOVERFLOW; return; }
    char *p = grow(t->s, t->len + n + 1, 1, &t->capacity);
    if (!p) { t->error = -ENOMEM; return; }
    t->s = p;
    memcpy(p + t->len, s, n);
    t->len += n;
    p[t->len] = 0;
}
static inline void word(struct text *t, const char *s) { append(t, s, strlen(s)); }

static inline void number(struct text *t, uint64_t value)
{
    char buf[sizeof "18446744073709551615" - 1];
    char *p = buf + sizeof buf;
    do {
        *--p = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    append(t, p, (size_t)(buf + sizeof buf - p));
}

/* Length-delimited strings can contain NUL or terminal controls. Escape them
 * even when the output is piped so each object occupies one line. */
static inline void printable(struct text *t, const char *s, size_t len, bool quote)
{
    static const char hex[] = "0123456789abcdef";
    if (quote) word(t, "\"");
    size_t start = 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x20 && c != 0x7f && c != '\\' && (!quote || c != '"')) continue;
        append(t, s + start, i - start);
        if (c == '\\' || c == '"') {
            word(t, "\\");
            append(t, s + i, 1);
        } else {
            char escaped[] = {'\\', 'x', hex[c >> 4], hex[c & 15]};
            append(t, escaped, sizeof escaped);
        }
        start = i + 1;
    }
    append(t, s + start, len - start);
    if (quote) word(t, "\"");
}

#endif
