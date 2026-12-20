/* Host fixture for the native log. Each live ring holds one long record or several short ones. */
#include "sunstone_log_owner.h"
#include "a733_card_ddr_decision.h"
#include "host_rtos.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define TEXT_BYTES 317u
SS_LOG_STORAGE(SS_LOG_RECORD_WORDS(TEXT_BYTES) * sizeof(uint64_t));
uint64_t os_log_boot_words[SS_LOG_RECORD_WORDS(sizeof(OS_LOG_START)-1) + SS_LOG_RECORD_WORDS(sizeof(OS_LOG_READY)-1)];
const size_t os_log_boot_capacity = sizeof(os_log_boot_words) / sizeof(os_log_boot_words[0]);

static _Thread_local uint64_t tick;
static _Thread_local unsigned nested;
uint64_t ss_counter_ticks(void)
{
    if (nested) {
        nested = 0;
        assert(os_log_append(4, SS_LOG_INFO, SS_LOG_RADIO, "nested", 6) == 0);
    }
    return tick;
}
static struct ss_log_cursor begin(void)
{
    struct ss_log_cursor c = {0};
    assert(ss_log_batch(&c) == 0);
    return c;
}
static void expect(struct ss_log_cursor *c, unsigned core, unsigned subsystem, uint64_t seq, const char *line)
{
    char text[TEXT_BYTES];
    struct ss_log_record r;
    assert(ss_log_next(c, &r, text, sizeof(text)) == 1);
    assert(r.kind == SS_LOG_MESSAGE && r.core == core && r.subsystem == subsystem && r.sequence == seq);
    assert(r.length == strlen(line) && !memcmp(text, line, r.length));
}
static void prefix(struct ss_log_cursor *c)
{
    expect(c, 0, SS_LOG_BOOT, 0, OS_LOG_START);
    expect(c, 0, SS_LOG_BOOT, 1, OS_LOG_READY);
}
static void gap(struct ss_log_cursor *c, unsigned kind, unsigned core, uint64_t seq, uint64_t count)
{
    struct ss_log_record r;
    assert(ss_log_next(c, &r, NULL, 0) == 1);
    assert(r.kind == kind && r.core == core && r.sequence == seq && r.lost == count && !r.length);
}
static void end(struct ss_log_cursor *c)
{
    struct ss_log_record r;
    assert(!ss_log_next(c, &r, NULL, 0));
}
static void interleaving(void)
{
    os_log_boot_start();
    struct ss_log_cursor c = {0};
    assert(ss_log_batch(&c) == -EAGAIN);
    assert(os_log_append(0, SS_LOG_INFO, SS_LOG_SSH, "early", 5) == -EAGAIN);
    os_log_boot_ready();
    tick = 3;
    os_log_ssh(NULL, "third");
    tick = 2;
    assert(os_log_append(7, SS_LOG_INFO, SS_LOG_RADIO, "second", 6) == 1);
    assert(os_log_append(1, SS_LOG_INFO, SS_LOG_RADIO, "first", 5) == 1);
    c = begin();
    struct ss_log_cursor b = begin();
    tick = 4;
    os_log_ssh(NULL, "after batch");

    prefix(&b);
    expect(&b, 1, SS_LOG_RADIO, 0, "first");
    prefix(&c);
    expect(&c, 1, SS_LOG_RADIO, 0, "first");
    expect(&c, 7, SS_LOG_RADIO, 0, "second");
    expect(&c, 0, SS_LOG_SSH, 2, "third");
    end(&c);
    assert(os_log_local_changed(&c) && ss_log_batch(&c) == 0);
    expect(&c, 0, SS_LOG_SSH, 3, "after batch");
    end(&c);
    expect(&b, 7, SS_LOG_RADIO, 0, "second");
    expect(&b, 0, SS_LOG_SSH, 2, "third");
    end(&b);
}
static void ssh_minute(void)
{
    static uint64_t rows[SS_LOG_CORES][SS_LOG_STRIDE_WORDS(SUNSTONE_LOG_BYTES_PER_CORE)];
    struct ss_log_storage live = {rows[0], SUNSTONE_LOG_BYTES_PER_CORE / sizeof(uint64_t),
                                  sizeof(rows[0]) / sizeof(uint64_t)};
    const char *radio[] = {OS_LOG_SCANNED, OS_LOG_FAILED, OS_LOG_DOWN};
    const char *login = "authenticated with an ssh-ed25519 key after 0 failures";
    const char *closed = "peer closed the connection";
    os_log_storage_init(&live, NULL, 0);
    os_log_boot_seal();
    for (unsigned i = 0; i < 3; ++i) os_log_radio(SS_LOG_INFO, radio[i]);
    /* Each distinct SSH process in tools/ssh_sysinfo.py authenticates and closes once. */
    for (unsigned i = 0; i < 22; ++i) {
        os_log_ssh(NULL, login);
        os_log_ssh(NULL, closed);
    }
    struct ss_log_cursor c = begin();
    for (unsigned i = 0; i < 3; ++i) expect(&c, 0, SS_LOG_RADIO, i, radio[i]);
    for (unsigned i = 0; i < 22; ++i) {
        expect(&c, 0, SS_LOG_SSH, 3 + 2 * i, login);
        expect(&c, 0, SS_LOG_SSH, 4 + 2 * i, closed);
    }
    end(&c);
}
/* The default ring of an image without SSH: after a second link loss, its reason is still there behind the two lines of
 * the reconnection. */
