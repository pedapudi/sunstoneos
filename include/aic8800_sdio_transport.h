#ifndef SUNSTONE_AIC8800_SDIO_TRANSPORT_H
#define SUNSTONE_AIC8800_SDIO_TRANSPORT_H
#include "sdio_card.h"
#include "aic8800_sdio_codec.h"
#include "radio_timeline.h"

/* The largest function-1 block-mode receive report. Status values 1..112 count
 * 512-byte blocks; 113..127 select byte mode or the function-2 encoding. */
#define AIC8800_TRANSPORT_RX_BYTES (112u * 512u)
#define AIC8800_TRANSPORT_TX_BYTES 1536u
struct aic8800_firmware;
struct aic8800_runtime;
struct aic8800_wifi;
struct aic8800_data;
struct aic8800_security;
struct aic8800_supplicant;
struct aic8800_data_result;
struct aic8800_data_frame;
struct aic8800_wifi_scan_result;
struct aic8800_wifi_target;
struct aic8800_wifi_station_event;
struct aic8800_wifi_scan_summary;

enum aic8800_transport_variant { AIC8800_TRANSPORT_D80_BOOTSTRAP = 1 };
enum aic8800_transport_pad { AIC8800_PAD_KEEP = 1, AIC8800_PAD_WRITE_80 };
enum aic8800_transport_state { AIC8800_TRANSPORT_NEW, AIC8800_TRANSPORT_SETUP,
    AIC8800_TRANSPORT_READY, AIC8800_TRANSPORT_IDENTITY,
    AIC8800_TRANSPORT_COMPLETE, AIC8800_TRANSPORT_FAULT,
    AIC8800_TRANSPORT_FIRMWARE, AIC8800_TRANSPORT_START_CONFIRMED,
    AIC8800_TRANSPORT_RUNTIME };
enum aic8800_transport_error { AIC8800_TRANSPORT_NO_ERROR,
    AIC8800_TRANSPORT_HOST_ERROR, AIC8800_TRANSPORT_TIMEOUT,
    AIC8800_TRANSPORT_SETUP_ERROR, AIC8800_TRANSPORT_RX_BOUNDS,
    AIC8800_TRANSPORT_UNSUPPORTED_IRQ, AIC8800_TRANSPORT_MESSAGE_ERROR,
    AIC8800_TRANSPORT_FIRMWARE_ERROR, AIC8800_TRANSPORT_RUNTIME_ERROR, AIC8800_TRANSPORT_WIFI_ERROR, AIC8800_TRANSPORT_DATA_ERROR };
struct aic8800_transport_config {
    enum aic8800_transport_variant variant; /* Explicit source protocol choice. */
    enum aic8800_transport_pad pad; /* Source's conditional function-0 F1 write. */
    uint64_t ticks_per_ms, command_timeout, poll_interval;
};
struct aic8800_identity_admission {
    /* Explicit authorization for the fixed bootstrap write, not evidence that
     * it already happened. The nonzero record identifies the caller's admission;
     * address/value must be 0x40500058/0x40. The transport performs this write,
     * conditional pad restore/settle, then both identity reads.
     * Caller attests awake bootstrap state, no outstanding debug operations or
     * stale confirmations, and continuous exclusive ownership for this lifetime.
     * A reset, power change, or ownership loss invalidates admission; dispose
     * externally after quiescence, never clear/reinitialize an owned object.
     */
    uint64_t record;
    uint32_t address, value;
    uint8_t awake, no_outstanding_debug_operations;
};
/* The most chip buffers in use at which a data frame may still go (aic8800_sdio_transport.c, data flow control): the
 * frames one A-MPDU carries (the 64-frame block-ack window), so the chip can fill an aggregate while a reply waits behind
 * at most that many. In the firmware ceiling runs 1796858714874382612-42528839, 1796859109526203886-0eb940be and
 * 1796859310471302682-8f8cb0ea (docs/designs/network-stack.md, Q) a cap of 16 sent 16,900 frames a second (203 Mbit/s)
 * with a p99 of 32 ms from a transfer's end to the peer, 64 sent 21,900 (259 Mbit/s) at 22 ms, and no cap 27,900
 * (335 Mbit/s) at 29 ms: 16 cost a fifth of the send rate against 64 and bought no latency. */
