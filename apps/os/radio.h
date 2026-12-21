#ifndef SUNSTONE_BOARD_RADIO_H
#define SUNSTONE_BOARD_RADIO_H
#include "a733_native_usb.h"
#include "a733_radio_platform_native.h"
#include "a733_radio_result.h"
#include "a733_radio.h"
#include "a733_radio_events.h"
#include "identity.h"
struct board_radio_config {
    struct a733_native_usb *shared;
    struct a733_radio_platform_config platform;
    struct a733_radio_config station;
    struct aic8800_wifi_target target;
    struct aic8800_supplicant_config security;
    struct sunstone_net_config network;
    const struct board_radio_chip_id *chip_id;
    atomic_uint *recovery_state; /* Same latch as actual hardware reload CAS. */
    uint64_t startup_deadline_us,association_timeout_us,security_timeout_us;
    /* The staged service. A nonnull report_memory.allocate makes the owner scan
     * once the management layer is ready, before any association, and record
     * every stage in the report (board_radio_report). scan_timeout_us bounds the
     * scan. scan_only runs no association and needs no entropy, target,
     * credential or network profile: the owner stops at BOARD_RADIO_SCANNED.
     * first_run_guard asks the platform for its first-run guard. */
    struct a733_radio_allocator report_memory;
    uint64_t scan_timeout_us;
    unsigned scan_only,first_run_guard;
    /* The association stage (BOARD_RADIO_STAGE_ASSOCIATE), on a scan-only owner: after the scan the owner picks the access
     * point that carries the stored credential's SSID, joins it on its scan channel and runs the four-way handshake with the
     * CE owner's entropy (apps/os/ce.c; UNQUALIFIED, bring-up only), then stops at SCANNED with the supplicant authorized.
     * No address is requested. connect_timeout_us bounds the authentication and association exchange; security_timeout_us the
     * four-way handshake; both stop at the startup deadline. */
    unsigned associate;
    uint64_t connect_timeout_us;
    /* The address stage (BOARD_RADIO_STAGE_ADDRESS), on an associating owner: once the supplicant authorizes, the owner
     * starts the network with DHCP, the client resolves one name through the leased DNS server, and the owner then parks
     * the network (no release is sent) and stops at SCANNED.
     * address_timeout_us bounds the stage from the network's start: the lease, the resolve and the fence. The network's
     * random numbers come from words the owner draws from the association stage's CE entropy (UNQUALIFIED, bring-up
     * only). resolve_name names the host the client resolves (resolve_bytes long, no terminator); the client submits the
     * one resolve when the network starts, and it waits in the network task until the lease is published. */
    unsigned address;
    uint64_t address_timeout_us;
    const char *resolve_name;
    unsigned resolve_bytes;
    TickType_t resolve_timeout; /* The resolve's bound in ticks, from the network's start: the lease and the lookup. */
    /* The data stage (BOARD_RADIO_STAGE_DATA), on an address-stage owner: when the resolve returns an address, the client
     * opens a TCP connection to it on port 80, sends data_request (data_request_bytes long, at most one network payload),
     * and receives an HTTP response whose body is data_body_bytes long, then closes the socket. The owner waits for the
     * exchange before the offline fence; the stage's bound is the traffic's end (apps/os/board-radio.c traffic_bound), and
     * the client's own bound ends early enough for the close and the fence. */
    unsigned data;
    const char *data_request;
    unsigned data_request_bytes;
    uint32_t data_body_bytes;
    /* With data: first ask the local network for a measurement peer (tools/lan_peer.py) by one UDP broadcast, repeated;
     * when one answers, the exchange runs with it in place of the HTTP request (apps/os/board-radio.c, lan_submit). */
    unsigned lan;
    /* The serve stage (BOARD_RADIO_STAGE_SERVE), on an address-stage owner: after the resolve, the network stays up for the
     * OS services' calls (sunstone_net.h struct sunstone_net_call) until one fence bound before the startup deadline,
     * which ends the stage normally: the network parks inside the stage's bound and the module shuts down in order. */
    unsigned serve;
    /* The run the ask and answer name: the boot's epoch (os_boot()->epoch, set by apps/os/radio.c), which the runner draws
     * at each launch and stages in the boot contract (tools/board_images.py), and which the peer reads from the run's
     * prepared plan (tools/lan_peer.py entry_epoch). Another run's peer, started early or for another board, does not
     * answer. */
    uint64_t lan_run;
    /* Stop after enumeration (no four-bit widening, no transport, no firmware), for the smallest
     * probe; the owner then reports BOARD_RADIO_SCANNED with the report at stage enumerated. */
    unsigned enumeration_only;
    unsigned four_bit; /* With enumeration_only: still widen to four bits at 25 MHz (the firmware upload needs it). */
};
enum board_radio_result { BOARD_RADIO_PENDING,BOARD_RADIO_NETWORK,
    BOARD_RADIO_RETAINED,BOARD_RADIO_INVALID,BOARD_RADIO_SCANNED,BOARD_RADIO_DOWN };
