/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_CLASSIC_H
#define SUNSTONE_CLASSIC_H

#include <stddef.h>
#include <stdint.h>
#include "sunstone_bonds.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Basic L2CAP default and the bound of the native PDU store. A long
 * RFCOMM UIH frame uses five bytes outside N1. The live controller,
 * transport, and peer may reduce the usable SPP frame size. */
#define SS_CLASSIC_L2CAP_MTU 672u
#define SS_CLASSIC_L2CAP_MTU_MAX 1024u
#define SS_CLASSIC_RFCOMM_UIH_OVERHEAD 5u
#define SS_CLASSIC_SPP_FRAME_MAX (SS_CLASSIC_L2CAP_MTU_MAX - SS_CLASSIC_RFCOMM_UIH_OVERHEAD)

enum ss_classic_profile {
    SS_CLASSIC_HID = 1u, SS_CLASSIC_SPP = 2u, SS_CLASSIC_A2DP_SOURCE = 4u,
    SS_CLASSIC_A2DP_SINK = 8u, SS_CLASSIC_AVRCP = 16u, SS_CLASSIC_HFP_AG = 32u,
};
/* Fixed RTP and SBC media headers. See A2DP 1.3, sections 4.3 and 4.4. */
#define SS_CLASSIC_AUDIO_HEADER 13u
enum ss_classic_event_type {
    SS_CLASSIC_ENCRYPTED, SS_CLASSIC_BONDED, SS_CLASSIC_HID_DESCRIPTOR,
    SS_CLASSIC_CONNECTED, SS_CLASSIC_HID_REPORT, SS_CLASSIC_SPP_DATA,
    SS_CLASSIC_HID_UNPLUG, SS_CLASSIC_TRANSMITTED, SS_CLASSIC_DISCONNECTED,
    SS_CLASSIC_AUDIO_CONFIG, SS_CLASSIC_AUDIO_DATA, SS_CLASSIC_AVRCP_COMMAND, SS_CLASSIC_HFP_PCM,
    SS_CLASSIC_HFP_VOICE, SS_CLASSIC_DISCOVERED, SS_CLASSIC_DISCOVERY_DONE,
};
/* ss_classic_peer.hfp_features: wideband speech (mSBC, 16 kHz) when the
 * controller and the Hands-Free unit both support it, and voice recognition
 * activation (HFP 1.9 section 4.25). */
#define SS_CLASSIC_HFP_WIDEBAND 1u
#define SS_CLASSIC_HFP_VOICE_RECOGNITION 2u

enum ss_classic_pairing_step {
    SS_CLASSIC_PAIR_AUTH_REQUEST = 1u << 0,
    SS_CLASSIC_PAIR_KEY_REQUEST = 1u << 1,
    SS_CLASSIC_PAIR_KEY_REPLY = 1u << 2,
    SS_CLASSIC_PAIR_KEY_NEGATIVE = 1u << 3,
    SS_CLASSIC_PAIR_LOCAL_IO = 1u << 4,
    SS_CLASSIC_PAIR_REMOTE_IO = 1u << 5,
    SS_CLASSIC_PAIR_CONFIRM_REQUEST = 1u << 6,
    SS_CLASSIC_PAIR_CONFIRM_REPLY = 1u << 7,
    SS_CLASSIC_PAIR_CONFIRM_NEGATIVE = 1u << 8,
    SS_CLASSIC_PAIR_SSP_COMPLETE = 1u << 9,
    SS_CLASSIC_PAIR_AUTH_COMPLETE = 1u << 10,
    SS_CLASSIC_PAIR_NEW_KEY = 1u << 11,
    SS_CLASSIC_PAIR_ENCRYPTION = 1u << 12,
    SS_CLASSIC_PAIR_KEY_SIZE = 1u << 13,
    SS_CLASSIC_PAIR_PIN_REQUEST = 1u << 14,
    SS_CLASSIC_PAIR_IO_NEGATIVE = 1u << 15,
};

