#ifndef SUNSTONE_AIC8800_DISPATCH_H
#define SUNSTONE_AIC8800_DISPATCH_H
#include "aic8800_sdio_transport.h"
#include "aic8800_wifi.h"
#include "aic8800_data.h"
#define AIC8800_DISPATCH_EVENTS 4u
#define AIC8800_DISPATCH_RECORDS 4u
#define AIC8800_DISPATCH_RECORD_BYTES 4096u
#define AIC8800_DISPATCH_RECENT 8u
struct aic8800_dispatch_event {
    uint64_t sequence,generation;
    enum aic8800_dispatch_event_kind kind;
    union {
        struct aic8800_wifi_scan_result scan;
        struct aic8800_wifi_station_event station;
    } metadata;
    uint16_t bytes;
    uint8_t payload[AIC8800_DATA_ETHERNET_BYTES];
};
struct aic8800_dispatch_record {
    uint64_t sequence,generation;
    enum aic8800_dispatch_record_kind kind;
    uint16_t message_id,bytes;
    uint8_t transport_type,has_message,truncated;
    uint8_t payload[AIC8800_DISPATCH_RECORD_BYTES];
};
struct aic8800_dispatch {
    struct aic8800_sdio_transport *transport;
    struct aic8800_dispatch_event events[AIC8800_DISPATCH_EVENTS];
    struct aic8800_dispatch_record records[AIC8800_DISPATCH_RECORDS];
    uint64_t next_sequence,retired_records,discarded_diagnostics,unclaimed_scan_results;
    uint16_t recent_ids[AIC8800_DISPATCH_RECENT];
    uint32_t recent_count;
    unsigned event_head,event_count,record_head,record_count;
    uint16_t fault_line;
    uint8_t initialized,faulted;
};
/* Passive FIFO sink attached to a runtime transport. The transport's single
 * receive loop pushes scan/station/EAPOL events and unclaimed diagnostics
 * directly into these queues, pausing on a full event queue until take_event
 * frees a slot. */
int aic8800_dispatch_init(struct aic8800_dispatch *,struct aic8800_sdio_transport *);
void aic8800_dispatch_poll(struct aic8800_dispatch *);
int aic8800_dispatch_push_event(struct aic8800_dispatch *,enum aic8800_dispatch_event_kind,uint64_t generation,
    const void *meta,const uint8_t *payload,size_t bytes);
int aic8800_dispatch_push_record(struct aic8800_dispatch *,enum aic8800_dispatch_record_kind,uint64_t generation,
    uint8_t transport_type,uint8_t has_message,uint16_t message_id,const uint8_t *record,size_t record_bytes);
int aic8800_dispatch_take_event(struct aic8800_dispatch *,struct aic8800_dispatch_event *);
int aic8800_dispatch_take_record(struct aic8800_dispatch *,struct aic8800_dispatch_record *);
#endif