struct board_radio {
    struct board_radio *self;
    struct board_radio_config config;
    struct a733_radio_platform_native native;
    struct a733_radio_platform platform;
    struct a733_radio station;
    struct a733_radio_events events;
    uint64_t event_until,event_caller_limit,event_caller_due;
    unsigned client_registered,client_retry;
    unsigned event_ready,event_before_stage;
    /* The radio's interrupt and wake counts at the end of the pass that completed the last command write, and that
     * write's completion time: the base of the transport trace's counts. */
    uint64_t trace_interrupts,trace_wakes,trace_tx_at;
    atomic_uint failed,network_started;
    atomic_uint client_status,verified_received;
    const struct board_radio_profile *startup_profile;
    uint64_t client_ticket,client_handle,listener_handle;
    size_t client_sent,client_received;
    unsigned client_stage,client_pending,client_error;
    struct sunstone_net_request client_request;
    struct sunstone_net_reply client_reply;
    /* Owner-task diagnostic copies. Events drain before socket clients exist
     * and during link recovery; only the latest copy is kept, with explicit
     * consumed counts (startup events are counted before ONLINE only). */
    struct aic8800_dispatch_event startup_event;
    struct aic8800_dispatch_record diagnostic;
    uint64_t startup_events,diagnostic_records;
    unsigned stage,constructed,scan_started,scan_done;
    /* A failure in progress: the first retain starts the failure shutdown, and each later one drives it until it
     * is done or its bound passes; only then is the failure final. */
    unsigned failing;
    uint64_t failing_since;
    struct a733_radio_report report;
    uint64_t operation_deadline;
    /* The association stage: the best scan result with the credential's SSID and its RSN element, the entropy source's
     * start, and the progress that goes into the record. Nothing here holds an SSID, a key or a credential byte. */
    struct a733_radio_assoc assoc;
    uint8_t cand_bssid[6],cand_rsn[256];
    uint16_t cand_frequency,cand_rsn_bytes;
    int8_t cand_rssi;
    uint32_t cand_kbit; /* the chosen candidate's expected rate (aic8800_wifi_expected_kbit) */
    uint8_t cand_width; /* the width that rate assumes: 0 20 MHz, 1 40 MHz, 2 80 MHz */
    /* The RSN summary in the record: whether one is set, and the RSSI of the result it came from. */
    uint8_t rsn_recorded;int8_t rsn_rssi;
    /* The last join (apps/os/wifi-card.h os_last_join_get): the first scan of a boot covers the channels where the
     * remembered network was seen, in one request, and accepts only that network (narrow, narrow_index, narrow_mask: bit i
     * for channel i of the profile); narrow_done once that first scan has begun. The scan records the channels where the
     * network it will choose is seen (seen_card, seen_mask); seen_full once a full scan completed, whose set the join
     * saves. The join is written once the lease is known (join_saved). */
    uint8_t narrow,narrow_done,narrow_retry,join_saved,region_applied,seen_full; /* region_applied: the locale's territory's channels were opened for probing (region_apply) */
    int narrow_index,seen_card;
    uint64_t narrow_mask,seen_mask,retry_mask; /* retry_mask: the channels of the second look, which keeps seen_mask */
    unsigned cand_found,entropy_begun,wiped; /* wiped: the credential-derived memory was zeroed; the station is not polled again */
    /* The address stage. The network's random words: the owner draws them from the CE reservoir (whose calls are owner-only)
     * and the network task takes them when it starts; one producer and one consumer, so the two counters need no lock. */
    uint32_t net_random[16];
    atomic_uint net_random_put,net_random_take,net_random_short;
    /* The client's resolve outcome (enum sunstone_net_result + 1, 0 while pending), whether it returned an address, and
     * the owner's progress: network started, offline requested. */
    atomic_uint address_result,address_resolved;
    uint64_t serve_fence_by; /* extended bound after the address stage succeeds */
    bool serve_ended; /* the drained SSH service requested the normal address-stage fence early */
    unsigned address_started,address_offline;
    /* The data stage's client state: the step, the resolved peer (zeroed when the exchange ends), the request bytes sent,
     * progress through the response header's closing blank line, its first bytes, the socket, and the times the
     * measures start from. The owner reads data once data_done is set. */
    struct a733_radio_data data;
    uint8_t data_peer[4],data_head[12];
    unsigned data_step,data_sent,data_match;
    uint64_t data_handle,data_at,data_first;
    uint32_t data_sample_ms; /* the next 100 ms mark of the download's byte samples (radio.c data_received) */
    /* The owner's 100 ms samples of the download (radio.c sample_follow): the last sample's time, the phase's start and
     * the counts at the last sample. */
    uint64_t sample_at,sample_origin,sample_last[23],station_sampled;
    atomic_uint data_done;
    /* The progress trail (board_radio_trail), written as each task goes: the client's at the end of each of its passes,
     * the owner's at the end of each of its polls, with the class of that poll's station result. */
    atomic_uint trail_client,trail_owner;
    unsigned trail_result;
    uint64_t trail_sent,trail_received; /* the network's counts at the owner's last trail */
    /* The owner's passes and waits for the record's flow section (a733_radio_flow; radio.c flow_pass, flow_record): times
     * in host ticks (last_now), wait_max in microseconds. */
    struct board_radio_flow {
        uint32_t passes,passes_tx,passes_rx;
        uint64_t sent,received,last_tx_us,last_rx_us,stall_max,rx_gap_max,wait_max;
        uint8_t last_tx,last_rx,max_tx,max_rx,wait_reason,last_wait_reason,stall_reason,stall_credit,stall_depth;
    } flow;
    /* The exchange's time split window, which the client sets and the owner follows: 1 open, 2 closed. The HTTP
     * exchange opens it at its first request and closes it at its end; the local peer's, around its download. */
    atomic_uint data_window;
    /* The local peer's exchange (config.lan): its step, the peer's address (zeroed when the exchange ends), the socket,
     * the discovery's attempts and start, the bytes of the current phase, and the frame stream's state: its origin, the
     * next slot, the current frame's bytes taken, the frames skipped, the current frame's header and the time the client
 * waits until before the next slot. */
    unsigned lan_step,lan_attempts,lan_bytes,lan_frame,lan_frame_bytes,lan_skipped;
    /* The local exchange uploads BOARD_RADIO_LAN_UPLOADS times, first with the transport's reference flow control and
     * then with its current one (aic8800_sdio_transport.h flow_reference); after each, the owner asks the firmware for the station's transmit
     * statistics and the client sends them to the peer. lan_round: uploads done. station_wanted (client) and
     * station_done (owner): the round asked for and answered. station_rate, station_failed: each round's answer, written
     * by the owner before station_done. The owner's own: flow_set once it has chosen the reference flow control,
     * station_asking what its request in flight is for (0 none, 1 a round, 2 a sample), station_index each round's
     * answer number (counting from 1).
     * From the first upload to the exchange's end (sampling, set by the client) the owner asks for the statistics every
     * STATION_US (radio.c station_poll): sample_due, the next, on the deadline clock. The CPU0 supervisor's stall
     * watch (board_radio_watch) keeps its own state in watch. */
    unsigned lan_round;
    /* The uploads: one with the reference flow control, then one with the current one. Each lasts as long as the
     * peer's go message asks (lan_up_until), at least 6 s, so a congestion-controlled sender reaches its steady state;
     * a third would end the exchange past the startup deadline (BOARD_RADIO_STARTUP_US, 50 s). Repeats come from
     * repeated runs. */
#define BOARD_RADIO_LAN_UPLOADS 2u
    atomic_uint station_wanted,station_done,sampling;
    uint32_t station_rate[BOARD_RADIO_LAN_UPLOADS],station_failed[BOARD_RADIO_LAN_UPLOADS];
    uint8_t flow_set,station_asking,station_index[BOARD_RADIO_LAN_UPLOADS];
    uint64_t sample_due;
    /* Written only by board_radio_watch: the next sample's time, the frames on the bus when sampling began and at
     * sent_at (when the count last changed), the last three samples (newest first) and done once it has failed. */
    struct board_radio_watch {uint64_t due,origin,sent,sent_at;uint32_t samples[3];uint8_t done;} watch;
    /* The local exchange's phases (struct a733_radio_phases): lan_phase, set by the client, is the phase under way
     * (1 to 4, 5 after the last, 0 before the first). The owner follows it (radio.c phase_follow): phase_seen the
     * phase it is timing, phase_at its start, phase_base the counts then, phase_wait its blocked time by reason. */
    atomic_uint lan_phase;
    unsigned phase_seen;
    uint64_t phase_at,phase_base[12],phase_wait[4];
    /* Owner profile counts since the network started: passes, station polls, and microseconds in each. */
    uint64_t profile[4];
    struct a733_radio_phases phases;
    uint8_t has_phases;
    /* The data path's event timeline (radio_timeline.h): started at the owner's first wait online, logged by the
     * transport, the network and the owner, and carried in the record. Its storage, about 400 KiB, belongs to the
     * image that publishes the record (apps/os/radio_scan.c board_radio_timeline); NULL in every other image. */
    struct radio_timeline *timeline;
    /* Why event_work last answered work or a matured deadline, for the timeline's wake events: 0 it did not, 1 a
     * software event, 2 the caller's limit, 3 the station sample due, 4 the certificate refused with the deadline
     * passed (platform waits), 5 the transport has work, 6 a deadline passed, 7 the certificate at the observation
     * cadence, 8 the card not yet ready, 9 the controller's events, 10 the certificate at the final wait, 11 the network
     * task has work (aic8800_netdev_work). */
    uint8_t wake_cause;
    uint8_t lan_peer[4],lan_head[16],lan_go[3];
    uint64_t lan_handle,lan_at,lan_origin,lan_until,lan_up_until;
    /* The data stage's time split (struct a733_radio_timing): the owner's running wait counts, in microseconds where
     * they are times, and both these and the controller's counts as they stood when the window opened. timing_state:
     * 0 not open, 1 open, 2 closed and recorded in timing. */
    struct board_radio_waits { uint64_t card,idle,sched,other,irq_wakes,other_wakes,budget_ends; } waits,waits_at;
    struct sunxi_sdio_counts counts_at;
    struct a733_radio_timing timing;
    uint64_t timing_at;
    unsigned timing_state;
    /* Recovery state machine (radio.c recover_poll): 0 while healthy. It retries a lost link and every acquisition
     * that ended without one. retry_kind names the wait in progress (radio.c retry_wait_us); conn_failures and
     * auth_failures are wpa_supplicant's consecutive connection and authentication failure counts. */
    uint8_t recover,recover_attempts,recover_rescan,retry_kind,conn_failures,auth_failures;
    uint8_t wifi_changed;   /* the configured networks changed since the last scan began */
    uint32_t recover_count;
#ifdef SUNSTONE_A733_OS
    uint64_t online_since_us, status_measured_us; /* current IPv4 address and signal sample timestamps */
    uint64_t status_received_bytes, status_sent_bytes; /* sampled on request and address changes */
    uint32_t status_address, status_answer;
#endif
    uint64_t recover_backoff_until,recover_step_deadline,recover_started_us,recover_restored_us;
#ifdef SUNSTONE_RADIO_TEST_REASSOCIATE
    atomic_uint reassoc_trigger; /* 0 idle, 1 client requested disconnect, 2 owner triggered */
    uint8_t reassoc_done;
#endif
    /* The client's operation on the network task (aic8800_netdev.h), one at a time, as the service's requests
     * (sunstone_net.h) so the exchange's steps stay the same. Bytes move on the socket's rings from the client's core;
     * the owner opens, connects, closes and resolves (radio.c owner_serve), asked through net_op and answered through
     * net_done (the operation's number << 8 | its result + 1), each followed by a task notification. */
    struct sunstone_net_request net_q;
    struct ss_sock net_sock;
    struct net_sock *net_socket;
#ifdef SUNSTONE_NET_TCP_TRACE
    struct tcp_samples {uint64_t n,flight,unsent,flight_max,unsent_max;} tcp_samples[2]; /* radio.c tcp_sample */
#endif
    atomic_uint net_op,net_done;
    /* The OS services' calls (board-radio.c owner_calls): taken by the owner from the queue in posting order, and kept
     * here until it can perform them. */
    struct sunstone_net_call *call_pending;
    uint32_t net_number,net_addr,net_answer,net_resolving;
    uint16_t net_port;
    uint8_t net_open,net_udp,net_wait,net_posted;
    uint64_t net_until;
    char net_name[SUNSTONE_NET_NAME_BYTES];
    unsigned net_resolves;
};
/* The native event image replaces the radio owner's final tick wait with
 * this call. The reference composition returns 0 and keeps its old policy.
 * A negative result is a retained event-source failure. */