/* HCI protocol values from this attempt. A field is present only when its
 * step bit is set. Reply bits mean the controller acknowledged the command.
 * This record carries no address, passkey or key material. */
struct ss_classic_pairing_trace {
    uint16_t steps;
    uint8_t local_io, local_oob, local_auth, remote_io, remote_oob, remote_auth;
    uint8_t ssp_status, auth_status, key_type, encryption;
};

/* Host expiry is outside the controller's one-byte HCI status range. */
#define SS_CLASSIC_OPERATION_TIMEOUT 0x100u
#define SS_CLASSIC_PROFILE_REFUSED 0x101u
#define SS_CLASSIC_INQUIRY_UNMATCHED 0x102u
/* The HFP Hands-Free unit released the service level connection. */
#define SS_CLASSIC_PROFILE_CLOSED 0x103u
/* The controller failed and the OS restarts it. The request has ended; ss_classic_connect returns 0 until it is ready. */
#define SS_CLASSIC_CONTROLLER_RESTARTED 0x104u
/* The peer broke the protocol on this connection, which then ended. */
#define SS_CLASSIC_PROTOCOL_ERROR 0x105u
/* SS_CLASSIC_DISCONNECTED's restored field: the HFP gateway is reconnecting. */
#define SS_CLASSIC_RECONNECTING 1u
/* SS_CLASSIC_CONNECTED's restored field from the HFP gateway: it accepted
 * the peer's connection (0: it paged the peer). */
#define SS_CLASSIC_ACCEPTED 1u

#define SS_CLASSIC_NAME_MAX 248u

/* Flags in ss_classic_discovered.flags. */
#define SS_CLASSIC_FOUND_UUID       1u /* EIR listed the requested service UUID */
#define SS_CLASSIC_FOUND_RSSI       2u /* rssi is valid (Extended or RSSI inquiry report) */
#define SS_CLASSIC_FOUND_NAME       4u /* UTF-8 name bytes follow this header */
#define SS_CLASSIC_FOUND_SHORT_NAME 8u /* EIR carried a shortened local name (0x08) */

/* Payload header of SS_CLASSIC_DISCOVERED, followed immediately by name_length
 * UTF-8 bytes (not NUL-terminated). Declare payload_bytes >= SS_CLASSIC_DISCOVERED_BYTES
 * to receive maximum-length (248-byte) Bluetooth names without truncation. */
struct ss_classic_discovered {
    uint8_t address[6];
    uint8_t page_scan_mode;
    int8_t rssi;
    uint16_t clock_offset;
    uint8_t class_of_device[3];
    uint8_t flags;
    uint8_t name_length;
    uint8_t reserved;
};
#define SS_CLASSIC_DISCOVERED_BYTES (sizeof(struct ss_classic_discovered) + SS_CLASSIC_NAME_MAX)

/* Filter flags for ss_classic_discovery.filter. When zero, every responder is
 * reported. When both UUID and CLASS are set, a responder matches if it
 * satisfies either criterion; add SS_CLASSIC_FILTER_ALL to require both. */
#define SS_CLASSIC_FILTER_UUID  1u
#define SS_CLASSIC_FILTER_CLASS 2u
#define SS_CLASSIC_FILTER_ALL   4u

/* Options in ss_classic_discovery.flags. */
#define SS_CLASSIC_DISCOVER_RESOLVE_NAMES 1u

struct ss_classic_discovery {
    unsigned periods;     /* 1..0x30 controller inquiry periods (1.28 s each) */
    uint8_t filter;       /* bitmask of SS_CLASSIC_FILTER_* */
    uint8_t flags;        /* bitmask of SS_CLASSIC_DISCOVER_* */
    uint8_t uuid[16];     /* 128-bit service UUID in Bluetooth advertising byte order */
    uint32_t class_mask;  /* 24-bit little-endian Class of Device mask */
    uint32_t class_value; /* expected (cod & class_mask) value */
};

/* Counts Extended Inquiry Result events, including duplicates, and how many
 * of those events included at least one service UUID. */
struct ss_classic_inquiry_trace {
    uint16_t extended_reports, reports_with_services;
};