#define AIC8800_FRAME_CAP 64u
/* How long a data frame held for buffers waits before the stall probe runs: well beyond any round trip measured on the
 * board (idle ping p50 6 ms, max 40 ms), within which a chip that is sending frees buffers as the peer acknowledges. */
#define AIC8800_PROBE_AFTER_MS 100u
struct aic8800_sdio_transport {
    struct sdio_card *card;
    struct aic8800_firmware *firmware;
    struct aic8800_runtime *runtime;
    struct aic8800_wifi *wifi;
    struct aic8800_data *data;
    struct aic8800_security *security;
    struct aic8800_supplicant *supplicant;
    struct aic8800_transport_config config;
    struct aic8800_identity_admission admission;
    struct sunxi_sdio_result last_result;
    struct aic8800_sdio_response confirmations[2], unrelated, setup_confirmation;
    struct aic8800_radio_identity identity;
    enum aic8800_transport_state state;
    enum aic8800_transport_error error;
    enum aic8800_codec_result codec_result;
    uint64_t deadline, wait_until, enable_deadline;
    uint64_t completed_transfers; /* Owner-only successful nonempty CMD53 count. */
    /* Owner-only saturating count of calls that changed worker state, admitted
     * or completed a host request, or advanced the receive cursor. */
    uint64_t progress;
    size_t rx_bytes, cursor, tx_bytes;
    uint16_t prior_block_bytes;
    const void *receive_owner;
    size_t receive_owner_bytes;
    uint8_t data_tx, security_tx;
    uint16_t fail_site; /* AIC8800_SITE of the first fault, for the record */
    uint8_t initialized, entered, pending, phase, expected, have[2], held, setup_confirmed,irq_wait;
    /* The last receive status read was empty, so the card's interrupt was down then and its next record will set the
     * controller's latch. After a nonempty one the card may still hold its interrupt raised for a further record,
     * and the latch, acknowledged before that read, does not set again: only another status read finds it. */
    uint8_t rx_idle;
    /* Receive status reads the card's interrupt did not prompt (aic8800_sdio_transport.c, after a data write): unlatched
     * counts the reads made after a data write with no interrupt latched, those that found records waiting, and the most
     * blocks one found. unlatched_read marks the read in flight as one. */
    struct { uint32_t reads, found; uint8_t blocks_max; } unlatched;
    uint8_t unlatched_read, rx_status_flags;
    /* The radio's event timeline (radio_timeline.h), when the owner keeps one; NULL logs nothing. */
    struct radio_timeline *timeline;
    uint8_t prior_enable, prior_irq, prior_function_irq, raw_rx_status, byte_length;
    /* Since the last command write, for the record's transport trace (include/aic8800_fault_site.h). tx_at: the host
     * clock when that write completed. rx_kind: command responses, data, data confirmations, prints and others. */
    uint64_t trace_tx_at;
    uint16_t trace_tx_id, trace_rx_records, trace_rx_last_id;
    /* The slowest security confirmation accepted so far: its request's message id and ms from that write. */
    uint16_t trace_slow_id, trace_slow_ms;
    uint8_t trace_tx_flags, trace_credit, trace_rx_kind[4], trace_rx_aggregates, trace_status_reads;
    /* The Wi-Fi worker as the last record reached it: bits 3:0 its state, 4 a station event held, 5 it took the
     * record (aic8800_wifi_takes), 7 set once a record reached it; and its phase. */
    uint8_t trace_parse_wifi, trace_parse_phase;
    /* The last flow-control reading a data frame took, as read, and the chip's capacity, its first reading once the
     * runtime started (aic8800_sdio_transport.c, data flow control); and, after a
     * reading that held the frame back, the host clock at which to read again unless a received record comes first
     * (aic8800_sdio_transport.c, CREDIT). */
    uint8_t credit_read, credit_pool;
    uint64_t credit_until;
    /* Measurement over an interval, which the owner's sampler takes and clears (apps/board/radio.c sample_follow):
     * every flow-control reading (the chip's free buffers, which receive frames not yet read hold as well as the host's
     * own frames) as a count, sum, minimum and histogram; and the receive status reads, those that found records
     * waiting, and the blocks waiting, summed and the most. */
    struct aic8800_transport_sample { uint32_t credit_reads, credit_sum, status_reads, status_found, status_blocks;
        uint16_t credit_hist[128]; uint8_t credit_min, status_blocks_max; } sample;
    /* The chip's drain while full (aic8800_sdio_transport.c, CREDIT): at is the host clock of the last reading that
     * held a frame at the frame cap and value that reading; freed and ticks are the buffers the next reading found
     * freed and the time between them, the last such interval that freed any. */
    struct { uint64_t at, ticks; uint8_t value, freed; } drain;
    /* Data flow control as it went, for the record (a733_radio_flow): readings taken for data frames, readings that held
     * a frame at the reserve or at the frame cap, frames dropped at their deadline, the lowest reading, the last decision
     * (0 sent, 1 reserve, 2 cap), the buffers in use at the last reading and the most, the longest one frame waited
     * (host ticks), and whether a record arrived while the current frame was held. */
    struct {
        uint32_t reads, holds_reserve, holds_cap, expired;
        uint8_t credit_min, reason, used, used_max, rx_since_hold;
        uint16_t hold_polls; /* readings at the reserve since the held frame was first held, for the back-off */
        uint64_t hold_since, hold_max;
    } flow;
    /* The stall probe (aic8800_sdio_transport.c, CREDIT): once per transport, when a data frame has been held for
     * buffers (at the reserve or the frame cap) for AIC8800_PROBE_AFTER_MS. Function 1
     * registers 1 to 4 before and after the wake request, the reads the wake took, and flags: 1 ran, 2 the chip
     * cleared the wake request, 4 the firmware answered the liveness request that follows. stage: 0 not run, 1 reading
     * before, 2 waking, 3 reading after, 4 done. */
    struct { uint8_t stage, index, before[4], after[4], wake_reads, flags, answer; } probe;
    /* Set by the owner: data flow control as it was at run 2ce0ccea (the last upload of 4 MiB that completed), for a
     * comparison with the current one in one image. A data frame goes whenever the chip's free count is above the
     * reserve; no frame cap. probe.answer: the stall
     * probe's answer, as its index in the Wi-Fi worker's answers plus one (0 none asked). */
    uint8_t flow_reference;
    /* The host-awake handshake (aic8800_sdio_transport.c, power control): whether the runtime's start sequence is still
     * running, whether the host has let the chip sleep, a
     * received record since, the wake's reads and writes so far and the phase it resumes; function 1 register 1 as
     * last read by the setup wake and by the runtime's start; the host clock of the last bus transfer; and counts of
     * sleeps, wakes and wakes whose request the chip did not clear. */
    struct { uint8_t starting, asleep, received, reads, writes, resume, setup_awake, runtime_awake;
        uint64_t active_at; uint32_t sleeps, wakes, missed; } power;
    /* Function 1 register 1 as read after a receive status with bit 7 (the chip's soft interrupt), less bit 0, to
     * write back (aicwf_sdio.c aicwf_sdio_hal_irqhandler). */
    uint8_t soft_pending;
    /* CMD53 buffers, whole 64-byte lines each: descriptor DMA reaches them and cache maintenance covers them. */
    _Alignas(64) uint8_t tx[AIC8800_TRANSPORT_TX_BYTES];
    _Alignas(64) uint8_t rx[AIC8800_TRANSPORT_RX_BYTES];
};
_Static_assert(AIC8800_TRANSPORT_TX_BYTES%64u==0&&AIC8800_TRANSPORT_RX_BYTES%64u==0,"CMD53 buffers are whole cache lines");

