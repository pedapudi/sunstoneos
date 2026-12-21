#ifndef SUNSTONE_AIC8800_WIFI_H
#define SUNSTONE_AIC8800_WIFI_H
#include "aic8800_sdio_codec.h"
#define AIC8800_WIFI_CHANNELS 42u
/* The largest scan-result frame: the firmware's 1,024-byte message parameters (IPC_E2A_MSG_SIZE_BASE, 256 words, in
 * the reference's ipc_shared.h) less the result's 12-byte header. */
#define AIC8800_WIFI_FRAME_BYTES 1012u
struct aic8800_wifi_channel { uint16_t frequency; uint8_t band, flags; int8_t max_power_dbm; };
struct aic8800_wifi_config {
    /* Nonzero records identify the caller-approved module RF profile and channel
     * policy. They do not create regulatory authority or authorize board testing.
     * Profile 1 uses the pinned D80 default power table and real calibration
     * request, no file/xtal/offset overrides. Channels are copied; the worker's copy changes only by a channel losing NO_IR.
     * Every channel must carry NO_IR=1 at init; optional RADAR=4 is preserved. aic8800_wifi_permit_initiation lifts NO_IR later.
     * unused: not read. It held a per-run confirmation bound, which is now the vendor's (AIC8800_WIFI_CONFIRM_MS); the
     * field keeps the radio profile's layout, so a producer's value there changes nothing. */
    uint64_t rf_profile_record, channel_policy_record, unused;
    unsigned profile, channel_count;
    struct aic8800_wifi_channel channels[AIC8800_WIFI_CHANNELS];
    /* Station power save, one of enum aic8800_wifi_power, chosen by whoever
     * opens the station: it trades latency for power. OFF (0, the default of a
     * zeroed configuration) keeps the station awake, for real-time use. ON and
     * DYNAMIC make the firmware put the station in power save as soon as it is
     * configured; docs/radio-wifi.md has the measurements. A mode other than
     * OFF applies only when the firmware reports the power-save feature;
     * reserved bytes must be zero.
     * he: 1 to associate with HE (802.11ax), 0 (the default) to associate with
     * VHT at most. With HE the station uploads and downloads more slowly than
     * with VHT on the same access point; docs/radio-wifi.md has the measurements.
     * Keep it 0 until an HE run is at least as fast. */
    uint8_t power_save, he, reserved[2];
};
/* Source ME_CONFIG power-save settings: ON sets ps_on, DYNAMIC also sets dpsm. */
enum aic8800_wifi_power { AIC8800_WIFI_POWER_OFF, AIC8800_WIFI_POWER_ON, AIC8800_WIFI_POWER_DYNAMIC };
enum aic8800_wifi_state { AIC8800_WIFI_NEW, AIC8800_WIFI_PREPARING,
    AIC8800_WIFI_REQUEST, AIC8800_WIFI_WAITING, AIC8800_WIFI_READY,
    AIC8800_WIFI_SCAN_DONE, AIC8800_WIFI_FAULT };
enum aic8800_wifi_error { AIC8800_WIFI_NO_ERROR, AIC8800_WIFI_TIME_ERROR,
    AIC8800_WIFI_MESSAGE_ERROR, AIC8800_WIFI_MAC_ERROR, AIC8800_WIFI_VERSION_ERROR,
    AIC8800_WIFI_STATUS_ERROR, AIC8800_WIFI_RESULT_ERROR, AIC8800_WIFI_TRANSPORT_ERROR };
struct aic8800_wifi_scan_result {
    uint16_t frequency, frame_control, frame_bytes;
    int8_t rssi_dbm;
    uint8_t band, vif, bssid[6], ssid[32], ssid_bytes, has_ssid;
    /* Owned by worker; valid only while held. Copy before consume. */
    const uint8_t *frame;
};
/* Why a scan result was skipped. SHORT: the message is shorter than the result's header, or the frame shorter than a
 * beacon's fixed part or longer than the message. CHANNEL: its frequency and band are not among the configured
 * channels. ELEMENTS: an information element runs past the frame, or the SSID element repeats or exceeds 32 bytes.
 * OTHER: neither a beacon nor a probe response, or longer than the frame buffer. */
