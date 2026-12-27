#include "sunstone_app.h"
#include "sunstone_slcan.h"

enum { CLOSED, OPEN, UNCERTAIN };

/* Each USB write borrows this slot's tx bytes until the caller takes its
 * result. Other attachments can send and receive during that interval. */
static int submit(struct ss_slcan *p, uint64_t attachment, uint64_t sequence, unsigned size)
{
    int result = ss_usb_serial_write_to(attachment, sequence, p->tx, size);
    if (result == 1) {
        p->sequence = sequence;
        p->tx_size = size;
    }
    return result;
}

int ss_slcan_open(struct ss_slcan *p, uint64_t attachment,
                  const struct ss_can_config *config, uint64_t sequence)
{
    static const uint32_t rates[] = {
        10000, 20000, 50000, 100000, 125000, 250000, 500000, 800000, 1000000
    };
    if (!p || !attachment || !sequence || !config || config->data_bitrate) return -1;
    if (p->sequence) return 0;
    if (p->state != CLOSED) return -1;
    unsigned speed = 0;
    while (speed < sizeof rates / sizeof *rates && rates[speed] != config->bitrate) ++speed;
    if (speed == sizeof rates / sizeof *rates) return -1;
    const uint8_t setup[] = {'C', '\r', 'S', '0' + speed, '\r', config->listen_only ? 'L' : 'O', '\r'};
    for (unsigned i = 0; i < sizeof setup; ++i) p->tx[i] = setup[i];
    int result = submit(p, attachment, sequence, sizeof setup);
    if (result == 1) {
        p->attachment = attachment;
        p->state = OPEN;
        p->listen_only = !!config->listen_only;
        p->rx_size = 0;
        p->rx_sequence = 0;
    }
    return result;
}

int ss_slcan_close(struct ss_slcan *p, uint64_t sequence)
{
    if (!p || !sequence || !p->attachment) return -1;
    if (p->sequence) return 0;
    if (p->state != OPEN) return -1;
    p->tx[0] = 'C';
    p->tx[1] = '\r';
    int result = submit(p, p->attachment, sequence, 2);
    if (result == 1) p->state = CLOSED;
    return result;
}

int ss_slcan_write(struct ss_slcan *p, const struct ss_can_frame *f, uint64_t sequence)
{
    static const char hex[] = "0123456789ABCDEF";
    if (!p || !sequence || !ss_can_valid_tx(f, 0)) return -1;
    if (p->sequence) return 0;
    if (p->state != OPEN || p->listen_only) return -1;
    int ext = f->flags & SS_CAN_EXTENDED, remote = f->flags & SS_CAN_RTR;
    unsigned n = 0;
    p->tx[n++] = remote ? (ext ? 'R' : 'r') : (ext ? 'T' : 't');
    for (int shift = ext ? 28 : 8; shift >= 0; shift -= 4)
        p->tx[n++] = hex[(f->id >> shift) & 15];
    p->tx[n++] = '0' + f->length;
    if (!remote) {
        for (unsigned i = 0; i < f->length; ++i) {
            p->tx[n++] = hex[f->data[i] >> 4];
            p->tx[n++] = hex[f->data[i] & 15];
        }
    }
    p->tx[n++] = '\r';
    return submit(p, p->attachment, sequence, n);
}

int ss_slcan_result(struct ss_slcan *p)
{
    if (!p || !p->sequence) return -1;
    size_t actual;
    int result = ss_usb_serial_write_result(p->sequence, &actual);
    if (!result) return 0;
    p->sequence = 0;
    if (result == 1 && actual == p->tx_size) return 1;
    /* Even the C and CR sent by open can complete a partial frame. */
    p->state = UNCERTAIN;
    return result == 2 ? 2 : -1;
}

static int decode(const uint8_t *line, unsigned n, struct ss_can_frame *frame)
{
    if (!n || (n == 1 && (*line == 'z' || *line == 'Z'))) return 2;
    struct ss_can_frame f = {0};
    switch (*line) {
    case 't': break;
    case 'T': f.flags = SS_CAN_EXTENDED; break;
    case 'r': f.flags = SS_CAN_RTR; break;
    case 'R': f.flags = SS_CAN_RTR | SS_CAN_EXTENDED; break;
    default: return -1;
    }
    unsigned dlc = f.flags & SS_CAN_EXTENDED ? 9 : 4;
    if (n <= dlc || line[dlc] < '0' || line[dlc] > '8') return -1;
    f.length = line[dlc] - '0';
    unsigned end = dlc + 1 + (f.flags & SS_CAN_RTR ? 0 : 2 * f.length);
    if (n != end && n != end + 4) return -1;
    unsigned timestamp = 0;
    for (unsigned i = 1; i < n; ++i) {
        unsigned c = line[i], value;
        if (c >= '0' && c <= '9') value = c - '0';
        else if (c >= 'A' && c <= 'F') value = c - 'A' + 10;
        else if (c >= 'a' && c <= 'f') value = c - 'a' + 10;
        else return -1;
        if (i < dlc) f.id = 16 * f.id + value;
        else if (i >= end) timestamp = 16 * timestamp + value;
        else if (i > dlc) {
            unsigned byte = (i - dlc - 1) / 2;
            f.data[byte] = 16 * f.data[byte] + value;
        }
    }
    /* LAWICEL timestamps count milliseconds modulo one minute. */
    if (timestamp >= 60000 || !ss_can_valid_tx(&f, 0)) return -1;
    *frame = f;
    return 1;
}

int ss_slcan_read(struct ss_slcan *ports, size_t count, const struct ss_usb_serial_buffer *view,
                  size_t *offset, struct ss_can_frame *frame)
{
    if (!ports || !view || !view->attachment || !view->data || !frame ||
        !offset || *offset > view->bytes) return -1;
    size_t i = 0;
    while (i < count && ports[i].attachment != view->attachment) ++i;
    if (i == count) {
        *offset = view->bytes;
        return 0;
    }
    struct ss_slcan *p = &ports[i];
    while (*offset < view->bytes) {
        uint8_t c = view->data[(*offset)++];
        if (c == '\r' || c == '\a') {
            unsigned n = p->rx_size;
            p->rx_size = 0;
            if (c == '\a') return -2;
            int result = n > sizeof p->rx ? -1 : decode(p->rx, n, frame);
            if (result == 1) {
                frame->source = SS_CAN_SLCAN_RX;
                frame->ticks = ss_counter_ticks();
                frame->sequence = p->rx_sequence++;
            }
            return result;
        }
        /* Hold the overflow marker through the terminator so the suffix
         * of a long line cannot pass as a new frame. */
        if (p->rx_size < sizeof p->rx) p->rx[p->rx_size++] = c;
        else p->rx_size = sizeof p->rx + 1;
    }
    return 0;
}