int board_radio_owner_wait(struct board_radio *,uint64_t caller_limit);
int board_radio_client_wait(struct board_radio *);
void board_radio_irq(struct board_radio *);
/* Pointer-free immutable boot profile, which the OS reads from the card's volume (apps/os/radio_profile.c).
 * Evidence describes actual external qualification; no field qualifies CE.
 * Firmware addresses name retained read-only image spans, not upload commands. */
/* Versions 3 to 6 were the full station: 3 and 4 ran one outgoing TCP exchange, 5 and 6 listened (4 and 6 were the supervised
 * uploads). Their exchanges ran on a socket service that no longer exists, so admission refuses them: a stored profile of
 * those versions is recognised by the number and rejected, not misread as a scan profile. */
#define BOARD_RADIO_PROFILE_VERSION 3u
#define BOARD_RADIO_PROFILE_SUPERVISED_VERSION 4u
#define BOARD_RADIO_PROFILE_LISTENER_VERSION 5u
#define BOARD_RADIO_PROFILE_LISTENER_SUPERVISED_VERSION 6u
/* Scan-only: no WPA2 target, crypto engine or TCP exchange. Version 8 is the supervised upload. */
#define BOARD_RADIO_PROFILE_SCAN_VERSION 7u
#define BOARD_RADIO_PROFILE_SCAN_SUPERVISED_VERSION 8u
#define BOARD_RADIO_PROFILE_BYTES 1872u
#define BOARD_RADIO_PROFILE_RESPONSE_BYTES_OFFSET 1336u
#define BOARD_RADIO_PROFILE_NETWORK_OFFSET 1856u
#define BOARD_RADIO_PROFILE_MAGIC UINT64_C(0x3152464f52545353)
struct board_radio_profile {
    uint64_t magic;uint32_t version,bytes;
    uint64_t platform_authority,ce_authority,secure_ce_authority,entropy_record;
    uint64_t characterization_record,startup_test_record,health_enable_epoch;
    uint32_t chip_id[4];
    uint8_t platform_evidence[32],ce_evidence[32],entropy_evidence[32];
    struct a733_radio_platform_config platform;
    uint64_t ce_reserved[12]; /* Preserves the 1,872-byte radio-profile.bin wire layout (96 bytes at offset 336). */
    uint64_t firmware_address[4],firmware_bytes[4];
    struct aic8800_radio_identity radio_identity;
    struct aic8800_transport_config transport;
    struct aic8800_identity_admission bootstrap;
    struct aic8800_wifi_config wifi;
    struct aic8800_wifi_target target;
    uint8_t pmk[32],ap_rsn[256];uint16_t ap_rsn_bytes;
    uint8_t address[4],netmask[4],gateway[4];
    uint64_t station_owner,bootstrap_deadline_us,unused[2]; /* unused: written as zero; nothing reads it */
    uint64_t binding_timeout_us,command_timeout_us,refill_timeout_us,tx_timeout_us;
    uint64_t startup_deadline_us,association_timeout_us,security_timeout_us;
    uint32_t queue_timeout_ticks,client_timeout_ticks;
    uint64_t client_deadline_us;
    uint8_t peer_address[4];uint16_t peer_port,request_bytes,response_bytes,tcp_mode;
    uint8_t request[256],response[256];
    _Alignas(8) uint8_t network_dhcp;
    uint8_t network_dns[4],network_reserved[3];
    uint32_t address_timeout_ticks,lease_cap_ticks;
};
/* Profile version 7 is a scan-only station; see radio.c. Inline so that every image that
 * links the board composition has it without linking the radio owner. */
