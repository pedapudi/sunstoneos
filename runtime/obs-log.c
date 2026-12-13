/* Each writer reserves its own core's ring for one append. All concurrently readable
 * words, including the payload, use atomic accesses bracketed by a sequence counter. */
#include "sunstone_log_owner.h"
#include <errno.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>

struct words { uint64_t *data; size_t count; };
struct ring {
    _Alignas(SS_CACHE_LINE) atomic_bool writing;
    _Atomic uint64_t version, drops, oldest, first, end, next;
    struct words words;
};
struct header { uint64_t ticks, sequence, length, tags; };
_Static_assert(sizeof(struct header) == 4 * sizeof(uint64_t), "log record header");
static struct ring rings[SS_LOG_CORES];
static struct words prefix;
static uint64_t prefix_end, prefix_count;
static bool sealed;

/* A logical offset can wrap in the declared backing store. The stored extent is word-aligned
 * even when the last payload word is partial. The byte interface keeps the original length. */
static void store(const struct words *a, uint64_t offset, const void *data, size_t bytes)
{
    const unsigned char *p = data;
    size_t i = offset % a->count;
    while (bytes) {
        uint64_t word = 0;
        size_t n = bytes < sizeof(word) ? bytes : sizeof(word);
        memcpy(&word, p, n);
        __atomic_store_n(a->data + i, word, __ATOMIC_RELAXED);
        if (++i == a->count) i = 0;
        p += n;
        bytes -= n;
    }
}
static void load(const struct words *a, uint64_t offset, void *data, size_t bytes)
{
    unsigned char *p = data;
    size_t i = offset % a->count;
    while (bytes) {
        uint64_t word = __atomic_load_n(a->data + i, __ATOMIC_RELAXED);
        size_t n = bytes < sizeof(word) ? bytes : sizeof(word);
        memcpy(p, &word, n);
        if (++i == a->count) i = 0;
        p += n;
        bytes -= n;
    }
}
static void write_record(const struct words *a, uint64_t at, uint64_t sequence,
                         unsigned level, unsigned subsystem, const void *data, size_t bytes)
{
    struct header h = {os_log_ticks(), sequence, bytes, (uint64_t)subsystem << 32 | level};
    store(a, at, &h, sizeof(h));
    if (bytes) store(a, at + SS_LOG_RECORD_WORDS(0), data, bytes);
}

void os_log_storage_init(const struct ss_log_storage *live, uint64_t *boot, size_t boot_words)
{
    prefix = (struct words){boot, boot_words};
    prefix_end = prefix_count = 0;
    sealed = false;
    for (unsigned i = 0; i < SS_LOG_CORES; ++i) {
        struct ring *r = &rings[i];
        r->words = (struct words){live->rows + i * live->stride_words, live->words};
        atomic_init(&r->writing, false);
        atomic_init(&r->version, 0);
        atomic_init(&r->drops, 0);
        atomic_init(&r->oldest, 0);
        atomic_init(&r->first, 0);
        atomic_init(&r->end, 0);
        atomic_init(&r->next, 0);
    }
}
void os_log_boot_append(unsigned level, const char *text)
{
    if (sealed) return;
    size_t bytes = strlen(text);
    size_t words = SS_LOG_RECORD_WORDS(bytes);
    if (words > prefix.count - prefix_end) {
        atomic_fetch_add_explicit(&rings[0].drops, 1, memory_order_relaxed);
        return;
    }
    write_record(&prefix, prefix_end, prefix_count++, level, SS_LOG_BOOT, text, bytes);
    prefix_end += words;
}
void os_log_boot_seal(void)
{
    if (sealed) return;
    atomic_store_explicit(&rings[0].first, prefix_count, memory_order_relaxed);
    atomic_store_explicit(&rings[0].next, prefix_count, memory_order_release);
    sealed = true;
}

