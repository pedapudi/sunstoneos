#ifndef SUNSTONE_A733_RADIO_RESULT_H
#define SUNSTONE_A733_RADIO_RESULT_H
#include "a733_radio_platform.h"
#include "aic8800_fault_site.h"
#include "aic8800_address_trace.h"
#include "aic8800_wifi.h"
#include "radio_timeline.h"
/* The radio service's result: the stage it reached and the facts observed on
 * the way. The service keeps a report object; its scan list is allocated from
 * memory and grows with what the scan finds. A report encodes to a
 * little-endian record that begins with a fixed head, which gives the total
 * length, followed by one entry per access point. A host decoder
 * (tools/radio_result.py) reads the length from the head. Every field is a
 * copy; the record grants nothing. A later stage implies every earlier one. */
enum a733_radio_stage {
    A733_RADIO_STAGE_NONE, A733_RADIO_STAGE_RAILS_OBSERVED, A733_RADIO_STAGE_GUARD_PASSED,
    /* The numbers are stored in records and are not the order: identified comes before firmware. */
    A733_RADIO_STAGE_POWERED, A733_RADIO_STAGE_ENUMERATED, A733_RADIO_STAGE_FIRMWARE,
    A733_RADIO_STAGE_IDENTIFIED, A733_RADIO_STAGE_SCANNED, A733_RADIO_STAGE_ASSOCIATED
};
#define A733_RADIO_RESULT_MAGIC UINT64_C(0x3152444152333337) /* bytes "733RADR1" */
/* Version 3 adds the scan counts (head flags bit 10) and the RSN summary (bit 11); version 4 the address section (bit
 * 14); version 5 the data section (bit 15); version 6 the data stage's time split (bit 16); version 7 the radio owner's flow section (bit 17); version 8 the scan skips (bit 20); version 9 the event timeline (bit 23, radio_timeline.h), before the scan skips; version 10 grows the transport trace from 28 to 32 bytes (include/aic8800_fault_site.h). The image exports the version it writes as os_radio_result_version, and admission refuses an image whose version
 * the runner's decoder lacks. */
#define A733_RADIO_RESULT_VERSION 10u
/* Four supplies are observed (DCDC1, DCDC8, BLDO5, CLDO1); SDIO defines
 * function numbers 0 to 7. Both are protocol or topology counts, not caps. */
#define A733_RADIO_RESULT_RAILS 4u
#define A733_RADIO_RESULT_FUNCTIONS 8u
struct a733_radio_result_rail { uint8_t rail, enable, selector, flags; uint32_t programmed_uv; }; /* flags: bit0 enabled, bit1 decoded */
struct a733_radio_result_function { uint16_t manufacturer, device; uint8_t class_code, present, pad[2]; };
/* The SD controller's FIFO use and its first fault. Version 5 left the two pad bytes of each of the eight function
 * records zero; in order they hold these 16 bytes, so a decoder without this section reads padding.
 * peak_level: the fullest the FIFO was at any STATUS read, in 32-bit words (1,024 is full). largest_read_blocks: the
 * longest read issued, in 512-byte blocks rounded up. The rest is zero until the controller faults, and then holds
 * that request: interrupts, the raw interrupt bits (RINT) it had seen, including the error bits that ended it;
 * status, the status register (FIFO level, data and command state machines) read with them; transferred and bytes,
 * the data moved and the request's length. code: bits 3:0 enum sunxi_sdio_error (0 no fault), bit 4 the command's
 * response had arrived, bit 5 the request wrote data, bit 6 it was CMD53 (clear: CMD52 or an enumeration command). */
struct a733_radio_sdio {
    uint32_t interrupts, status;
    uint16_t transferred, bytes, peak_level;
    uint8_t largest_read_blocks, code;
};
_Static_assert(sizeof(struct a733_radio_sdio)==2*A733_RADIO_RESULT_FUNCTIONS,"SD controller in the function pads");
/* frequency_mhz and channel are as reported; security is 0 (not parsed). ssid_bytes and ssid are always 0: the
 * layout keeps the fields so that records already captured still decode. */