/* How far a scan-only station runs before it shuts down: the scan itself (0), SDIO enumeration with the
 * vendor and device ID read (1), enumeration plus the module's chip-ID words (2), or through the firmware upload to the module's start confirmation (3). The profile carries it
 * in the first reserved byte after the network fields, so no wire layout changes. */
#define BOARD_RADIO_STAGE_SCAN 0u
#define BOARD_RADIO_STAGE_ENUMERATE 1u
#define BOARD_RADIO_STAGE_IDENTITY 2u
#define BOARD_RADIO_STAGE_FIRMWARE 3u
/* Stage 4 (standalone CE entropy-only probe) is removed; stages 5 to 8 exercise CE bring-up, refills and retirement. */
/* 5: the full radio run through association with the stored credential's network and the four-way handshake (profile byte
 * network_reserved[1] must be 1: the entropy is unqualified, for bring-up only). Scan profiles use association_timeout_us for
 * the scan, refill_timeout_us for the authentication and association exchange, security_timeout_us for the handshake and
 * command_timeout_us for the supplicant's commands. */
#define BOARD_RADIO_STAGE_ASSOCIATE 5u
/* 6: the association stage, then DHCP and one DNS lookup through the leased server (the same unqualified entropy, byte 1
 * is 1). The profile sets network_dhcp, address_timeout_ticks and lease_cap_ticks, tx_timeout_us and queue_timeout_ticks
 * for the network, and client_timeout_ticks for the resolve. */