/* For SS_CLASSIC_DISCONNECTED, status holds the HCI error when a controller
 * reports page, pairing or authentication failure, or
 * SS_CLASSIC_OPERATION_TIMEOUT when the host's time budget expires, or
 * SS_CLASSIC_PROFILE_REFUSED for a confirmed profile opening refusal.
 * After an ACL attempt its payload is an ss_classic_pairing_trace.
 * SS_CLASSIC_DISCOVERY_DONE ends a discovery search (with counts in
 * ss_classic_inquiry_trace; restored 1 when ended early by ss_classic_disconnect,
 * status SS_CLASSIC_CONTROLLER_RESTARTED if the controller restarted).
 *
 * The HFP gateway (SS_CLASSIC_HFP_AG) serves for the whole session. When a
 * connection ends, or the first attempt fails, DISCONNECTED arrives once with
 * restored SS_CLASSIC_RECONNECTING and the status of that end, and the gateway
 * connects the configured peer again: ENCRYPTED (restored 1 when the link key
 * of this session or of an imported bond served; BONDED only for a new key)
 * and CONNECTED follow. Further failed attempts of the same outage send no
 * event. After link loss or a failed page it pages the peer on BlueZ's
 * backoff (1, 2, 4, 8, 16, 32 s, then every 64 s); after the peer ended the
 * connection (HCI 0x13 or 0x15, SS_CLASSIC_PROFILE_CLOSED) or refused it
 * (0x05, 0x06, 0x18, SS_CLASSIC_PROFILE_REFUSED) it waits for the peer to
 * connect, which it accepts at any time between connections (HFP 1.9 section
 * 4.2.2). Only ss_classic_disconnect ends the service: DISCONNECTED with
 * restored 0 is the last event for that peer. The gateway then holds neither
 * the peer nor its key, refuses its connections, and the application may
 * connect or discover another. Data sent during an outage is refused (-1).
 *
 * For HFP, SS_CLASSIC_AUDIO_CONFIG starts each audio connection; its status
 * is the sample rate of the HFP PCM that follows: 8000 for CVSD, 16000 for
 * mSBC. HFP PCM carries signed 16-bit little-endian mono samples. For CVSD the
 * status is the HCI synchronous packet's loss indication and a sample may span
 * event boundaries. For mSBC the owner decodes: each event is one 7.5 ms frame
 * of 120 samples (240 bytes); a frame that was lost or does not decode is an
 * event with nonzero status and no data, in its place in the stream.
 * When the event queue fills, an empty PCM event with nonzero status
 * precedes the next audio. Its restored field counts dropped CVSD packets
 * or mSBC frames (7.5 ms each), saturating at UINT32_MAX. On queue markers
 * only, status can exceed the two-bit HCI range. The low bits remain 2
 * and the upper 30 bits hold the CVSD byte count when known.
 * SS_CLASSIC_HFP_VOICE reports voice recognition: status 1 when it turns on
 * (the Hands-Free unit's AT+BVRA=1 or the application's request), 0 when it
 * turns off. With voice recognition the audio connection is open exactly while
 * it is on. It turns off when the Hands-Free unit refuses or ends the audio
 * connection, and opens another when it turns on again. Without it the audio
 * connection opens with the service level connection. */
struct ss_classic_event {
    enum ss_classic_event_type type;
    uint32_t status, restored;
    size_t length;
    const uint8_t *data;
};

/* A CVSD queue marker reports bytes because a sample can span packets.
 * Zero means unavailable for a damaged or empty packet, an overflow or an
 * older producer. Other events, including mSBC markers, also return zero. */
static inline uint32_t ss_classic_hfp_dropped_cvsd_bytes(const struct ss_classic_event *event)
{
    return event->type == SS_CLASSIC_HFP_PCM && event->restored && !event->length ?
        event->status >> 2 : 0;
}

/* Counts come from the application. The native owner allocates its protocol
 * objects from the unified ledger. The app declares the shared-event storage
 * it can consume and the maximum size of a report or descriptor it needs. */