struct a733_radio_result_ap { uint8_t bssid[6], ssid_bytes; int8_t rssi_dbm; uint16_t frequency_mhz; uint8_t channel, security, ssid[32]; };
struct a733_radio_result_head {
    uint64_t magic;
    uint32_t version, bytes, head_bytes, ap_entry_bytes;
    uint32_t stage, failed, failure_stage, flags; /* flags: bit0 guard asked, bit1 guard observed, bit2 BLDO5 needs power-on (the rails showed it off; the writes ran only once the stage reaches powered), bit3 the orderly shutdown reached down with every step read back (a failure runs the failure shutdown of bits 5 and 6 instead, so a failed run leaves it clear), bit4 BLDO5 was already on (guard
 * accepted it), bit5 the failure shutdown ran, bit6 every step of it that applied read back matched, bit7 the first-run guard refused before any write (fail_site then holds 0x400 | PG bits << 4 | unmet mask, shifted into the line field), bit9 an association tail follows the access point list (struct a733_radio_assoc), bit8 the failure left nothing powered (a refusal, or a failure shutdown that finished with every readback matched) and ended without a reset, bit12 a fault site section (struct aic8800_fault_site) follows the RSN summary, bit13 a transport trace (struct aic8800_transport_trace) follows: after the fault site on a failure, or alone when the association stage ends authorized, bit14 the address section (struct aic8800_address_record) follows, bit15 the data section (struct a733_radio_data) follows the address section as the last */
    uint32_t pad_power[4];                         /* GPIO_POW_MOD_SEL, GPIO_POW_VAL, SGPIO_POW_MOD_SEL, SGPIO_POW_VAL */
    struct a733_radio_result_rail rails[A733_RADIO_RESULT_RAILS];
    uint32_t rail_count, platform_stage, ocr, selected_ocr;
    uint32_t rca, function_count, cccr_revision, sdio_revision;
    /* wide: bit 0 four-bit bus; bits 15:8 CCCR 0x13 (bus speed) as last read, 23:16 CCCR 0x14 (UHS support), 31:24
     * CCCR 0x15 (driver strength). ocr bit 24 is the card's S18A when CMD5 carried S18R. card_hz: the card clock the
     * platform settled on at READY, 0 before. The bus decision (a733_radio_platform.h) fills the bits above each
     * revision and count byte, which are 8 bits: function_count bits 15:8 and 23:16 the sweep's window start and
     * width at 200 MHz, 31:24 the start at 150 MHz; cccr_revision bits 15:8 the width at 150 MHz, 19:16 the points
     * tried and 23:20 those whose bus check passed (bit 0 25 MHz, 1 50 MHz, 2 150 MHz, 3 200 MHz), 25:24 the point
     * settled on, bit 26 the bus check worked at 25 MHz; sdio_revision bits 11:8 the first failed check's request plus
     * one (0 none), 15:12 its enum sunxi_sdio_error (0 the data differed), 17:16 its point; sd_revision bits 23:8 its
     * raw interrupt bits 15:0. */
    uint32_t sd_revision, capabilities, wide, card_hz;
    struct a733_radio_result_function functions[A733_RADIO_RESULT_FUNCTIONS];
    /* firmware_flags: bits 3:0 the engine state (enum aic8800_firmware_state), 7:4 its error, 15:8 its phase (0 adid,
     * 1 patch, 2 table, 3 Wi-Fi image, 4 read pointers, 5 Wi-Fi patch, 6 start), 31:16 the clock reading at the last
     * confirmation in milliseconds, modulo 65536. firmware_progress: bits 18:0 bytes of the current image sent, 30:19
     * Bluetooth table pairs written in all. Both are zero before the engine has claimed the module. */
    uint32_t chip_word, subrevision_word, firmware_flags, fail_site; /* fail_site: source line << 16 | stage of the first platform failure */
    uint32_t ap_count, aps_reported, aps_dropped, firmware_progress; /* dropped: sightings omitted for privacy or lack of memory */
};
_Static_assert(sizeof(struct a733_radio_result_rail)==8,"rail record");
_Static_assert(sizeof(struct a733_radio_result_function)==8,"function record");
_Static_assert(sizeof(struct a733_radio_result_ap)==44,"AP record");
_Static_assert(sizeof(struct a733_radio_result_head)%4==0,"head alignment");
/* The association stage's progress, appended after the access point list when head flags bit 9 is set (the record's
 * length covers it). It holds counts, codes and times only: no SSID, BSSID, key or credential byte.
 * stage: 0 none, 1 candidate found, 2 entropy ready, 3 connecting, 4 security pending, 5 securing, 6 authorized.
 * link: enum aic8800_wifi_link. status: the association status code of the station event. supplicant, rsn: enum
 * aic8800_supplicant_state and the WPA state machine's state. eapol_rx and eapol_tx: EAPOL frames received from and sent
 * to the access point (the four-way handshake is received 1 and 3, sent 2 and 4). flags: bit 0 entropy unqualified (bring-up
 * only), 1 a scan result carried the credential's SSID, 2 its RSN element offers PSK and CCMP, 3 a target was built, 4 the CE
 * entropy reservoir was ready, 5 the credential was present at EL1, 6 the CE entropy source failed or is missing, 7 the
 * firmware's stack-start confirmation offers 5 GHz, 8 a scan result with the credential's SSID was on 5 GHz, 10:9 the
 * width the chosen access point's expected rate assumes (0 20 MHz, 1 40 MHz, 2 80 MHz; aic8800_wifi_expected_kbit);
 * bit 11 CE interrupt stats present in bits 31:12: bits 16:12 completed 32-byte TRNG blocks, 21:17 CE INTID 200
 * completion interrupts delivered, 26:22 owner wakes while CE was in WAIT, 31:27 owner deadline wakes while CE was in
 * WAIT (each 5-bit count saturating at 31). The chosen one is the candidate with the highest expected rate. candidates: scan results with the credential's SSID.
 * frequency_rssi: low 16 bits the matched access point's frequency in MHz, high 16 bits its RSSI in dBm as int16.
 * ms_connect and ms_authorized: the clock reading in milliseconds, modulo 65536, when connect started and when the
 * supplicant authorized. */