#define BOARD_RADIO_STAGE_ADDRESS 6u
/* 7: the address stage, resolving the data host's name, then one HTTP GET over TCP to it (apps/os/board-radio.c), or, when
 * a measurement peer on the local network answers first, a measured exchange with that peer. The profile is the address
 * stage's. */
#define BOARD_RADIO_STAGE_DATA 7u
/* 8: the address stage, then the network stays up for the OS services' sockets (an SSH server's) until the traffic's
 * end (apps/os/board-radio.c traffic_bound), which ends the stage normally. The profile is the address stage's. */
#define BOARD_RADIO_STAGE_SERVE 8u
static inline int board_radio_stage_associates(unsigned stage)
{return stage>=BOARD_RADIO_STAGE_ASSOCIATE&&stage<=BOARD_RADIO_STAGE_SERVE;}
static inline int board_radio_stage_addresses(unsigned stage)
{return stage==BOARD_RADIO_STAGE_ADDRESS||stage==BOARD_RADIO_STAGE_DATA||stage==BOARD_RADIO_STAGE_SERVE;}
static inline unsigned board_radio_profile_stage_limit(const struct board_radio_profile *f){return f->network_reserved[0];}
/* Whether the radio runs the Wi-Fi station, asked once when the radio is built. The radio owner owns the module for
 * every client of it; without the station the radio runs only to the firmware stage and holds the module there for the
 * Bluetooth controller. Every image runs the station (the default in radio.c). */
