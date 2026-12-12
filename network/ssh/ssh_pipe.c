/* One byte ring connects adjacent pipeline stages, including workers on other cores. */
#include "ssh_internal.h"
#include <sunstone_stack_callbacks.h>

#include <errno.h>
#include <stdatomic.h>

struct pipe_side {
    _Alignas(64) _Atomic uint64_t index;
    uint64_t peer_seen;
    size_t position;
    atomic_bool closed, waiting;
    _Atomic(void (*)(void *)) wake;
    void *ctx;
    void (*release_ctx)(void *);
};

struct ssh_pipe {
    struct pipe_side read, write;
    _Atomic unsigned refs;
    size_t capacity;
    void *base;
    void (*release)(void *, void *, size_t);
    void *env_ctx;
    void (*wake_shell)(void *);
    uint8_t data[];
};

static struct ssh_pipe *open_pipe(struct ssh_server *s, size_t bytes, bool application_io)
{
    /* The shared-heap allocator need not return a whole cache line's alignment. */
    const size_t align = _Alignof(struct ssh_pipe);
    if (!bytes || bytes > SIZE_MAX - sizeof(struct ssh_pipe) - (align - 1)) return NULL;
    size_t total = sizeof(struct ssh_pipe) + bytes + align - 1;
    void *(*alloc)(void *, size_t) = application_io ? s->config.app_pipe_alloc : s->env.alloc;
    void (*release)(void *, void *, size_t) = application_io ? s->config.app_pipe_release : s->env.release;
    if (!alloc || !release) return NULL;
    void *base = SS_STACK_CALL(ssh_pipe.alloc, alloc)(s->env.ctx, total);
    if (!base) return NULL;
    struct ssh_pipe *p = (void *)(((uintptr_t)base + align - 1) & ~(uintptr_t)(align - 1));
    *p = (struct ssh_pipe){ .capacity = bytes, .base = base, .release = release,
        .env_ctx = s->env.ctx, .wake_shell = s->config.wake_shell };
    atomic_init(&p->refs, 1);
    return p;
}

struct ssh_pipe *ssh_pipe_open(struct ssh_server *s, size_t bytes)
{
    return open_pipe(s, bytes, false);
}

void ssh_cmd_require_pipe(struct ssh_cmd *cmd, bool output, size_t bytes)
{
    size_t *req = output ? &cmd->output_bytes : &cmd->input_bytes;
    if (*req < bytes) *req = bytes;
}

void ssh_cmd_application_io(struct ssh_cmd *cmd, size_t input_bytes, size_t output_bytes)
{
    cmd->application_io = true;
    ssh_cmd_require_pipe(cmd, false, input_bytes);
    ssh_cmd_require_pipe(cmd, true, output_bytes);
}

struct ssh_pipe *ssh_pipe_connect(struct ssh_server *s, struct ssh_cmd *producer, struct ssh_cmd *consumer,
                                  size_t default_bytes)
{
    size_t cap = producer->output_bytes;
    if (cap < consumer->input_bytes) cap = consumer->input_bytes;
    struct ssh_pipe *edge = open_pipe(s, cap ? cap : default_bytes,
                                      producer->application_io || consumer->application_io);
    if (edge) producer->output = consumer->input = edge;
    return edge;
}

void ssh_pipe_retain(struct ssh_pipe *p) { atomic_fetch_add_explicit(&p->refs, 1, memory_order_relaxed); }
void ssh_pipe_release(struct ssh_pipe *p)
{
    if (!p || atomic_fetch_sub_explicit(&p->refs, 1, memory_order_acq_rel) != 1) return;
    if (p->read.release_ctx) SS_STACK_CALL(ssh_pipe.release_ctx, p->read.release_ctx)(p->read.ctx);
    if (p->write.release_ctx) SS_STACK_CALL(ssh_pipe.release_ctx, p->write.release_ctx)(p->write.ctx);
    SS_STACK_CALL(ssh_pipe.release, p->release)(p->env_ctx, p->base, sizeof *p + p->capacity + _Alignof(struct ssh_pipe) - 1);
}

size_t ssh_pipe_capacity(const struct ssh_pipe *p) { return p->capacity; }

uint64_t ssh_pipe_index(const struct ssh_pipe *p, bool output)
{
    return atomic_load_explicit(output ? &p->write.index : &p->read.index, memory_order_acquire);
}

static uint64_t occupied(const struct ssh_pipe *p)
{
    return ssh_pipe_index(p, true) - ssh_pipe_index(p, false);
}

size_t ssh_pipe_available(const struct ssh_pipe *p, bool output)
{
    if (atomic_load_explicit(&p->read.closed, memory_order_acquire) ||
        (output && atomic_load_explicit(&p->write.closed, memory_order_acquire))) return 0;
    uint64_t used = occupied(p);
    if (used > p->capacity) return 0;
    return output ? p->capacity - (size_t)used : (size_t)used;
}

static void invalidate(struct ssh_pipe *p)
{
    ssh_pipe_end(p, false);
    ssh_pipe_end(p, true);
}

/* Only the endpoint owner updates peer_seen and position. The peer cannot advance more than
 * one capacity since our last operation. Unsigned differences also cover index wrap. */
static size_t checked_available(struct ssh_pipe *p, bool output)
{
    struct pipe_side *own = output ? &p->write : &p->read, *peer = output ? &p->read : &p->write;
    if (atomic_load_explicit(&own->closed, memory_order_acquire) ||
        (output && atomic_load_explicit(&peer->closed, memory_order_acquire))) return 0;
    uint64_t at = atomic_load_explicit(&own->index, memory_order_relaxed);
    uint64_t remote = atomic_load_explicit(&peer->index, memory_order_acquire);
    uint64_t used = output ? at - remote : remote - at;
    if (used > p->capacity || remote - own->peer_seen > p->capacity) {
        invalidate(p);
        return 0;
    }
    own->peer_seen = remote;
    return output ? p->capacity - (size_t)used : (size_t)used;
}