struct a733_radio_assoc {
    uint32_t stage, link, status, supplicant, rsn, eapol_rx, eapol_tx, flags, candidates, frequency_rssi, ms_connect, ms_authorized;
};
_Static_assert(sizeof(struct a733_radio_assoc)==48,"association tail");
/* The scan's counts, appended after the access point list and before any association tail when head flags bit 10 is
 * set. sightings: scan results delivered as events. firmware_reported: the count in the firmware's scan-end event
 * (SCANU_START_CFM result_cnt, which the vendor header describes as "Number of scan results available"). merges:
 * sightings of a BSSID already listed, which replace its entry. set_aside: scan result records that the dispatcher
 * retired without an event (another interface, or after the scan-end event). The listed count is sightings - merges -
 * dropped. */
struct a733_radio_scan_counts { uint32_t sightings, firmware_reported, merges, set_aside; };
_Static_assert(sizeof(struct a733_radio_scan_counts)==16,"scan counts tail");
/* The RSN element of the scan result the association stage judged: the passing candidate, or while none passes, the
 * strongest result with the credential's SSID. Appended after the association tail when head flags bit 11 is set. It
 * holds security capabilities only: no address, SSID or key.
 * check: why the candidate test refused the element (enum a733_radio_rsn_check). group: the group cipher's suite
 * type under OUI 00-0F-AC, A733_RADIO_RSN_SUITE_OTHER for another OUI, A733_RADIO_RSN_SUITE_ABSENT when the element
 * ends before it. flags: bit 0 an RSN element was found, bit 1 a pairwise or key-management suite has another OUI,
 * bit 2 the element is malformed (a count or length runs past its end), bit 3 it has a pairwise list, bit 4 it has a
 * key-management list (an absent list means CCMP and 802.1X). parse_result: wpa_parse_wpa_ie_rsn's return
 * (0 accepted). version and capabilities: the element's fields (capabilities bit 6 MFP required, bit 7 MFP capable).
 * pairwise and akm: bit n set for suite type n under OUI 00-0F-AC (n < 32). */