/* Single serialized owner, no reentry/concurrent ISR. Storage must be zero
 * before first use; later init is refused. Config/card/host/transport must not
 * overlap. Caller owns the entire card/host and retains them, callback context,
 * and all buffers until external disposal, including after uncertain failure.
 * Context storage must not alias transport/card; its extent is caller-owned.
 * Requires real completed enumeration, c8a1:0182 function 2 (I/O runs on function 1) and at least two
 * functions, >=512-byte block capability, multi-block support, prepared host.
 * IDs only validate compatibility with the explicit variant, never firmware.
 */
/* Why init would refuse, as a bit mask by group (see the definition); zero when it would not. */
unsigned aic8800_transport_init_refusals(const struct aic8800_sdio_transport *, const struct sdio_card *,
    const struct aic8800_transport_config *);
int aic8800_transport_init(struct aic8800_sdio_transport *, struct sdio_card *,
                          const struct aic8800_transport_config *);
/* Pure admission. Setup owns F1 block/enable, source pad/byte-mode settings and
 * card IRQ enable bits for functions 1/2. GIC delivery remains disabled.
 * Other IOEx/IEN bits survive read-modify-write. No automatic rollback exists.
 */
int aic8800_transport_setup(struct aic8800_sdio_transport *, uint64_t deadline);
/* Pure admission, once only. Requires READY and explicit authorization above.
 * Poll executes the fixed memory write and conditional F0 F1=0 pad restore,
 * waits >=1 ms after restoring, then performs two address-correlated reads.
 * Write completion is an exact-layout CFM matched by ID, not echoed field values.
 * No firmware choice/upload or arbitrary memory-write API.
 */