enum aic8800_wifi_skip { AIC8800_WIFI_SKIP_SHORT, AIC8800_WIFI_SKIP_CHANNEL, AIC8800_WIFI_SKIP_ELEMENTS,
    AIC8800_WIFI_SKIP_OTHER, AIC8800_WIFI_SKIPS };
/* Skipped scan results since the worker's init, across scans. by_reason: by enum aic8800_wifi_skip. The last skipped
 * result's frequency in MHz (0 when the message ends before it), parameter bytes, band (0xff when the message ends
 * before it) and reason. Nothing identifying. The radio record carries it as is (a733_radio_result.h). */
struct aic8800_wifi_scan_skips {
    uint32_t by_reason[AIC8800_WIFI_SKIPS];
    uint16_t last_frequency, last_bytes;
    uint8_t last_band, last_reason, reserved[2];
};
_Static_assert(sizeof(struct aic8800_wifi_scan_skips)==24,"scan skips");
/* skipped: this scan's results skipped for any reason (the worker's skips hold them by reason); their records stay
 * with the transport like another interface's results. */
struct aic8800_wifi_scan_summary { uint32_t received, skipped; uint8_t vif, status, reported_results, accepted; };
enum aic8800_wifi_security { AIC8800_WIFI_OPEN = 1, AIC8800_WIFI_WPA2_PSK_CCMP };
enum aic8800_wifi_link { AIC8800_WIFI_LINK_DOWN, AIC8800_WIFI_CONNECTING,
    AIC8800_WIFI_ASSOCIATED_OPEN, AIC8800_WIFI_SECURITY_PENDING, AIC8800_WIFI_DISCONNECTING, AIC8800_WIFI_LINK_UNRESOLVED, AIC8800_WIFI_SECURED };
struct aic8800_wifi_target {
    /* Independent caller authority for active association and a previously
     * observed matching beacon. A scan result or numeric ID alone is no proof.
     * Copies remain immutable through connection/disconnection. No credentials. */
    uint64_t connection_authority, beacon_evidence;
    unsigned channel_index;
    enum aic8800_wifi_security security;
    uint8_t bssid[6], ssid[32], ssid_bytes;
};
enum aic8800_wifi_station_event_kind { AIC8800_WIFI_ASSOCIATION,
    AIC8800_WIFI_CONNECTION_REFUSED, AIC8800_WIFI_DISCONNECTION };