struct a733_radio_rsn {
    uint8_t check, group, flags;
    int8_t parse_result;
    uint16_t version, capabilities;
    uint32_t pairwise, akm;
};
_Static_assert(sizeof(struct a733_radio_rsn)==16,"RSN summary tail");
/* The data stage's one HTTP exchange over TCP (apps/os/board-radio.c), appended after the address section when head flags
 * bit 15 is set. Counts, codes and times only: no address, port or name.
 * step: the last step begun: 1 open, 2 connect, 3 send, 4 receive, 5 close, 6 done.
 * result: the first failing reply's enum sunstone_net_result plus 1, or 0; stack_result is that reply's stack result.
 * flags: bit 0 every body byte arrived and the socket closed, bit 1 the response did not begin "HTTP/1.", bit 2 its
 * status was not 200, bit 3 more bytes came than the header and the body's size, bit 4 the client's bound passed, bit 5
 * the exchange ran with a measurement peer on the local network (apps/os/board-radio.c, tools/lan_peer.py) in place of the
 * HTTP request, bit 6 the stack took at least one of the client's asks for a local peer, bit 7 a datagram arrived on
 * the asks' socket, bit 8 rx_rate is in Mbit/s (below), bit 9 the link was lost while the stage ran and the station had
 * rejoined (apps/os/board-radio.c recover_*) by the record; a loss without bit 9 had not rejoined. With bit 5 the fields mean: the body is the peer's download, us_first runs from the upload's last send reply
 * to the download's first bytes, header_bytes and status stay zero, bit 0 means every phase ended and the socket
 * closed, and bit 1 that the peer sent a byte the exchange did not expect.
 * header_bytes counts the response through its blank line, body_bytes after it; receives counts the replies with bytes.
 * Times in microseconds, each between the client task's own submits and replies: us_connect from the connect's submit
 * to its reply (the TCP handshake, one round trip); us_first from the request's first send to the first response bytes
 * (one round trip and the server's time); us_body from the first response bytes to the last body byte. rx_rate is the
 * PHY rate of the last unicast data frame the radio received, in Mbit/s rounded down (255 at most, 0 none) with flags
 * bit 8, or without it in 0.5 Mbit/s units (0xff an HT or later format), as records before bit 8 wrote it; and
 * rx_dropped the received frames the network adapter dropped because no buffer or IP-task event was free (255 at most).
 * Both take bytes version 5 left as padding, so a version 5 decoder reads them as zero padding. */
