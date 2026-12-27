#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "sunstone_app.h"
#include "sunstone_slcan.h"

/* Borrow command bytes through completion just as the serial service does. */
static struct {
    const void *bytes;
    uint64_t attachment;
    size_t size;
    int result;
} writes[16];

int ss_usb_serial_write_to(uint64_t attachment, uint64_t seq, const void *bytes, size_t size)
{
    assert(seq && seq < 16 && !writes[seq].bytes);
    writes[seq].bytes = bytes;
    writes[seq].attachment = attachment;
    writes[seq].size = size;
    return 1;
}

int ss_usb_serial_write_result(uint64_t seq, size_t *actual)
{
    assert(seq && seq < 16 && writes[seq].bytes);
    *actual = writes[seq].size;
    return writes[seq].result;
}

static void complete(struct ss_slcan *p, unsigned seq, uint64_t attachment, const char *expected)
{
    assert(writes[seq].attachment == attachment && writes[seq].size == strlen(expected));
    assert(!memcmp(writes[seq].bytes, expected, strlen(expected)));
    writes[seq].result = 1;
    assert(ss_slcan_result(p) == 1);
}

static uint64_t ticks;
uint64_t ss_counter_ticks(void) { return ++ticks; }
static struct ss_slcan ports[4];
static struct ss_can_frame frame;

static int read_event(uint64_t attachment, const char *bytes, size_t *offset)
{
    struct ss_usb_serial_buffer view = {
        .attachment = attachment, .data = (const uint8_t *)bytes, .bytes = strlen(bytes)
    };
    return ss_slcan_read(ports, 4, &view, offset, &frame);
}

static int receive(uint64_t attachment, const char *bytes)
{
    size_t offset = 0;
    int result = read_event(attachment, bytes, &offset);
    assert(offset == strlen(bytes));
    return result;
}

int main(void)
{
    struct ss_can_config config = {.bitrate = 500000};
    for (unsigned i = 0; i < 4; ++i) {
        config.listen_only = i == 3;
        assert(ss_slcan_open(&ports[i], 11 + i, &config, i + 1) == 1);
    }
    assert(!ss_slcan_result(ports) && !ss_slcan_close(ports, 5));
    complete(ports + 3, 4, 14, "C\rS6\rL\r");
    complete(ports + 2, 3, 13, "C\rS6\rO\r");
    complete(ports + 1, 2, 12, "C\rS6\rO\r");
    complete(ports, 1, 11, "C\rS6\rO\r");

    assert(!receive(11, "t1002"));
    assert(!receive(12, "T1ff"));
    assert(!receive(13, "r123"));
    assert(!receive(14, "R0001"));
    assert(receive(15, "bad\r") == 0);
    assert(receive(14, "23458\r") == 1 && frame.flags == (SS_CAN_RTR | SS_CAN_EXTENDED));
    assert(frame.ticks == 1 && !frame.sequence && frame.source == SS_CAN_SLCAN_RX);
    assert(frame.id == 0x12345 && frame.length == 8);
    assert(ss_slcan_write(ports + 3, &frame, 5) == -1);
    assert(ss_slcan_write(ports + 2, &frame, 5) == 1);
    complete(ports + 2, 5, 13, "R000123458\r");
    assert(receive(13, "4\r") == 1 && frame.flags == SS_CAN_RTR && frame.id == 0x123);
    assert(ss_slcan_write(ports + 2, &frame, 6) == 1);
    complete(ports + 2, 6, 13, "r1234\r");
    assert(receive(12, "fffff80123456789abcdefEA5F\r") == 1);
    assert(frame.flags == SS_CAN_EXTENDED && frame.id == 0x1fffffff && frame.length == 8);
    assert(ss_slcan_write(ports + 1, &frame, 7) == 1);
    complete(ports + 1, 7, 12, "T1FFFFFFF80123456789ABCDEF\r");
    assert(receive(11, "1133\r") == 1 && !frame.flags && frame.data[1] == 0x33);
    assert(ss_slcan_write(ports, &frame, 8) == 1);
    complete(ports, 8, 11, "t10021133\r");

    size_t offset = 0;
    const char *stream = "\rz\rZ\r\at8000\rt1110EA60\rt2221g4\r"
                         "T00000000811223344556677880000t1230\rt0200\r";
    const int events[] = {2, 2, 2, -2, -1, -1, -1, -1, 1, 0};
    for (unsigned i = 0; i < sizeof events / sizeof *events; ++i)
        assert(read_event(11, stream, &offset) == events[i]);
    assert(frame.ticks == 5 && frame.sequence == 1 && !frame.dropped && !frame.controller_overflow);
    assert(frame.id == 0x20 && frame.length == 0 && offset == strlen(stream));

    frame.flags = SS_CAN_FD;
    assert(ss_slcan_write(ports, &frame, 9) == -1);
    assert(!receive(11, "t345"));
    assert(ss_slcan_close(ports, 9) == 1);
    assert(ss_slcan_open(ports, 15, &config, 10) == 0);
    writes[9].result = -1;
    assert(ss_slcan_result(ports) == -1);
    ports[0] = (struct ss_slcan){0};
    config.data_bitrate = 2000000;
    assert(ss_slcan_open(ports, 15, &config, 10) == -1);
    config = (struct ss_can_config){.bitrate = 125000};
    assert(ss_slcan_open(ports, 15, &config, 10) == 1);
    complete(ports, 10, 15, "C\rS4\rO\r");
    assert(receive(11, "0\r") == 0 && receive(15, "0\r") == -1);
    assert(receive(15, "t1230\r") == 1 && frame.id == 0x123);
    assert(ss_slcan_close(ports, 11) == 1);
    complete(ports, 11, 15, "C\r");
    assert(ss_slcan_write(ports, &frame, 12) == -1);
    /* An adapter holding t1232ABC could interpret the next C as frame data. */
    frame = (struct ss_can_frame){.id=0x123, .length=2, .data={0xab,0xcd}};
    assert(ss_slcan_write(ports + 1, &frame, 12) == 1);
    assert(writes[12].size == 10 && !memcmp(writes[12].bytes, "t1232ABCD\r", 10));
    writes[12].size = 8;
    writes[12].result = 2;
    assert(ss_slcan_result(ports + 1) == 2);
    assert(ss_slcan_open(ports + 1, 12, &config, 13) == -1);
    assert(ss_slcan_close(ports + 1, 13) == -1);
    assert(ss_slcan_write(ports + 1, &frame, 13) == -1 && !writes[13].bytes);
    /* The caller resets the adapter's parser out of band. */
    ports[1] = (struct ss_slcan){0};
    assert(ss_slcan_open(ports + 1, 12, &config, 13) == 1);
    complete(ports + 1, 13, 12, "C\rS4\rO\r");
    puts("SLCAN four-port serial model passed");
}