static void link_cycle(void)
{
    static uint64_t rows[SS_LOG_CORES][SS_LOG_STRIDE_WORDS(OS_LOG_LINK_CYCLE_BYTES)];
    struct ss_log_storage live = {rows[0], OS_LOG_LINK_CYCLE_BYTES / sizeof(uint64_t), sizeof(rows[0]) / sizeof(uint64_t)};
    const char *line[] = {"Wi-Fi link lost reason 65535 ticks=18446744073709551615",
                          "Wi-Fi link up ticks=18446744073709551615", "address leased ticks=18446744073709551615"};
    os_log_storage_init(&live, NULL, 0);
    os_log_boot_seal();
    for (unsigned i = 0; i < 6; ++i)
        assert(os_log_append(5, SS_LOG_INFO, SS_LOG_BOOT, line[i % 3], strlen(line[i % 3])) == 1);
    struct ss_log_cursor c = begin();
    struct ss_log_record r;
    char text[TEXT_BYTES];
    assert(ss_log_next(&c, &r, NULL, 0) == 1 && r.kind == SS_LOG_OVERWRITTEN && r.lost <= 3);
    for (uint64_t i = r.lost; i < 6; ++i) {
        assert(ss_log_next(&c, &r, text, sizeof(text)) == 1 && r.sequence == i);
        assert(r.length == strlen(line[i % 3]) && !memcmp(text, line[i % 3], r.length));
    }
    end(&c);
}

static void retention(void)
{
    os_log_boot_start();
    os_log_boot_ready();
    char long_text[TEXT_BYTES + 1];
    memset(long_text, 'L', TEXT_BYTES);
    long_text[TEXT_BYTES] = 0;
    /* A complete record occupies the whole live ring. Repeat with intervening short records
     * so both its header and payload move through every wrapped position. */
    for (unsigned n = 0; n < ss_log_image_storage.words; ++n) {
        assert(os_log_append(4, SS_LOG_INFO, SS_LOG_RADIO, "a", 1) == 1);
        struct ss_log_cursor old = begin();
        assert(os_log_append(4, SS_LOG_INFO, SS_LOG_RADIO, long_text, TEXT_BYTES) == 1);
        struct ss_log_cursor late = begin();
        prefix(&old);
        gap(&old, SS_LOG_OVERWRITTEN, 4, 0, 2*n+1);
        end(&old);
        prefix(&late);
        gap(&late, SS_LOG_OVERWRITTEN, 4, 0, 2*n+1);
        struct ss_log_record r;
        assert(ss_log_next(&late, &r, NULL, 0) == -ENOSPC && r.length == TEXT_BYTES);
        expect(&late, 4, SS_LOG_RADIO, 2*n+1, long_text);
        end(&late);
        assert(ss_log_batch(&old) == 0);
        expect(&old, 4, SS_LOG_RADIO, 2*n+1, long_text);
    }
    os_log_boot_start();
    os_log_boot_append(SS_LOG_INFO, long_text); /* Refused by the declared startup span. */
    os_log_boot_ready();
    nested = 1;
    assert(os_log_append(4, SS_LOG_INFO, SS_LOG_RADIO, NULL, 0) == 1);
    size_t too_big = ss_log_image_storage.words * sizeof(uint64_t);
    assert(os_log_append(4, SS_LOG_INFO, SS_LOG_RADIO, long_text, too_big) == 0);
    struct ss_log_cursor c = begin();
    prefix(&c);
    gap(&c, SS_LOG_DROPPED, 0, 0, 1);
    gap(&c, SS_LOG_DROPPED, 4, 0, 2);
    expect(&c, 4, SS_LOG_RADIO, 0, "");
    end(&c);
    assert(os_log_append(0, SS_LOG_INFO, SS_LOG_SSH, long_text, too_big) == 0 && os_log_local_changed(&c));
    assert(ss_log_batch(&c) == 0);
    gap(&c, SS_LOG_DROPPED, 0, 0, 1);
    end(&c);
}