struct a733_radio_data {
    uint32_t body_bytes, header_bytes, receives, us_connect, us_first, us_body;
    int32_t stack_result;
    uint16_t status, flags;
    uint8_t step, result, rx_rate, rx_dropped;
};
_Static_assert(sizeof(struct a733_radio_data)==36,"data section");
/* The data stage's time split (head flags bit 16), after the data section as the record's last. It covers the window
 * from the owner seeing the resolved address to the owner seeing the exchange's end (us_window), and splits the
 * radio owner's time in it. Times are microseconds; each field saturates.
 * us_copy: in the SD controller's FIFO loops, status samples included; words: the FIFO words they moved; polls: the
 * controller polls that had data to move; cap_ends: those that stopped at the per-poll word budget with data left;
 * empty_ends: those that stopped at an empty receive (full transmit) FIFO. reads, read_blocks: CMD53 reads issued and
 * their 512-byte blocks.
 * The owner's waits, each from the moment it blocks: us_card, blocked with an SD request in flight until the radio's
 * interrupt (the card had not yet filled the FIFO or ended the data); us_idle, blocked with no request in flight until
 * that interrupt (the chip had raised nothing: no frame and no credit); us_sched, from that interrupt to the owner
 * running again; us_other, blocked and woken by something else (socket work from the client or the IP task, or a
 * timer), whole. irq_wakes and other_wakes count the two kinds of wake. budget_ends: owner passes that stopped at the
 * pass's time budget with work left. The rest of the window, us_window less the copy and the waits, is the owner
 * running its other work or preempted while runnable. */
struct a733_radio_timing {
    uint32_t us_window, us_copy, words, polls, cap_ends, empty_ends, reads, read_blocks;
    uint32_t us_card, us_idle, us_sched, us_other, irq_wakes, other_wakes, budget_ends;
};
_Static_assert(sizeof(struct a733_radio_timing)==60,"timing section");
/* The radio owner's transmit flow and its passes, written on every return that reached the network, normal or not
 * (apps/os/board-radio.c flow_record). Counts since the network started; times in microseconds.
 * passes: owner passes; passes_tx, passes_rx: those that put a frame on the bus or handled a received frame.
 * reads: flow-control readings taken for data frames; holds_reserve, holds_cap: readings that held the frame at the
 * buffer reserve or at the frame cap; expired: frames dropped at their deadline; tx_refused: frames the adapter's queues
 * refused; room_posts: wakes the owner sent the IP task for TCP data waiting for room.
 * in_use: bits 7:0 the chip's buffers in use (the pool less the reading) at the last reading, 15:8 the most, 23:16 the
 * most at which a frame may go (AIC8800_FRAME_CAP), 31:24 the times the host let the chip sleep (at most 255). probe_before, probe_after: the stall probe's readings of function 1
 * registers 1 to 4, one byte each from bit 0, before and after its wake request (aic8800_sdio_transport.c); zero when
 * it did not run. hold_max_us the longest one frame waited for buffers.
 * wait_max_us: the owner's longest blocked wait, and wait_reason what it waited with (0 nothing queued, 1 a data frame
 * held for buffers, 2 an SD request in flight, 3 a frame queued and not held). stall_max_us: the longest time frames
 * stayed queued with none put on the bus, with the reading, the hold reason (0 none, 1 reserve, 2 cap) and the queue
 * depth when it was longest; it includes a stall still open at the record. rx_gap_max_us: the longest time between
 * received frames, the open one included.
 * The last reading, the lowest, the pool (the largest), the probe's flags (bit 0 ran, 1 the chip cleared the wake
 * request, 2 the firmware answered the liveness request after it; bits 7:3 the wake reads, at most 31), the last hold
 * reason, the queue depth now (both lanes and the frame with the transport), what the owner's last wait held (as
 * wait_reason), the last pass's frames sent and received, and the most in one pass (each at most 255). flags bit 0:
 * TCP data waits for room; bit 1 the chip reported itself awake to the setup wake, bit 2 to the runtime's start (function
 * 1 register 1 bit 4); bit 3 a wake the chip did not clear. */