static size_t span(struct ssh_pipe *p, bool output, uint8_t **ptr)
{
    size_t n = checked_available(p, output);
    size_t pos = output ? p->write.position : p->read.position;
    *ptr = p->data + pos;
    return n < p->capacity - pos ? n : p->capacity - pos;
}
size_t ssh_pipe_peek(struct ssh_pipe *p, const uint8_t **ptr)
{
    uint8_t *data;
    size_t n = span(p, false, &data);
    *ptr = data;
    return n;
}
size_t ssh_pipe_reserve(struct ssh_pipe *p, uint8_t **ptr) { return span(p, true, ptr); }

size_t ssh_pipe_read(struct ssh_pipe *p, void *data, size_t bytes)
{
    size_t at = 0;
    while (at < bytes) {
        const uint8_t *src;
        size_t n = ssh_pipe_peek(p, &src);
        if (!n) break;
        if (n > bytes - at) n = bytes - at;
        memcpy((uint8_t *)data + at, src, n);
        ssh_pipe_consume(p, n);
        at += n;
    }
    return at;
}
size_t ssh_pipe_write(struct ssh_pipe *p, const void *data, size_t bytes)
{
    size_t at = 0;
    while (at < bytes) {
        uint8_t *dst;
        size_t n = ssh_pipe_reserve(p, &dst);
        if (!n) break;
        if (n > bytes - at) n = bytes - at;
        memcpy(dst, (const uint8_t *)data + at, n);
        ssh_pipe_commit(p, n);
        at += n;
    }
    return at;
}

static void notify(struct ssh_pipe *p, struct pipe_side *peer)
{
    /* Pair the publication with arm's waiting-store / predicate-load. */
    atomic_thread_fence(memory_order_seq_cst);
    if (!atomic_load_explicit(&peer->waiting, memory_order_relaxed)) return;
    void (*wake)(void *) = atomic_load_explicit(&peer->wake, memory_order_acquire);
    if (wake) SS_STACK_CALL(ssh_pipe.wake, wake)(peer->ctx);
    else if (p->wake_shell) SS_STACK_CALL(ssh_config.wake_shell, p->wake_shell)(p->env_ctx);
}

static void advance(struct ssh_pipe *p, bool output, size_t n)
{
    if (!n) return;
    struct pipe_side *own = output ? &p->write : &p->read, *peer = output ? &p->read : &p->write;
    size_t available = checked_available(p, output);
    if (n > available) {
        if (!atomic_load_explicit(&own->closed, memory_order_acquire) && !(output && ssh_pipe_broken(p)))
            invalidate(p);
        return;
    }
    size_t tail = p->capacity - own->position;
    own->position = n < tail ? own->position + n : n - tail;
    uint64_t at = atomic_load_explicit(&own->index, memory_order_relaxed);
    atomic_store_explicit(&own->index, at + n, memory_order_release);
    notify(p, peer);
}
void ssh_pipe_consume(struct ssh_pipe *p, size_t n) { advance(p, false, n); }
void ssh_pipe_commit(struct ssh_pipe *p, size_t n) { advance(p, true, n); }

void ssh_pipe_end(struct ssh_pipe *p, bool output)
{
    if (!p) return;
    atomic_store_explicit(output ? &p->write.closed : &p->read.closed, true, memory_order_release);
    notify(p, output ? &p->read : &p->write);
}
bool ssh_pipe_eof(const struct ssh_pipe *p)
{
    return atomic_load_explicit(&p->read.closed, memory_order_acquire) ||
           (atomic_load_explicit(&p->write.closed, memory_order_acquire) && !ssh_pipe_available(p, false));
}
bool ssh_pipe_broken(const struct ssh_pipe *p) { return atomic_load_explicit(&p->read.closed, memory_order_acquire); }

int ssh_pipe_bind_wake(struct ssh_pipe *p, bool output, void (*wake)(void *), void *ctx,
                       void (*release_ctx)(void *))
{
    struct pipe_side *side = output ? &p->write : &p->read;
    if (!wake || atomic_load_explicit(&side->wake, memory_order_acquire)) return -EINVAL;
    side->ctx = ctx;
    side->release_ctx = release_ctx;
    atomic_store_explicit(&side->wake, wake, memory_order_release);
    return 0;
}

void *ssh_pipe_wake_ctx(const struct ssh_pipe *p, bool output)
{
    const struct pipe_side *side = output ? &p->write : &p->read;
    return atomic_load_explicit(&side->wake, memory_order_acquire) ? side->ctx : NULL;
}

bool ssh_pipe_arm(struct ssh_pipe *p, bool output)
{
    struct pipe_side *side = output ? &p->write : &p->read;
    atomic_store_explicit(&side->waiting, true, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    if (!checked_available(p, output) && !atomic_load_explicit(&side->closed, memory_order_acquire) &&
        !(output ? ssh_pipe_broken(p) : ssh_pipe_eof(p))) return true;
    atomic_store_explicit(&side->waiting, false, memory_order_relaxed);
    return false;
}
void ssh_pipe_disarm(struct ssh_pipe *p, bool output)
{
    atomic_store_explicit(output ? &p->write.waiting : &p->read.waiting, false, memory_order_relaxed);
}