static void followers(void *unused)
{
    (void)unused;
    os_log_boot_start();
    os_log_boot_ready();
    struct ss_log_cursor c = begin();
    prefix(&c);
    struct ss_log_waiter a = {0}, b = {0};
    assert(os_log_arm(&a, &c));
    assert(os_log_arm(&a, &c)); /* Rechecking adds no reference. */
    assert(os_log_arm(&b, &c));
    assert(os_log_append(5, SS_LOG_INFO, SS_LOG_RADIO, "remote", 6) == 1);
    assert(!os_log_local_changed(&c) && ulTaskNotifyTake(pdTRUE, 0) == 0);
    os_log_disarm(&a);
    os_log_ssh(NULL, "event");
    assert(ulTaskNotifyTake(pdTRUE, 0) == 1);
    assert(!os_log_arm(&b, &c) && !b.armed); /* Detect an event before sleep. */
    os_log_disarm(&b);
    os_log_ssh(NULL, "no followers");
    assert(ulTaskNotifyTake(pdTRUE, 0) == 0);
    assert(ss_log_batch(&c) == 0);
    expect(&c, 0, SS_LOG_SSH, 2, "event");
    expect(&c, 0, SS_LOG_SSH, 3, "no followers");
    expect(&c, 5, SS_LOG_RADIO, 0, "remote");
}