int os_log_append(unsigned core, unsigned level, unsigned subsystem, const void *text, size_t bytes)
{
    if (core >= SS_LOG_CORES || (!text && bytes)) return -EINVAL;
    if (!sealed) return -EAGAIN;
    struct ring *r = &rings[core];
    size_t words = SS_LOG_RECORD_WORDS(bytes);
    if (words > r->words.count || atomic_exchange_explicit(&r->writing, true, memory_order_acquire)) {
        atomic_fetch_add_explicit(&r->drops, 1, memory_order_release);
        if (!core) os_log_wake_local();
        return 0;
    }
    uint64_t end = atomic_load_explicit(&r->end, memory_order_relaxed);
    uint64_t next = atomic_load_explicit(&r->next, memory_order_relaxed);
    uint64_t first = atomic_load_explicit(&r->first, memory_order_relaxed);
    uint64_t oldest = atomic_load_explicit(&r->oldest, memory_order_relaxed);
    uint64_t generation = atomic_load_explicit(&r->version, memory_order_relaxed);
    atomic_store_explicit(&r->version, generation + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    while (end - oldest > r->words.count - words) {
        struct header h;
        load(&r->words, oldest, &h, sizeof(h));
        oldest += SS_LOG_RECORD_WORDS(h.length);
        ++first;
    }
    write_record(&r->words, end, next, level, subsystem, text, bytes);
    atomic_store_explicit(&r->oldest, oldest, memory_order_relaxed);
    atomic_store_explicit(&r->first, first, memory_order_relaxed);
    atomic_store_explicit(&r->end, end + words, memory_order_relaxed);
    atomic_store_explicit(&r->next, next + 1, memory_order_release);
    atomic_store_explicit(&r->version, generation + 2, memory_order_release);
    atomic_store_explicit(&r->writing, false, memory_order_release);
    if (!core) os_log_wake_local();
    return 1;
}

int ss_log_batch(struct ss_log_cursor *c)
{
    if (!c) return -EINVAL;
    if (!sealed) return -EAGAIN;
    if (!c->started) {
        c->core[0].sequence = prefix_count;
        c->started = 1;
    }
    c->boot_end = prefix_end;
    for (unsigned i = 0; i < SS_LOG_CORES; ++i) {
        c->core[i].limit = atomic_load_explicit(&rings[i].next, memory_order_acquire);
        c->core[i].drop_limit = atomic_load_explicit(&rings[i].drops, memory_order_acquire);
    }
    return 0;
}
int os_log_local_changed(const struct ss_log_cursor *c)
{
    return c->core[0].limit != atomic_load_explicit(&rings[0].next, memory_order_acquire) ||
           c->core[0].drop_limit != atomic_load_explicit(&rings[0].drops, memory_order_acquire);
}

static struct ss_log_record describe(const struct header *h, unsigned core)
{
    return (struct ss_log_record){.kind = SS_LOG_MESSAGE, .core = core, .ticks = h->ticks,
        .sequence = h->sequence, .level = (unsigned)h->tags, .subsystem = (unsigned)(h->tags >> 32),
        .length = h->length};
}

static bool unchanged(unsigned core, uint64_t generation)
{
    atomic_thread_fence(memory_order_acquire);
    return generation == atomic_load_explicit(&rings[core].version, memory_order_relaxed);
}

struct candidate {
    struct ss_log_record record;
    uint64_t at, version;
};

/* Inspect one reader's next record without consuming it. The outer loop needs only
 * these headers to merge independent rings in timestamp order. */
static int peek(const struct ss_log_position *p, unsigned core, struct candidate *item)
{
    if (p->drops < p->drop_limit) {
        item->record = (struct ss_log_record){.core = core, .kind = SS_LOG_DROPPED,
                                               .lost = p->drop_limit - p->drops};
        return 1;
    }
    if (p->sequence >= p->limit) return 0;
    const struct ring *r = &rings[core];
    uint64_t v = atomic_load_explicit(&r->version, memory_order_acquire);
    if (v & 1) return -EAGAIN;
    uint64_t oldest = atomic_load_explicit(&r->oldest, memory_order_relaxed);
    uint64_t first = atomic_load_explicit(&r->first, memory_order_relaxed);
    uint64_t end = atomic_load_explicit(&r->end, memory_order_relaxed);
    item->version = v;
    if (p->sequence < first) {
        item->record = (struct ss_log_record){.core = core, .kind = SS_LOG_OVERWRITTEN,
            .sequence = p->sequence, .lost = (p->limit < first ? p->limit : first) - p->sequence};
        item->at = oldest;
    } else {
        uint64_t at = p->sequence == first ? oldest : p->at;
        if (at < oldest || at > end || end - at < SS_LOG_RECORD_WORDS(0))
            return unchanged(core, v) ? -EINVAL : -EAGAIN;
        struct header h;
        load(&r->words, at, &h, sizeof(h));
        if (!unchanged(core, v)) return -EAGAIN;
        if (h.sequence != p->sequence || SS_LOG_RECORD_WORDS(h.length) > end - at ||
            SS_LOG_RECORD_WORDS(h.length) > r->words.count) return -EINVAL;
        item->record = describe(&h, core);
        item->at = at;
        return 1;
    }
    return unchanged(core, v) ? 1 : -EAGAIN;
}

int ss_log_next(struct ss_log_cursor *c, struct ss_log_record *rec, void *payload, size_t capacity)
{
    if (!c || !rec || (!payload && capacity) || !c->started) return -EINVAL;
    if (c->boot_at < c->boot_end) {
        if (c->boot_end > prefix_end || c->boot_end - c->boot_at < SS_LOG_RECORD_WORDS(0)) return -EINVAL;
        struct header h;
        load(&prefix, c->boot_at, &h, sizeof(h));
        if (SS_LOG_RECORD_WORDS(h.length) > c->boot_end - c->boot_at) return -EINVAL;
        *rec = describe(&h, 0);
        if (rec->length > capacity) return -ENOSPC;
        if (rec->length) load(&prefix, c->boot_at + SS_LOG_RECORD_WORDS(0), payload, rec->length);
        c->boot_at += SS_LOG_RECORD_WORDS(rec->length);
        return 1;
    }
    struct candidate best = {0};
    bool found = false;
    for (unsigned i = 0; i < SS_LOG_CORES; ++i) {
        struct candidate item = {0};
        int rc = peek(&c->core[i], i, &item);
        if (rc < 0) return rc;
        if (rc && (!found || item.record.ticks < best.record.ticks)) {
            best = item;
            found = true;
        }
    }
    if (!found) return 0;
    struct ss_log_position *p = &c->core[best.record.core];
    *rec = best.record;
    if (rec->kind == SS_LOG_DROPPED) {
        p->drops += rec->lost;
    } else if (rec->kind == SS_LOG_OVERWRITTEN) {
        p->sequence += rec->lost;
        p->at = best.at;
    } else {
        if (rec->length > capacity) return -ENOSPC;
        if (rec->length) load(&rings[rec->core].words, best.at + SS_LOG_RECORD_WORDS(0), payload, rec->length);
        if (!unchanged(rec->core, best.version)) return -EAGAIN;
        p->at = best.at + SS_LOG_RECORD_WORDS(rec->length);
        ++p->sequence;
    }
    return 1;
}

const char *ss_log_subsystem_name(unsigned subsystem)
{
    static const char *const names[] = {"boot", "radio", "ssh", "usb"};
    return subsystem < sizeof(names) / sizeof(*names) ? names[subsystem] : "unknown";
}