int board_radio_station(void);
/* Whether [address, address+bytes) may hold a firmware image (the weak default in radio.c is the board image's
 * published span; the OS image answers for the memory it read the files into). */
int board_radio_firmware_placed(uint64_t address,uint64_t bytes);
/* The stage the radio runs to: the profile's limit with the station, the firmware stage without it. */
static inline unsigned board_radio_stage(const struct board_radio_profile *f)
{return board_radio_station()?board_radio_profile_stage_limit(f):BOARD_RADIO_STAGE_FIRMWARE;}
static inline int board_radio_profile_scan_only(const struct board_radio_profile *f)
{return f&&f->version==BOARD_RADIO_PROFILE_SCAN_VERSION;}
/* Wire timing fields are 32-bit ticks, widened into the actual TickType_t.
 * Fixed addressing has no acquisition/lease timer; optional DNS is independent. */
static inline int board_radio_profile_network_valid(const struct board_radio_profile *p)
{
    if(!p||p->network_dhcp>1||p->network_reserved[2])return 0;
    /* Byte 1 declares unqualified entropy, on the association, address and data stages only. */
    if(p->network_reserved[1]!=(board_radio_stage_associates(p->network_reserved[0])?1u:0u))return 0;
    /* Only scan profiles (7, and 8 as the supervised upload) are admitted; versions 3 to 6 are refused. */
    if(p->version!=BOARD_RADIO_PROFILE_SCAN_VERSION&&p->version!=BOARD_RADIO_PROFILE_SCAN_SUPERVISED_VERSION)return 0;
    /* Byte 0 is the stage limit (stage 4 is unassigned). */
    if(p->network_reserved[0]>BOARD_RADIO_STAGE_SERVE||p->network_reserved[0]==4u)return 0;
    /* A profile asks for an address on the address, data and serve stages only, and then always through DHCP. */
    if(p->network_dhcp!=(board_radio_stage_addresses(p->network_reserved[0])?1u:0u))return 0;
    /* The scanning station runs no TCP exchange of its own: the peer fields stay unused. */
    if(p->tcp_mode)return 0;
    if(!p->network_dhcp)return !p->address_timeout_ticks&&!p->lease_cap_ticks;
    return p->address_timeout_ticks&&p->lease_cap_ticks&&
        (TickType_t)p->address_timeout_ticks<=portMAX_DELAY/2&&
        (TickType_t)p->lease_cap_ticks<=portMAX_DELAY/2;
}
/* Keep beside the actual shared native_usb provider, outside radio/source
 * storage. Every future cached-pool or CE consumer must share pool_mutex. */