struct a733_radio_flow {
    uint32_t passes, passes_tx, passes_rx, reads, holds_reserve, holds_cap, expired, tx_refused, room_posts;
    uint32_t in_use, probe_before, hold_max_us, probe_after, wait_max_us, stall_max_us, rx_gap_max_us;
    uint8_t credit_last, credit_min, credit_pool, probe, reason, wait_reason, stall_reason, stall_credit;
    uint8_t stall_depth, depth, last_wait_reason, last_tx, last_rx, max_tx, max_rx, flags;
};
_Static_assert(sizeof(struct a733_radio_flow)==80,"flow section");
/* The station section (head flags bit 18; after the flow section, the last): the firmware's last answers to
 * MM_GET_STA_INFO_REQ for the access point's station, oldest first (aic8800_wifi.h answer): rate, the rate_info of its
 * transmissions (hal_desc.h union rwnx_rate_ctrl_info), failed, its failed transmissions, and rssi, the RSSI of the
 * frames received from the access point (dBm). answers: how many came (at most 255 counted), the last four kept.
 * first, stall, second: which answer, as its number counting from 1 (0 none), followed the local exchange's first
 * upload (reference flow control), the stall probe, and the second upload (current flow control).
 * rx_drop: received data records for the station that the receive path refused, by reason (aic8800_data.c enum
 * rx_drop). indication: the message IDs of the last eight unclaimed records carrying a message, oldest first, and
 * indications how many there were (aic8800_dispatch.h recent_ids). rx_seen: accepted data records by each condition
 * the receive path refused on before it matched the reference host (aic8800_data.c enum rx_seen). Records from
 * before rx_seen hold 96 bytes, with rx_drop in the earlier reasons (tools/radio_result.py RX_DROPS_96).
 * rx_unlatched: the status reads after a data write that no latched card interrupt prompted (aic8800_sdio_transport.h
 * unlatched): bits 15:0 those that found records waiting, 23:16 the most blocks one found, 31:24 all of them in units
 * of 1,024, each saturating. Zero in records before it, where these bits were reserved. */
struct a733_radio_station {
    uint32_t rate[4], failed[4];
    uint8_t answers, first, stall, second;
    int8_t rssi[4];
    uint32_t rx_drop[8];
    uint16_t indication[8];
    uint32_t indications, rx_unlatched;
    uint32_t rx_seen[8];
};
_Static_assert(sizeof(struct a733_radio_station)==128,"station section");
/* The local exchange's phases (head flags bit 19; after the station section, the last), in order: the upload with the
 * reference flow control, the upload with the current one, the download and the frame stream (apps/os/board-radio.c
 * phase_follow). An upload runs from the peer's go to the next phase's start, so it includes the bytes still in the
 * stack when the board's last send returned; the download from its first byte; the stream from its start to the close.
 * us_window: the phase's length. us_wait: the radio owner's blocked time, by what it waited with (0 nothing queued, 1 a
 * data frame held for the chip's buffers, 2 an SD request in flight, 3 a frame queued and not held); the rest of the
 * window the owner ran. sent, received: frames put on the bus and received; refused: frames the adapter's queues
 * refused; holds_reserve, holds_cap: flow-control readings that held a frame at the buffer reserve or at the frame cap.
 * passes: the owner's calls of board_radio_poll, and us_poll the time spent in them; station_polls: the radio driver's
 * polls those passes made (a733_radio_poll), and us_station the time spent in them (the transport, the SDIO host and
 * the network service); unused: always 0 (it held a per-poll liveness proof's time, which is gone); us_net, of
 * us_station, the time in the network service. transfers: the
 * CMD53 writes that carried the sent frames (aic8800_data transfers), so sent / transfers is the frames per transfer.
 * A phase not reached is zero. */