struct ss_bluetooth_classic {
    uint32_t links, channels, synchronous_links, pairings;
    uint32_t profiles, events, transmit_slots, payload_bytes;
    struct ss_classic_event *event_storage;
    uint8_t *payload_storage;
    uint8_t *output_storage;
    struct ss_classic_bond *bond_storage;
};

extern const struct ss_bluetooth_classic ss_bluetooth_classic;

/* A Classic registration with link, channel, synchronous-link and pairing counts only, no profiles. */
#define SS_BLUETOOTH_CLASSIC_DECLARE(links_, channels_, synchronous_, pairings_) \
    const struct ss_bluetooth_classic ss_bluetooth_classic = { \
        .links = (links_), .channels = (channels_), .synchronous_links = (synchronous_), .pairings = (pairings_) \
    }

/* Generic radio service registration. The one authenticated peer and the
 * active profile are selected by the app through ss_classic_connect.
 * transmit_slots declares the outbound SPP frame window (bounded at run time
 * by the controller's reported Classic ACL buffer count); the two-argument
 * profile macros default transmit_slots to events. */
#define SS_BLUETOOTH_CLASSIC_PROFILES(links_, channels_, pairings_, profiles_, events_, payload_) \
    SS_BLUETOOTH_CLASSIC_SYNC_PROFILES_TX(links_, channels_, 0, pairings_, profiles_, events_, events_, payload_)

#define SS_BLUETOOTH_CLASSIC_PROFILES_TX(links_, channels_, pairings_, profiles_, events_, transmit_, payload_) \
    SS_BLUETOOTH_CLASSIC_SYNC_PROFILES_TX(links_, channels_, 0, pairings_, profiles_, events_, transmit_, payload_)

#define SS_BLUETOOTH_CLASSIC_SYNC_PROFILES(links_, channels_, synchronous_, pairings_, profiles_, events_, payload_) \
    SS_BLUETOOTH_CLASSIC_SYNC_PROFILES_TX(links_, channels_, synchronous_, pairings_, profiles_, events_, events_, payload_)

#define SS_BLUETOOTH_CLASSIC_SYNC_PROFILES_TX(links_, channels_, synchronous_, pairings_, profiles_, events_, transmit_, payload_) \
    SS_BLUETOOTH_CLASSIC_SYNC_PROFILES_TX_NAMED(ss_bluetooth_classic, links_, channels_, synchronous_, pairings_, profiles_, events_, transmit_, payload_)
#define SS_BLUETOOTH_CLASSIC_SYNC_PROFILES_TX_NAMED(name_, links_, channels_, synchronous_, pairings_, profiles_, events_, transmit_, payload_) \
    static struct ss_classic_event ss_classic_events_[(events_)]; \
    static uint8_t ss_classic_payloads_[(size_t)(events_) * (payload_)]; \
    static uint8_t ss_classic_output_[(size_t)(payload_) + SS_CLASSIC_AUDIO_HEADER]; \
    static struct ss_classic_bond ss_classic_bonds_[(pairings_) ? (pairings_) : 1u]; \
    const struct ss_bluetooth_classic name_ = { \
        .links = (links_), .channels = (channels_), .synchronous_links = (synchronous_), \
        .pairings = (pairings_), .profiles = (profiles_), \
        .events = (events_), .transmit_slots = (transmit_), .payload_bytes = (payload_), \
        .event_storage = ss_classic_events_, \
        .payload_storage = ss_classic_payloads_, .output_storage = ss_classic_output_, .bond_storage = ss_classic_bonds_ \
    }

struct ss_classic_peer {
    uint8_t address[6], page_scan_mode, role_switch;
    uint16_t clock_offset;
    uint8_t allow_just_works, minimum_security;
    uint8_t pin[17];
    uint8_t accept_hid_channels, hfp_rfcomm_channel;
    /* A2DP Source only. Match this exact advertised SBC endpoint format.
     * All zero selects any compatible endpoint. */
    uint8_t source_sbc_endpoint[4];
    /* HFP AG only: SS_CLASSIC_HFP_WIDEBAND, SS_CLASSIC_HFP_VOICE_RECOGNITION. */
    uint8_t hfp_features;
};