int aic8800_transport_read_identity(struct aic8800_sdio_transport *,
                                  const struct aic8800_identity_admission *, uint64_t deadline);
/* Privileged firmware engine handoff after COMPLETE identity, once only, under
 * the same clean, awake, exclusive bootstrap lifetime. No raw command API is
 * exposed. Engine and immutable borrowed blobs cannot alias transport/card/host.
 * Both objects retain ownership through START_CONFIRMED or fault; this state
 * is not normal Wi-Fi/HCI readiness. Binding events remain consumer-owned work.
 */
int aic8800_transport_load_firmware(struct aic8800_sdio_transport *,
                                  struct aic8800_firmware *, uint64_t deadline);
/* Attach a zero-initialized runtime after START_CONFIRMED under uninterrupted
 * power/reset and exclusive ownership. Imports any retained early challenge.
 * The lease deadline bounds ongoing receive, including consumer backpressure.
 * There are no arbitrary application commands or implicit Wi-Fi/HCI readiness.
 */
int aic8800_transport_start_runtime(struct aic8800_sdio_transport *,
                                  struct aic8800_runtime *, uint64_t deadline);
/* Lease extension with one bounded clock observation, only between aggregates,
 * with no pending controller request, held record, or unfinished binding action.
 * Caller reaffirms continued awake platform ownership. Expired leases cannot be
 * revived: renewal checks the old deadline against the shared clock.
 */
int aic8800_transport_renew_runtime(struct aic8800_sdio_transport *, uint64_t deadline);
/* Normal D80 management initialization, then separately admitted passive scan.
 * Both admissions require idle runtime ownership and a deadline within its lease.
 * A late binding challenge runs before the next Wi-Fi command; an outstanding
 * Wi-Fi confirmation is drained first. No RF permission follows from these APIs.
 */