struct a733_radio_phase {
    uint32_t us_window,us_wait[4],sent,received,refused,holds_reserve,holds_cap;
    uint32_t passes,station_polls,us_poll,us_station,unused,us_net,transfers;
};
struct a733_radio_phases { struct a733_radio_phase phase[4]; };
_Static_assert(sizeof(struct a733_radio_phases)==272,"phases section");
/* The host timeout section (head flags bit 21; after the phases section, the last): struct a733_radio_host_timeout. */
_Static_assert(sizeof(struct a733_radio_host_timeout)==80,"host timeout section");
#define A733_RADIO_DATA_COMPLETE 1u
#define A733_RADIO_DATA_MALFORMED 2u
#define A733_RADIO_DATA_STATUS 4u
#define A733_RADIO_DATA_EXCESS 8u
#define A733_RADIO_DATA_DEADLINE 16u
#define A733_RADIO_DATA_LOCAL 32u
#define A733_RADIO_DATA_ASKED 64u
#define A733_RADIO_DATA_HEARD 128u
#define A733_RADIO_DATA_RATE_MBIT 256u
#define A733_RADIO_DATA_REJOINED 512u
#define A733_RADIO_RSN_SUITE_OTHER 0xffu
#define A733_RADIO_RSN_SUITE_ABSENT 0xfeu
/* The candidate test's checks in the order aic8800_supplicant_config_valid applies them. */
enum a733_radio_rsn_check {
    A733_RADIO_RSN_PASSED, A733_RADIO_RSN_NO_ELEMENT, A733_RADIO_RSN_TOO_LONG, A733_RADIO_RSN_MALFORMED,
    A733_RADIO_RSN_GROUP_NOT_CCMP, A733_RADIO_RSN_PAIRWISE_NO_CCMP, A733_RADIO_RSN_MFP_REQUIRED,
    A733_RADIO_RSN_NO_PSK, A733_RADIO_RSN_OTHER /* every RSN condition met; the configuration or parser refused */
};
/* Summarize an RSN element (ID 48, its length byte, then the body); element NULL records that none was found. */
void a733_radio_rsn_summarize(struct a733_radio_rsn *,const uint8_t *element,size_t bytes);
/* The first RSN condition of the PSK candidate test that the summary fails, or A733_RADIO_RSN_PASSED. */
enum a733_radio_rsn_check a733_radio_rsn_classify(const struct a733_radio_rsn *);
/* Memory comes from the caller: the radio build supplies the FreeRTOS heap. */
struct a733_radio_allocator {
    void *(*allocate)(void *context,size_t bytes);
    void (*release)(void *context,void *memory);
    void *context;
};
struct a733_radio_report {
    struct a733_radio_result_head head;
    struct a733_radio_result_ap *aps;
    size_t ap_count,ap_capacity;
    struct a733_radio_allocator memory;
    struct a733_radio_assoc assoc;
    struct a733_radio_scan_counts scan;
    struct a733_radio_rsn rsn;
    struct aic8800_fault_site fault;
    struct aic8800_transport_trace trace;
    struct aic8800_address_record address;
    struct a733_radio_data data;
    struct a733_radio_sdio sdio;
    struct a733_radio_timing timing;
    struct a733_radio_flow flow;
    struct a733_radio_station station;
    struct a733_radio_phases phases;
    struct a733_radio_host_timeout host_timeout;
    struct aic8800_wifi_scan_skips skips;
    unsigned has_assoc,has_scan,has_rsn,has_fault,has_trace,has_address,has_data,has_timing,has_flow,has_station,has_phases;
    unsigned has_host_timeout,has_skips,has_timeline;
    const struct radio_timeline *timeline;
};
/* Zero storage. Returns 0 if the allocator is incomplete. */
int a733_radio_report_init(struct a733_radio_report *,const struct a733_radio_allocator *);
void a733_radio_report_release(struct a733_radio_report *);
/* Fill the platform's part: rails, guard words, stage reached through
 * enumeration, and the card's identity. Later stages keep what a caller has
 * already set. Copies only; no hardware access. */
void a733_radio_report_platform(struct a733_radio_report *,const struct a733_radio_platform *);
/* The station's failure site, when the platform decided none (its fail_site is zero): source line << 16 | 0x100 |
 * stage. Call after a733_radio_report_platform. */
void a733_radio_report_station_failure(struct a733_radio_report *,unsigned line,unsigned stage);
/* Set the RSN summary (and head flags bit 11). */
void a733_radio_report_rsn(struct a733_radio_report *,const struct a733_radio_rsn *);
/* Set the fault site section (head flags bit 12) and the transport trace after it (bit 13); the first pair set is kept.
 * The trace is the record's last section. */