/* Start an outgoing Classic ACL and select a profile on the existing radio task.
 * One peer is bound at a time. After DISCONNECTED with restored 0, the
 * application may discover or connect another peer on any declared profile.
 * The HFP gateway retains its peer until ss_classic_disconnect.
 * minimum_security is 2 (encrypted) or 3 (authenticated). Restore before ACL
 * creation from an app-owned bond list. When restore_only is set, the app
 * receives no profile data unless encryption used the stored key.
 * For HID, accept_hid_channels lets the selected encrypted peer initiate
 * the HID channels. Declare a third dynamic channel for concurrent SDP.
 * For HFP, hfp_rfcomm_channel selects an advertised channel in SDP (1–30).
 * Zero selects the first Hands-Free endpoint. */
int ss_classic_connect(const struct ss_classic_peer *, enum ss_classic_profile,
                       const struct ss_classic_bond *, size_t bonds,
                       int restore_only, uint64_t timeout_us);

/* Connect the strongest responder advertising a service UUID in Bluetooth
 * advertising byte order. The timeout covers inquiry and connection. When
 * inquiry finds no match or the application cancels it, DISCONNECTED carries
 * SS_CLASSIC_INQUIRY_UNMATCHED and ss_classic_inquiry_trace. */
int ss_classic_connect_discovered(const uint8_t uuid[16], unsigned periods,
                                  const struct ss_classic_peer *policy, enum ss_classic_profile,
                                  const struct ss_classic_bond *, size_t bonds,
                                  int restore_only, uint64_t timeout_us);

/* Start a General Inquiry and report each matching responder as an
 * SS_CLASSIC_DISCOVERED event without connecting. Duplicate reports of one
 * address during a search are suppressed unless they bring a new name, UUID
 * match or stronger signal. When SS_CLASSIC_DISCOVER_RESOLVE_NAMES is set,
 * devices whose EIR has no complete name are queried with HCI Remote Name
 * Request (0x0419) after inquiry ends and reported again when their name
 * arrives. SS_CLASSIC_DISCOVERY_DONE ends the search; call ss_classic_disconnect
 * to stop it early, and ss_classic_connect with the chosen address afterwards. */
int ss_classic_discover(const struct ss_classic_discovery *, uint64_t timeout_us);

/* One consumer (main or a worker) waits, borrows and releases events.
 * Wait to an absolute microsecond deadline as for ss_wait_until. Return 1
 * when an event is available, 0 on timeout or -1 on error or observed shutdown.
 * After permanent controller failure the reader drains queued events, then receives -1.
 * To stop a worker, use finite waits and let it exit after the call returns.
 * Do not delete a task while it waits. Finishing main does not wake it.
 * Waiting leaves the oldest event queued until the consumer releases it. */
int ss_classic_event_wait_until(uint64_t until_us);
/* Borrow without copying. Copy key updates before release if the
 * application needs to persist them. */
const struct ss_classic_event *ss_classic_event(void);
int ss_classic_event_release(const struct ss_classic_event *);

/* Return the active profile's maximum ss_classic_send() payload in bytes
 * or 0 when inactive. HID reserves one byte of the peer's interrupt MTU
 * for the report header. SPP uses the negotiated RFCOMM N1 frame size. */
size_t ss_classic_tx_mtu(void);

/* For HID, send a report-protocol output report. A nonzero TRANSMITTED
 * status marks a report cancelled by channel closure, MTU reduction or timeout.
 * For SPP, send one RFCOMM data frame up to ss_classic_tx_mtu() bytes.
 * For an A2DP source, send whole SBC frames after SS_CLASSIC_AUDIO_CONFIG,
 * within the payload limit in its
 * status. A nonzero TRANSMITTED status reports a failed A2DP send.
 * For AVRCP, send the operation byte and the
 * released flag. For HFP with voice recognition, send one byte: 1 starts it
 * (+BVRA: 1), 0 ends it (+BVRA: 0); SS_CLASSIC_HFP_VOICE reports the change,
 * and there is no TRANSMITTED event. The owner copies the request before submission. TRANSMITTED
 * means transport retirement or an AVRCP response. Return 1 accepted, 0 busy,
 * -1 invalid or inactive. */