struct aic8800_wifi_station_event {
    enum aic8800_wifi_station_event_kind kind;
    enum aic8800_wifi_link link;
    uint16_t status, aid, frequency, request_ie_bytes, response_ie_bytes, bytes;
    uint32_t center_frequency1, center_frequency2, ac_parameters[4];
    uint8_t bssid[6], vif, ap_index, channel_index, qos, acm, band, width, ft_over_ds, reassoc;
    /* Entire source indication retained, including unspecified padding. Owned
     * by worker; borrowed only until generic transport consume. */
    const uint8_t *payload;
};
struct aic8800_wifi {
    struct aic8800_wifi_config config;
    struct aic8800_wifi_target target;
    struct aic8800_wifi_station_event station_event;
    enum aic8800_wifi_link link;
    uint64_t association_generation; /* Never reused during this lifetime. */
    uint8_t ap_index, peer_qos;
    uint8_t off_channel, associated_scan;
    uint16_t disconnect_reason;
    uint8_t station_accepted, station_indicated;
    uint8_t station_payload[852];
    const void *owner;
    enum aic8800_wifi_state state;
    enum aic8800_wifi_error error;
    uint64_t last_now, deadline, command_deadline, completion_deadline, confirm_ticks;
    uint32_t calibration_addresses[4], version[6];
    struct aic8800_wifi_scan_result result;
    struct aic8800_wifi_scan_summary summary;
    struct aic8800_wifi_scan_skips skips;
    uint16_t last_cfm_id, last_cfm_bytes, expected_cfm;
    uint16_t max_stations;
    /* is_5g_support from MM_SET_STACK_START_CFM. */
    uint8_t band_5g;
    /* Configured power save once the version reports the feature, else OFF. */
    uint8_t power_mode;
    /* A liveness request (aic8800_wifi_probe) in flight, which leaves the link up for data; and set when the firmware
     * confirms one. pktloss_detected is set by MM_PKTLOSS_IND on the associated AP until the next connect. */
    uint8_t probing, probe_answered, pktloss_detected;
    uint32_t pktloss_count;
    /* The answers to probes, the last AIC8800_WIFI_ANSWERS kept (answer n, counting from 0, at n % AIC8800_WIFI_ANSWERS),
     * and how many came: the firmware's rate_info for the station's transmissions (hal_desc.h union
     * rwnx_rate_ctrl_info: MCS bits 6:0, bandwidth 8:7, guard interval and preamble 10:9, format 13:11, retries
     * 31:29), its count of failed transmissions, and the RSSI of the frames it received from the access point (dBm). */
#define AIC8800_WIFI_ANSWERS 4u
    struct { uint32_t rate, failed; int8_t rssi; } answer[AIC8800_WIFI_ANSWERS];
    uint32_t answers;
    /* The channel-access (EDCA) parameters of each hardware queue (rwnx_tx.h: 0 background, 1 best effort, 2 video,
     * 3 voice) as edcaACxReg words (rwnx_main.c rwnx_cfg80211_set_txq_params: AIFSN bits 3:0, ECWmin 7:4, ECWmax 11:8,
     * TXOP limit in 32 us units from bit 12): ap_edca as the access point advertises them in its association response
     * (the WMM parameter element), ap_edca_found set when that element was there; and reported_edca as the firmware's
     * connection indication reports them (lmac_msg.h struct sm_connect_ind ac_param). */
    uint32_t ap_edca[4], reported_edca[4];
    uint8_t ap_edca_found;
    /* How long the access point keeps a station it hears nothing from, in units of 1000 TU (1.024 s): the BSS Max Idle
     * Period element of its association response (IEEE 802.11-2020 9.4.2.78), 0 without one. */
    uint16_t ap_max_idle;
    uint8_t initialized, phase, mac[6], max_vifs, vif, scan_done;
    /* Set once a channel may initiate (aic8800_wifi_permit_initiation): the scan then carries one zero-length SSID, the
     * wildcard, since the firmware takes a scan without any SSID to be passive. */
    uint8_t probe_wildcard;
    uint64_t scan_mask; /* the configured channels (bit i: channels[i]) the scan in progress covers, 0 for every one */
    uint8_t request[512], last_cfm[1024], frame[AIC8800_WIFI_FRAME_BYTES];
};
/* Zero storage, once only, no hardware access. All effects/resources remain
 * retained after fault. READY means management initialized, not association.
 * Serialized privileged owner; no reentry. No arbitrary command or RF writes. */
int aic8800_wifi_init(struct aic8800_wifi *, const struct aic8800_wifi_config *);
/* Every management command waits for its confirmation up to AIC8800_WIFI_CONFIRM_MS, the vendor's bound for SDIO
 * (rwnx_cmds.h RWNX_80211_CMD_TIMEOUT_MS), and never past the worker's deadline. ticks_per_ms: the owner's clock rate. */
#define AIC8800_WIFI_CONFIRM_MS 6000u
int aic8800_wifi_claim(struct aic8800_wifi *, const void *owner, uint64_t now, uint64_t deadline, uint64_t ticks_per_ms);
/* After the scan request is acknowledged, the firmware can exchange data on the home channel. */
int aic8800_wifi_waiting_for_confirmation(const struct aic8800_wifi *);
/* The station is associated. Only a connect, a disconnect or the firmware's own indication changes that: a scan or a
 * liveness request on the association (aic8800_wifi_scan, aic8800_wifi_probe) makes the worker busy and leaves the
 * link, its keys and its open port as they were, as the vendor's scan on a connected interface does
 * (rwnx_main.c rwnx_cfg80211_scan sends SCANU_START_REQ and touches nothing else). */
int aic8800_wifi_associated(const struct aic8800_wifi *);
/* A command of this worker is on its way to the chip or awaits its confirmation, so no other worker's command may go.
 * A scan the firmware has acknowledged leaves the command lane free while it runs: the vendor's command queue waits
 * for SCANU_START_CFM_ADDTIONAL only (rwnx_msg_tx.c rwnx_send_scanu_req), and key commands follow during the scan. */