struct board_radio_ce_provider {
    struct a733_native_usb *shared;
    const struct board_radio_profile *profile;
    unsigned used;
};
/* Authenticated profile/span admission occurs in board startup before this
 * constructor. All supplied bytes/objects remain immutable or owned forever. */
int board_radio_startup(struct board_radio *,struct a733_native_usb *,
    struct board_radio_ce_provider *,const void *provider_state,size_t provider_bytes,
    const struct board_radio_profile *,const uint8_t digest[32],const struct board_radio_chip_id *,
    TaskHandle_t owner,TaskHandle_t client,atomic_uint *recovery_state);
/* The address and data stages' progress as the client and the owner last wrote it, for a failure record when the stage
 * fails or its owner has stopped (apps/os/radio_scan.c, apps/os/radio.c). Any task may read it. Bits:
 *   31:28 the local exchange's step (LAN_OPEN_UDP 1 to LAN_REPORT 15 in apps/os/board-radio.c; 0 before it starts;
 *         the upload's end also reads 15)
 *   27:23 bytes the stack has taken in that step's phase (upload, download or the current frame), 128 KiB units, at
 *         most 31
 *   22:21 the owner's last station poll: 0 advanced or waited, 1 BUSY (a shared lock or clock held elsewhere), 3 any
 *         other result (2 is unused)
 *   20:16 the chip's free buffers at the last reading a data frame took, at most 31
 *   15    clear: the association tail that the same failure value carries before this stage sets it
 *   14    a data frame is held for buffers (it waits for a timer or a received record to read the count again)
 *   13:11 the chip's receive status (function 1 register 4) at the transport's last read of it, at most 7: nonzero
 *         means frames wait in the chip for the host
 *   10    the controller's SDIO card-interrupt bit is set in its raw status (RINT), read at the trail
 *   9     the card interrupt is enabled in the controller's mask (IMASK), read at the trail
 *   8     the host driver holds a card interrupt it has seen and not acknowledged (sdio_pending), which masks it
 *   7     the transport waits for the card interrupt (irq_wait) rather than reading the status on a timer
 *   6:5   data frames the owner's last poll put on the bus, at most 3
 *   4:3   received frames that poll handled, delivered to the network or dropped, at most 3
 *   2:1   frames the network task holds for transmission (aic8800_netdev_tx_depth), at most 3
 *   0     set when that poll came at or after the stage's bound (the address and data stage's own, else the startup's)
 * A receive status above 0 with no card interrupt latched, enabled or pending names a lost interrupt. */