int ss_classic_send(const void *, size_t bytes, uint64_t timeout_us);
/* End the service of the current request (a connection or a discovery search):
 * 1 begun, 0 no request or a close already begun, -1 refusal. The final
 * DISCONNECTED (or DISCOVERY_DONE for a search) reports its end. The service
 * fails if it has not ended within timeout_us; the controller takes up to
 * 5.12 s to end a page in progress (Core 5.4 Vol 4 Part E 6.6). */
int ss_classic_disconnect(uint64_t timeout_us);

#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
struct ss_classic_spp_measurement {
    uint32_t l2cap_rx_mtu, l2cap_tx_mtu, rfcomm_mtu, rfcomm_receive_slots;
    uint32_t hci_acl_tx_mtu, hci_acl_tx_slots, hci_acl_sampled_tx_peak, rfcomm_transmit_slots;
    uint64_t rx_frames, credit_grant_frames, credits_granted;
    uint64_t empty_credit_windows, empty_credit_us, empty_credit_max_us;
};
/* Measurement-build BR/EDR ACL link, NOCP cadence, and RFCOMM TX flow-control
 * telemetry. Contains no Bluetooth addresses, device names, or key material.
 * Status bytes are 0xff when unsupported/not queried, 0xfe on timeout, else HCI status. */
struct ss_classic_tx_diag {
    uint64_t nocp_gap_min_us, nocp_gap_max_us, nocp_gap_sum_us;
    uint64_t submit_to_nocp_min_us, submit_to_nocp_max_us, submit_to_nocp_sum_us;
    uint64_t sent_to_nocp_min_us, sent_to_nocp_max_us, sent_to_nocp_sum_us;
    uint64_t rfcomm_tx_frames, rfcomm_tx_credit_grants_in, rfcomm_tx_credits_in;
    uint64_t rfcomm_tx_credit_stalls, rfcomm_tx_credit_empty_us, rfcomm_tx_credit_empty_max_us;
    uint32_t nocp_events, nocp_packets, nocp_max_batch, nocp_gap_count, tx_samples;
    uint32_t rfcomm_tx_credits_init, rfcomm_tx_credits_min, rfcomm_tx_credits_last;
    uint32_t max_slots_events, pkt_type_events, role_change_events, mode_change_events;
    uint32_t nocp_gap_hist[8];
    uint32_t submit_to_nocp_hist[8];
    uint32_t sent_to_nocp_hist[8];
    uint16_t requested_packet_types, pkt_type_last, failed_contact_counter, mode_interval;
    uint8_t local_features[8], remote_features[8];
    uint8_t remote_ext_features0[8], remote_ext_features1[8];
    uint8_t max_slots_min, max_slots_last, pkt_type_status, role, role_last, mode_last;
    uint8_t link_quality, remote_ext_max_page;
    int8_t rssi, tx_power_current, tx_power_max;
    uint8_t status_link_quality, status_failed_contact, status_rssi;
    uint8_t status_tx_power_cur, status_tx_power_max, status_role;
    uint8_t status_remote_features, status_remote_ext0, status_remote_ext1;
    uint8_t reserved[4];
};
_Static_assert(sizeof(struct ss_classic_tx_diag) == 328, "Classic TX diagnostic layout");
/* Copy the completed SPP measurement after DISCONNECTED and before the next request.
 * Empty windows start when the receive ledger consumes its last credit
 * and end when the UART accepts a new grant. Only intervals followed by
 * another data frame are counted. This cannot measure peer receive time. */
int ss_classic_spp_measurement(struct ss_classic_spp_measurement *);
int ss_classic_tx_diag(struct ss_classic_tx_diag *);
#endif

#ifdef __cplusplus
}
#endif

#endif