/* Update the SD controller's part (struct a733_radio_sdio): the peak FIFO level and longest read keep their largest
 * values, and the first fault is kept. a733_radio_report_platform calls it. No hardware access. */
struct sunxi_sdio;
void a733_radio_report_sdio(struct a733_radio_report *,const struct sunxi_sdio *);
void a733_radio_report_fault_site(struct a733_radio_report *,const struct aic8800_fault_site *,
    const struct aic8800_transport_trace *);
/* Set the transport trace alone (head flags bit 13), when the stage ended without a fault; a trace already set is kept. */
void a733_radio_report_trace(struct a733_radio_report *,const struct aic8800_transport_trace *);
/* Set the address stage's DHCP and DNS section (head flags bit 14); a later call replaces it. */
void a733_radio_report_address(struct a733_radio_report *,const struct aic8800_address_record *);
/* Set the data stage's section (head flags bit 15), the record's last section; a later call replaces it. */
void a733_radio_report_data(struct a733_radio_report *,const struct a733_radio_data *);
/* Set the data stage's time split (head flags bit 16), after the data section; a later call replaces it. */
void a733_radio_report_timing(struct a733_radio_report *,const struct a733_radio_timing *);
/* Set the owner's flow section (head flags bit 17), the record's last section; a later call replaces it. */
void a733_radio_report_flow(struct a733_radio_report *,const struct a733_radio_flow *);
void a733_radio_report_station(struct a733_radio_report *,const struct a733_radio_station *);
void a733_radio_report_phases(struct a733_radio_report *,const struct a733_radio_phases *);
/* Set the association tail (and head flags bit 9). */
void a733_radio_report_association(struct a733_radio_report *,const struct a733_radio_assoc *);
void a733_radio_report_firmware(struct a733_radio_report *);
struct aic8800_firmware;
void a733_radio_report_firmware_progress(struct a733_radio_report *,const struct aic8800_firmware *,uint64_t ticks_per_ms);
void a733_radio_report_identity(struct a733_radio_report *,uint32_t chip_word,uint32_t subrevision_word);
/* One scan result; the list keeps one entry per BSSID (the latest sighting) and
 * grows as needed. A NULL BSSID counts the sighting without storing its details. Such sightings and allocation failures increment aps_dropped.
 * The entry takes no SSID: a scan hears the user's network among its neighbours,
 * and the record reaches the host's result files. ssid_bytes stays 0, and the
 * host decoder refuses an entry whose length is not 0. */
void a733_radio_report_ap(struct a733_radio_report *,const uint8_t bssid[6],uint16_t frequency_mhz,int8_t rssi_dbm);
void a733_radio_report_scan_done(struct a733_radio_report *,unsigned reported);
/* The dispatcher's count of scan result records retired without an event (saturates at UINT32_MAX). */
void a733_radio_report_set_aside(struct a733_radio_report *,uint64_t set_aside);
/* The scan results the Wi-Fi worker skipped (struct aic8800_wifi_scan_skips), when it skipped any: head flags bit 20,
 * 24 bytes before the host timeout section, or last without it. It holds the last skipped result's frequency, band
 * and length, nothing identifying. */
void a733_radio_report_scan_skips(struct a733_radio_report *,const struct aic8800_wifi_scan_skips *);
/* The radio's event timeline (radio_timeline.h), encoded when the record is: the report keeps the pointer. */
void a733_radio_report_timeline(struct a733_radio_report *,const struct radio_timeline *);
/* Length of the encoded record, and the encoding. encode returns the bytes
 * written, or 0 when capacity is smaller than the length. */
size_t a733_radio_report_bytes(const struct a733_radio_report *);
size_t a733_radio_report_encode(const struct a733_radio_report *,void *out,size_t capacity);
#endif
