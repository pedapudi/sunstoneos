/* Passive event and diagnostic FIFO sink attached to the transport's single
 * receive loop (include/aic8800_dispatch.h). */
#include "sunstone_stack_callbacks.h"
#include "aic8800_dispatch.h"
#include "a733_range.h"
#include <string.h>
_Static_assert(AIC8800_WIFI_FRAME_BYTES <= AIC8800_DATA_ETHERNET_BYTES, "scan frame fits event payload");
static void inc_sat(uint64_t *v) { if (*v != UINT64_MAX) ++*v; }
static int next_seq(struct aic8800_dispatch *d, uint64_t *out)
{ if (d->next_sequence == UINT64_MAX) { d->faulted = 1; return 0; } *out = ++d->next_sequence; return 1; }
static int event_full(const struct aic8800_dispatch *d) { return !d || d->event_count >= AIC8800_DISPATCH_EVENTS; }
int aic8800_dispatch_init(struct aic8800_dispatch *d, struct aic8800_sdio_transport *t)
{
    if (!a733_span_excl(d, sizeof(*d)) || !t || !t->initialized || d->initialized || t->dispatcher ||
        t->state != AIC8800_TRANSPORT_RUNTIME || t->pending || t->card->host->state != SUNXI_SDIO_READY ||
        !a733_ranges_disjoint_optional_second(d, sizeof(*d), t, sizeof(*t)) ||
        !a733_ranges_disjoint_optional_second(d, sizeof(*d), t->card, sizeof(*t->card)) ||
        !a733_ranges_disjoint_optional_second(d, sizeof(*d), t->card->host, sizeof(*t->card->host)))
        return 0;
    memset(d, 0, sizeof(*d));
    d->initialized = 1; d->transport = t; t->dispatcher = d;
    t->dispatch_event = SS_STACK_BIND(aic8800_sdio_transport.dispatch_event, aic8800_dispatch_push_event);
    t->dispatch_record = SS_STACK_BIND(aic8800_sdio_transport.dispatch_record, aic8800_dispatch_push_record);
    t->dispatch_event_full = SS_STACK_BIND(aic8800_sdio_transport.dispatch_event_full, event_full);
    return 1;
}
int aic8800_dispatch_push_event(struct aic8800_dispatch *d, enum aic8800_dispatch_event_kind kind, uint64_t generation,
    const void *meta, const uint8_t *payload, size_t bytes)
{
    if (!d || !d->initialized || d->faulted) return -1;
    if (d->event_count >= AIC8800_DISPATCH_EVENTS) return 0;
    if (bytes > sizeof(d->events[0].payload)) { d->faulted = 1; return -1; }
    uint64_t serial;
    if (!next_seq(d, &serial)) return -1;
    struct aic8800_dispatch_event *out = &d->events[(d->event_head + d->event_count) % AIC8800_DISPATCH_EVENTS];
    memset(out, 0, sizeof(*out));
    out->sequence = serial; out->generation = generation; out->kind = kind; out->bytes = (uint16_t)bytes;
    if (kind == AIC8800_DISPATCH_STATION && meta) {
        out->metadata.station = *(const struct aic8800_wifi_station_event *)meta;
        out->metadata.station.payload = NULL;
    } else if (kind == AIC8800_DISPATCH_SCAN && meta) {
        out->metadata.scan = *(const struct aic8800_wifi_scan_result *)meta;
        out->metadata.scan.frame = NULL;
    }
    if (bytes) memcpy(out->payload, payload, bytes);
    ++d->event_count; return 1;
}
int aic8800_dispatch_push_record(struct aic8800_dispatch *d, enum aic8800_dispatch_record_kind kind, uint64_t generation,
    uint8_t transport_type, uint8_t has_message, uint16_t message_id, const uint8_t *record, size_t record_bytes)
{
    if (!d || !d->initialized || d->faulted) return 0;
    if (record_bytes > AIC8800_TRANSPORT_RX_BYTES) { d->faulted = 1; return 0; }
    if (has_message && d->recent_count < UINT32_MAX)
        d->recent_ids[d->recent_count++ % AIC8800_DISPATCH_RECENT] = message_id;
    if (kind == AIC8800_DISPATCH_UNCLAIMED && has_message && message_id == 0x1004) inc_sat(&d->unclaimed_scan_results);
    inc_sat(&d->retired_records);
    if (d->record_count >= AIC8800_DISPATCH_RECORDS) { inc_sat(&d->discarded_diagnostics); return 1; }
    uint64_t serial;
    if (!next_seq(d, &serial)) return 0;
    struct aic8800_dispatch_record *out = &d->records[(d->record_head + d->record_count) % AIC8800_DISPATCH_RECORDS];
    size_t copy = record_bytes > sizeof(out->payload) ? sizeof(out->payload) : record_bytes;
    memset(out, 0, sizeof(*out));
    out->sequence = serial; out->generation = generation; out->kind = kind; out->bytes = (uint16_t)copy;
    out->truncated = copy < record_bytes; out->message_id = message_id; out->has_message = has_message;
    out->transport_type = transport_type;
    if (copy) memcpy(out->payload, record, copy);
    ++d->record_count; return 1;
}
void aic8800_dispatch_poll(struct aic8800_dispatch *d)
{
    if (!d || !d->initialized || d->faulted) return;
    aic8800_transport_poll(d->transport);
    if (d->transport->state == AIC8800_TRANSPORT_FAULT) d->faulted = 1;
}
int aic8800_dispatch_take_event(struct aic8800_dispatch *d, struct aic8800_dispatch_event *out)
{
    if (!d || !d->initialized || !d->event_count || !out) return 0;
    *out = d->events[d->event_head];
    memset(&d->events[d->event_head], 0, sizeof(*out));
    d->event_head = (d->event_head + 1u) % AIC8800_DISPATCH_EVENTS;
    --d->event_count;
    if (d->transport) d->transport->rx_paused = 0;
    return 1;
}
int aic8800_dispatch_take_record(struct aic8800_dispatch *d, struct aic8800_dispatch_record *out)
{
    if (!d || !d->initialized || !d->record_count || !out) return 0;
    *out = d->records[d->record_head];
    memset(&d->records[d->record_head], 0, sizeof(*out));
    d->record_head = (d->record_head + 1u) % AIC8800_DISPATCH_RECORDS;
    --d->record_count;
    return 1;
}