enum { WRITES = 30000 };
static atomic_uint ready;
static void *writer(void *arg)
{
    unsigned core = *(unsigned *)arg;
    while (!atomic_load_explicit(&ready, memory_order_acquire)) sched_yield();
    unsigned char data[TEXT_BYTES];
    for (tick = 0; tick < WRITES; ++tick) {
        size_t bytes = tick % TEXT_BYTES + 1;
        memset(data, (unsigned char)(core + tick), bytes);
        assert(os_log_append(core, SS_LOG_INFO, SS_LOG_RADIO, data, bytes) == 1);
    }
    return NULL;
}
static void concurrent(void)
{
    os_log_boot_start();
    os_log_boot_ready();
    struct ss_log_cursor c = begin();
    prefix(&c);
    unsigned cores[] = {1, 7};
    pthread_t workers[2];
    for (unsigned i = 0; i < 2; ++i)
        assert(!pthread_create(&workers[i], NULL, writer, &cores[i]));
    atomic_store_explicit(&ready, 1, memory_order_release);
    uint64_t seen[SS_LOG_CORES] = {0};
    while (seen[1] + seen[7] < 2u * WRITES) {
        assert(ss_log_batch(&c) == 0);
        struct ss_log_record r;
        unsigned char text[TEXT_BYTES];
        for (;;) {
            int rc = ss_log_next(&c, &r, text, sizeof(text));
            if (!rc || rc == -EAGAIN) break;
            assert(rc == 1 && (r.core == 1 || r.core == 7) && r.sequence == seen[r.core]);
            if (r.kind == SS_LOG_OVERWRITTEN) {
                assert(r.lost);
                seen[r.core] += r.lost;
            } else {
                assert(r.kind == SS_LOG_MESSAGE && r.ticks == r.sequence && r.length == r.sequence % TEXT_BYTES + 1);
                for (size_t i = 0; i < r.length; ++i) assert(text[i] == (unsigned char)(r.core + r.sequence));
                ++seen[r.core];
            }
            assert(seen[r.core] <= WRITES);
        }
    }
    for (unsigned i = 0; i < 2; ++i) assert(!pthread_join(workers[i], NULL));
}
static void boot_timeline_log(void)
{
    char line[OS_LOG_TIMELINE_BYTES + 1u];
    struct a733_boot_timeline empty = {0};
    size_t n = a733_boot_timeline_format(line, sizeof(line), &empty, 24000000u);
    assert(n > 0 && n <= OS_LOG_TIMELINE_BYTES);
    assert(!strcmp(line,
        "boot timeline gate=absent dram=absent stage2=absent header=absent read=absent hash=absent "
        "handoff=absent os=absent ready=absent read_bytes=absent sd=absent"));

    struct a733_boot_timeline full = {
        .valid = A733_BOOT_TL_GATE | A733_BOOT_TL_DRAM_ENTER | A733_BOOT_TL_DRAM_READY |
                 A733_BOOT_TL_STAGE2_START | A733_BOOT_TL_STAGE2_HEADER | A733_BOOT_TL_STAGE2_READ |
                 A733_BOOT_TL_STAGE2_HASH | A733_BOOT_TL_STAGE2_HANDOFF | A733_BOOT_TL_OS_START |
                 A733_BOOT_TL_OS_READY | A733_BOOT_TL_STAGE2_SD,
        .sd_timing = 1u,
        .gate_ticks = 9888000u,
        .dram_enter_ticks = 17544000u,
        .dram_ready_ticks = 21648000u,
        .stage2_start_ticks = 29592000u,
        .stage2_header_ticks = 29784000u,
        .stage2_read_ticks = 117600000u,
        .stage2_hash_ticks = 146880000u,
        .stage2_handoff_ticks = 147000000u,
        .os_start_ticks = 190608000u,
        .os_ready_ticks = 191832000u,
        .stage2_read_bytes = 10496000u,
        .sd_clock_hz = 50000000u,
    };
    n = a733_boot_timeline_format(line, sizeof(line), &full, 24000000u);
    assert(n > 0 && n <= OS_LOG_TIMELINE_BYTES);
    assert(!strcmp(line,
        "boot timeline gate=0.412 dram=0.731..0.902 stage2=1.233 header=1.241 read=4.900 hash=6.120 "
        "handoff=6.125 os=7.942 ready=7.993 read_bytes=10496000 sd=hs@50MHz"));

    /* Round-trip the boot timeline line in the sealed boot prefix and network milestones in the live ring. */
    static uint64_t boot_buf[SS_LOG_RECORD_WORDS(sizeof(OS_LOG_START) - 1) +
                             SS_LOG_RECORD_WORDS(sizeof(OS_LOG_READY) - 1) +
                             SS_LOG_RECORD_WORDS(OS_LOG_TIMELINE_BYTES)];
    static uint64_t live_rows[SS_LOG_CORES][SS_LOG_STRIDE_WORDS(SUNSTONE_LOG_BYTES_PER_CORE)];
    struct ss_log_storage live = {live_rows[0], SUNSTONE_LOG_BYTES_PER_CORE / sizeof(uint64_t),
                                  sizeof(live_rows[0]) / sizeof(uint64_t)};
    os_log_storage_init(&live, boot_buf, sizeof(boot_buf) / sizeof(boot_buf[0]));
    os_log_boot_append(SS_LOG_INFO, OS_LOG_START);
    os_log_boot_append(SS_LOG_INFO, line);
    os_log_boot_ready();

    static const char *const net_events[] = {
        "radio power on", "radio firmware ready", "Wi-Fi associated",
        "DHCP request sent", "SSH listening", "address leased"
    };
    for (unsigned i = 0; i < sizeof(net_events) / sizeof(net_events[0]); ++i) {
        tick = 200000000u + (uint64_t)i * 24000000u;
        os_log_milestone_at(net_events[i], tick);
    }
    struct ss_log_cursor c = begin();
    expect(&c, 0, SS_LOG_BOOT, 0, OS_LOG_START);
    expect(&c, 0, SS_LOG_BOOT, 1, line);
    expect(&c, 0, SS_LOG_BOOT, 2, OS_LOG_READY);
    for (unsigned i = 0; i < sizeof(net_events) / sizeof(net_events[0]); ++i) {
        char expected[OS_LOG_MILESTONE_BYTES + 1u];
        snprintf(expected, sizeof(expected), "%s ticks=%llu", net_events[i],
                 (unsigned long long)(200000000u + (uint64_t)i * 24000000u));
        expect(&c, 0, SS_LOG_BOOT, 3u + i, expected);
    }
    end(&c);
}
int main(void)
{
    interleaving();
    ssh_minute();
    link_cycle();
    retention();
    host_rtos_run(followers, NULL, 1, 10000);
    concurrent();
    boot_timeline_log();
    puts("system log: boot, timeline, SSH minute and link-loss retention, per-reader gaps, timestamp merge, concurrent wrap and follow wake passed");
}