uint32_t board_radio_trail(const struct board_radio *);
uint32_t board_radio_state(const struct board_radio *);
/* The stall watch (radio.c): called by the CPU0 supervisor about every 20 ms with the system counter in microseconds. */
void board_radio_watch(struct board_radio *,uint64_t now_us);
/* Configured client task: one bounded TCP open/connect/send/checked receive/
 * close exchange. Returns0 pending,1 complete,-1 retained failure. */
int board_radio_client_poll(struct board_radio *);
/* Copied terminal status/count for the board's existing result frame. Complete
 * requires every expected byte compared and actual socket CLOSE completion. */
int board_radio_client_result(const struct board_radio *,unsigned *verified_bytes);
/* Owner-only board cutoff. Latches reload refusal before application failure;
 * subsequent owner polls advance only resource/CE retention metadata. */
enum board_radio_result board_radio_external_failure(struct board_radio *);
/* Serialized boot, after shared providers, CE client and real task handles.
 * Fresh retained storage; failed construction consumes this lifetime. */
int board_radio_init(struct board_radio *,const struct board_radio_config *);
/* Same actual radio owner each iteration; existing PMIC task polls its provider.
 * ONLINE recovers from a clean unsolicited link loss with the admitted target
 * and credentials, bounded by the association, security and DHCP address
 * timeouts; PENDING is reported until the address returns. */
enum board_radio_result board_radio_poll(struct board_radio *);
/* Radio owner, when the radio could not be built: end every call waiting in the OS services' queue as a lost link and
 * take no more. */
void board_radio_refuse_calls(void);
/* Begin shutting the module down, for a normal return. Owner task only, from the
 * terminal scanned stage of a scan-only station, with the transport idle: no
 * pending host request, no held record. From then on the owner polls only the
 * platform's shutdown, whose every step is read back (a733_radio_platform_shutdown),
 * and board_radio_poll reports BOARD_RADIO_DOWN when it is done. Returns 0 and
 * changes nothing if the station is not in that state. */
int board_radio_shutdown(struct board_radio *,uint64_t deadline_us);
/* The staged service's report: the stage reached and what was observed on the way.
 * Valid after init when report_memory was supplied, else NULL. Owner task only;
 * a host reads it through a733_radio_report_encode. */
const struct a733_radio_report *board_radio_report(const struct board_radio *);
/* Owner-only terminal copies and credential erasure after the station stops. No
 * device poll, retain, command or deadline extension occurs here. */
enum board_radio_result board_radio_stop_result(struct board_radio *,enum a733_radio_state);
/* Existing copied bounded socket queues; call from configured client tasks. */
/* Existing radio owner task only. Quiescent sockets, healthy IPv4
 * WPA2 profile (fixed or DHCP); same admitted target/credentials, new association/RSN state.
 * board_radio_poll advances it and reports PENDING until address publication. */
#endif
