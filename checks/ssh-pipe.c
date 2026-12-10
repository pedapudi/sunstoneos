/* A worker on each endpoint exchanges bytes through a non-power-of-two pipe. */
#include "ssh_internal.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>

struct endpoint { sem_t event; unsigned drops; };
static struct endpoint reader, writer;
static unsigned freed;
static uint8_t payload[4093];

static void wake(void *ctx) { assert(!sem_post(&((struct endpoint *)ctx)->event)); }
static void drop(void *ctx) { ++((struct endpoint *)ctx)->drops; }
static void *allocate(void *ctx, size_t bytes) { (void)ctx; return malloc(bytes); }
static void release(void *ctx, void *p, size_t bytes) { (void)ctx; (void)bytes; ++freed; free(p); }

static void take(struct endpoint *side)
{
    while (sem_wait(&side->event)) assert(errno == EINTR);
}

static void wait_for_peer(struct ssh_pipe *p, bool output)
{
    if (ssh_pipe_arm(p, output)) take(output ? &writer : &reader);
    ssh_pipe_disarm(p, output);
}

static void *produce(void *arg)
{
    struct ssh_pipe *p = arg;
    for (size_t i = 0; i < sizeof payload;) {
        size_t n = ssh_pipe_write(p, payload + i, sizeof payload - i);
        if (n) i += n;
        else { assert(!ssh_pipe_broken(p)); wait_for_peer(p, true); }
    }
    ssh_pipe_end(p, true);
    ssh_pipe_release(p);
    return NULL;
}

int main(void)
{
    struct ssh_server server = {.env = {.alloc = allocate, .release = release}};
    for (size_t i = 0; i < sizeof payload; ++i) payload[i] = (uint8_t)(i ^ (i >> 8));
    assert(!sem_init(&reader.event, 0, 0) && !sem_init(&writer.event, 0, 0));
    struct ssh_pipe *p = ssh_pipe_open(&server, 3);
    assert(p && ssh_pipe_capacity(p) == 3);
    assert(!ssh_pipe_bind_wake(p, false, wake, &reader, drop));
    assert(!ssh_pipe_bind_wake(p, true, wake, &writer, drop));
    assert(ssh_pipe_wake_ctx(p, false) == &reader && ssh_pipe_wake_ctx(p, true) == &writer);

    /* Empty reader and full writer must each get the wake when the peer makes progress. */
    uint8_t buf[5];
    assert(ssh_pipe_arm(p, false));
    assert(ssh_pipe_write(p, "abc", 3) == 3);
    take(&reader);
    ssh_pipe_disarm(p, false);
    assert(!ssh_pipe_arm(p, false) && ssh_pipe_arm(p, true));
    assert(ssh_pipe_read(p, buf, sizeof buf) == 3 && !memcmp(buf, "abc", 3));
    take(&writer);
    ssh_pipe_disarm(p, true);
    assert(!ssh_pipe_arm(p, true));

    pthread_t worker;
    ssh_pipe_retain(p);
    assert(!pthread_create(&worker, NULL, produce, p));
    size_t i = 0;
    while (!ssh_pipe_eof(p)) {
        size_t n = ssh_pipe_read(p, buf, sizeof buf);
        if (!n) { wait_for_peer(p, false); continue; }
        assert(n <= sizeof payload - i && !memcmp(buf, payload + i, n));
        i += n;
    }
    assert(!pthread_join(worker, NULL));
    assert(i == sizeof payload && !freed && !reader.drops && !writer.drops);
    ssh_pipe_release(p);
    assert(freed == 1 && reader.drops == 1 && writer.drops == 1);

    p = ssh_pipe_open(&server, 1);
    assert(ssh_pipe_write(p, "x", 1) == 1);
    ssh_pipe_end(p, true);
    assert(!ssh_pipe_write(p, "y", 1) && !ssh_pipe_arm(p, true));
    assert(!ssh_pipe_eof(p) && ssh_pipe_read(p, buf, 1) == 1 && buf[0] == 'x');
    assert(ssh_pipe_eof(p));
    ssh_pipe_release(p);

    while (!sem_trywait(&writer.event)) {}
    assert(errno == EAGAIN);
    p = ssh_pipe_open(&server, 1);
    assert(!ssh_pipe_bind_wake(p, true, wake, &writer, NULL));
    assert(ssh_pipe_write(p, "x", 1) == 1 && ssh_pipe_arm(p, true));
    ssh_pipe_end(p, false);
    assert(!sem_trywait(&writer.event));
    assert(ssh_pipe_broken(p) && !ssh_pipe_arm(p, true) && !ssh_pipe_write(p, "y", 1));
    ssh_pipe_release(p);

    for (unsigned output = 0; output < 2; ++output) {
        p = ssh_pipe_open(&server, 1);
        if (output) ssh_pipe_commit(p, SIZE_MAX);
        else ssh_pipe_consume(p, SIZE_MAX);
        assert(ssh_pipe_broken(p) && ssh_pipe_eof(p) && !ssh_pipe_arm(p, output));
        ssh_pipe_release(p);
    }
    assert(freed == 5);
    assert(!sem_destroy(&reader.event) && !sem_destroy(&writer.event));
    puts("SSH pipe passed");
}