int aic8800_transport_start_wifi(struct aic8800_sdio_transport *, struct aic8800_wifi *, uint64_t deadline);
int aic8800_transport_scan(struct aic8800_sdio_transport *, uint64_t deadline);
/* Active association requires independent caller authority and observed-beacon
 * evidence in the copied target. No credentials or network-ready state exist.
 * Command acceptance, association and security completion are distinct. */
int aic8800_transport_connect(struct aic8800_sdio_transport *, const struct aic8800_wifi_target *, uint64_t deadline);
int aic8800_transport_disconnect(struct aic8800_sdio_transport *, uint16_t reason, uint64_t deadline);
/* Event/payload view remains valid until generic consume, which acknowledges
 * ownership only. It does not authenticate WPA or authorize network data. */
int aic8800_transport_peek_station(const struct aic8800_sdio_transport *, struct aic8800_wifi_station_event *);
/* Scan view is valid until generic consume. Copy before asynchronous use.
 * Summary take acknowledges completion and permits the next scan; it requires
 * a drained aggregate. No request/result is overwritten without consumption. */
int aic8800_transport_peek_scan(const struct aic8800_sdio_transport *, struct aic8800_wifi_scan_result *);
int aic8800_transport_take_scan(struct aic8800_sdio_transport *, struct aic8800_wifi_scan_summary *);
/* Attach a fresh packet worker to the same serialized runtime. No network
 * readiness follows. Open-port admission requires an explicit caller record and
 * lasts only for the current open association. WPA remains EAPOL-only.
 * Send copies a 14..1514-byte Ethernet frame into the data worker, whose request
 * buffer CMD53 then borrows through completion or fault. One TX and one RX are retained;
 * ordinary TX completion means bus transfer only. EAPOL additionally waits for
 * firmware status; its ACK bit is reported separately from transfer completion.
 * Pending TX excludes connect/disconnect/lease renewal. Unsolicited link loss
 * faults the owner and retains uncertain TX. No automatic retry/disposal.
 */
int aic8800_transport_start_data(struct aic8800_sdio_transport *, struct aic8800_data *);
int aic8800_transport_authorize_open_data(struct aic8800_sdio_transport *, uint64_t record);
int aic8800_transport_send_data(struct aic8800_sdio_transport *, const uint8_t *ethernet, size_t, uint64_t deadline);
/* As aic8800_transport_send_data; ahead puts an ordinary frame in front of the data frames packed and not yet lent. */
int aic8800_transport_send_data_ahead(struct aic8800_sdio_transport *, const uint8_t *ethernet, size_t, int ahead,
    uint64_t deadline);
/* As aic8800_transport_send_data_ahead, in access category ac (aic8800_data_send_class). */
int aic8800_transport_send_data_class(struct aic8800_sdio_transport *,const uint8_t *,size_t,int ahead,unsigned ac,uint64_t);
int aic8800_transport_take_data_result(struct aic8800_sdio_transport *, struct aic8800_data_result *);
/* In-place sending (aic8800_data_reserve and aic8800_data_commit) for the owner's network stack, with the gates of
 * aic8800_transport_send_data_class except an idle transport: room is 0 before the supplicant authorizes the port.
 * The commit's frame leaves by deadline or is dropped (aic8800_data_expire). Flush starts the packed frames' transfer
 * at once when the transport is between steps; otherwise its next step takes them. */
unsigned aic8800_transport_data_room(const struct aic8800_sdio_transport *);
uint8_t *aic8800_transport_data_reserve(struct aic8800_sdio_transport *, size_t bytes);
int aic8800_transport_data_commit(struct aic8800_sdio_transport *, size_t bytes, unsigned ac, uint64_t deadline);
void aic8800_transport_data_flush(struct aic8800_sdio_transport *);
/* Copy RX before generic consume; generation identifies its association. This
 * view remains inspectable after FAULT, but grants no current send authority. */