int aic8800_wifi_command_pending(const struct aic8800_wifi *);
int aic8800_wifi_scan(struct aic8800_wifi *, const void *owner, uint64_t now, uint64_t deadline);
/* Let the configured channel of that index initiate radiation: its NO_IR flag goes. The caller derived that from the
 * regulatory rules of the country (apps/os/regdomain.c); the worker holds no rule itself. A channel that requires radar
 * detection refuses, whatever the caller derived. READY only; 1 when the channel may initiate afterwards. The scans that follow probe with the wildcard SSID, which draws an answer from every access point and puts no configured name on the air. */
int aic8800_wifi_permit_initiation(struct aic8800_wifi *, const void *owner, unsigned channel_index);
/* The same scan over a subset of the configured channels, in one request (bit i of mask: config.channels[i]; a bit past
 * channel_count or an empty mask refuses): a station that knows where its network was need not dwell on the other
 * channels. */
int aic8800_wifi_scan_channels(struct aic8800_wifi *, const void *owner, uint64_t now, uint64_t deadline,
    uint64_t mask);
/* Only the serialized transport owner admits these operations. Association
 * never means network readiness; WPA2 remains SECURITY_PENDING. */
int aic8800_wifi_connect(struct aic8800_wifi *, const void *, const struct aic8800_wifi_target *, uint64_t, uint64_t);
int aic8800_wifi_disconnect(struct aic8800_wifi *, const void *, uint16_t reason, uint64_t, uint64_t);
/* A liveness and transmit-statistics request on a station link: MM_GET_STA_INFO_REQ for the access point's station,
 * whose confirmation sets probe_answered, keeps the answer and returns the worker to READY with its link unchanged. Without one by the command timeout the worker faults, as for any command. */
int aic8800_wifi_probe(struct aic8800_wifi *, const void *, uint64_t now, uint64_t deadline);
/* The PHY rate in kbit/s this chip can expect from an access point, from its beacon or probe response's information
 * elements, its band (0 for 2.4 GHz, 1 for 5 GHz), the station's HE setting and the RSSI (aic8800_wifi.c). width_mhz, if not
 * NULL, receives the width in MHz the rate assumes. Used to choose among access points of one network. */
uint32_t aic8800_wifi_expected_kbit(uint8_t band, int he_enabled, int rssi_dbm, const uint8_t *ies, size_t bytes,
    unsigned *width_mhz);
/* The PHY rate in kbit/s of a station's rate_info word as the firmware answers a probe (struct aic8800_wifi answer: MCS bits
 * 6:0, bandwidth 8:7, guard interval 10:9, format 13:11, with the format numbering of hal_desc.h FORMATMOD_*: 0 non-HT, 2 and
 * 3 HT, 4 VHT, 5 and 6 HE). VHT and HE keep the stream count in MCS bits 6:4. 0 for a word the tables do not define (HE
 * extended range included). The layout is the vendor header's; no board answer has checked it yet. */
uint32_t aic8800_wifi_rate_kbit(uint32_t rate_info);
void aic8800_wifi_step(struct aic8800_wifi *, const void *owner, uint64_t now);
void aic8800_wifi_observe(struct aic8800_wifi *, const void *owner, uint64_t now);
int aic8800_wifi_sent(struct aic8800_wifi *, const void *owner);
/* 1 when the worker takes this message in its current state: aic8800_wifi_response then consumes it, holds it as an
 * event or stops on it, and never returns it unrelated. Also the dispatcher's claim (aic8800_dispatch.c), so the two
 * agree. p is NULL when the parser cannot bound the parameters; NULL w takes nothing. */
int aic8800_wifi_takes(const struct aic8800_wifi *, uint16_t id, const uint8_t *p, size_t bytes);
enum aic8800_wifi_event_kind { AIC8800_WIFI_NO_EVENT = 0, AIC8800_WIFI_EVENT_SCAN = 1, AIC8800_WIFI_EVENT_STATION = 2 };
enum aic8800_codec_result aic8800_wifi_response(struct aic8800_wifi *, const void *owner,
    const struct aic8800_sdio_response *, uint64_t now, unsigned *event_out);
void aic8800_wifi_stop(struct aic8800_wifi *, const void *owner, enum aic8800_wifi_error);
#endif