int aic8800_transport_peek_data(const struct aic8800_sdio_transport *, struct aic8800_data_frame *);
#ifdef SUNSTONE_AIC8800_RSN
/* Real BSD RSN adapter build only. One initialized security worker and supplicant
 * attach to an associated data owner. PMK/observed RSN/entropy are supplied via
 * supplicant init; no generic key or secure-port API is exposed. Explicit
 * retirement confirms port close and all deletes before detachment. */
int aic8800_transport_start_security(struct aic8800_sdio_transport *,struct aic8800_security *,struct aic8800_supplicant *,uint64_t);
int aic8800_transport_retire_security(struct aic8800_sdio_transport *,uint64_t);
int aic8800_transport_finish_security(struct aic8800_sdio_transport *);
#endif
/* At most one host step, one next admission, or one record parse per call.
 * Deadlines continue while unrelated-message backpressure blocks receive reuse.
 * A call that only waits (a pending host step without progress, a poll interval,
 * held backpressure) leaves `progress` unchanged; owners may repeat calls while
 * it advances and must yield when it does not.
 */
void aic8800_transport_poll(struct aic8800_sdio_transport *);
/* The owner woke for the radio's interrupt with no request in flight: read the card's interrupt before the pass. */
void aic8800_transport_card_interrupt(struct aic8800_sdio_transport *);
/* Sole-owner event planning. Deadlines retain the declared command-credit and
 * IOREADY cadence and settling intervals; a data frame refused for credit waits
 * for a received record or one bus frame time; an empty receive status waits for
 * function interrupt 16 when the host has an admitted event binding. */
int aic8800_transport_event_work(const struct aic8800_sdio_transport *,uint64_t now);
uint64_t aic8800_transport_event_deadline(const struct aic8800_sdio_transport *,uint64_t now);
/* Borrowed view valid until consume or external disposal. Copy before retaining
 * asynchronous work. Peek works after FAULT; consume refuses in FAULT. Output
 * must not alias transport/card/host, runtime, Wi-Fi worker, receive owner,
 * firmware or immutable blobs. Peek makes no callbacks or hardware accesses.
 * Consume observes the existing monotonic counter before and after retirement,
 * under the reentry guard. An admission failure preserves the held record;
 * a late completion faults with the already retired state retained. Neither
 * operation issues a peripheral command or copies the receive buffer.
 */
int aic8800_transport_peek(const struct aic8800_sdio_transport *, struct aic8800_sdio_response *);
int aic8800_transport_consume(struct aic8800_sdio_transport *);
/* Exclusive native dispatcher admission. The owner span stays pinned through
 * fault; no release/reinitialization exists. Legacy poll/consume stop advancing
 * after adoption. Command admission remains serialized by the same worker.
 * Views name the current record and expire on owned retirement/consumption. */
int aic8800_transport_claim_receive(struct aic8800_sdio_transport *,const void *,size_t);
void aic8800_transport_poll_receive(struct aic8800_sdio_transport *,const void *);
/* Like aic8800_transport_poll_receive, but drains consecutive non-EAPOL data
 * records directly out of the RX aggregate via cb under one entry/exit clock
 * observation. Returns 0 on success, -1 if cb returned 0. */
int aic8800_transport_poll_data(struct aic8800_sdio_transport *,const void *owner,
    int (*cb)(void *,const struct aic8800_data_frame *,int,int),void *ctx);
int aic8800_transport_receive_view(const struct aic8800_sdio_transport *,const void *,const uint8_t **,size_t *);
int aic8800_transport_retire_record(struct aic8800_sdio_transport *,const void *,const uint8_t *,size_t);
int aic8800_transport_consume_receive(struct aic8800_sdio_transport *,const void *);
void aic8800_transport_fault_receive(struct aic8800_sdio_transport *,const void *);
/* Serialized owner query for a drained runtime/data boundary. No authority or
 * deadline extension; permits session attachment to retry transient activity
 * before consuming supplicant or socket-service private storage. */
int aic8800_transport_attachment_ready(const struct aic8800_sdio_transport *);
#endif
