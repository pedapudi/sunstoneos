#ifndef SUNSTONE_A733_RADIO_SESSION_H
#define SUNSTONE_A733_RADIO_SESSION_H
#include "a733_radio_platform.h"
#include "aic8800_firmware.h"
#include "aic8800_runtime.h"
#include "aic8800_supplicant.h"
#include "sunstone_net.h"
#ifdef SUNSTONE_NETWORK_TASK
#include "aic8800_netdev.h"
#endif
struct a733_radio_session_config {
    TaskHandle_t owner_task;
    uint64_t owner,bootstrap_deadline,runtime_lease_us,renew_margin_us;
    /* How long a passing platform proof stands (a733_radio_session_poll): zero proves on every poll. */
    uint64_t proof_us;
    struct aic8800_transport_config transport;
    struct aic8800_identity_admission bootstrap;
    struct aic8800_firmware_config firmware;
    struct aic8800_runtime_config runtime;
    struct aic8800_wifi_config wifi;
    /* Stop once the card is enumerated and borrowed: no transport setup, no register of the
     * module is written beyond enumeration, no firmware. The poll then reports ENUMERATED. */
    unsigned enumeration_only;
    /* With enumeration_only: also run the transport setup and read the module's chip-ID words (the
     * vendor's bootstrap write and both reads), then stop. The poll reports ENUMERATED once they are in. */
    unsigned identity_only;
    /* With enumeration_only: run through the firmware upload, stopping when the module confirms it started. */
    unsigned firmware_only;
};
enum a733_radio_session_result { A733_SESSION_PENDING,A733_SESSION_BUSY,
    A733_SESSION_MANAGEMENT,A733_SESSION_NETWORK,A733_SESSION_RETAINED,A733_SESSION_INVALID,
    A733_SESSION_LOST,A733_SESSION_ENUMERATED,A733_SESSION_DOWN };
/* Private, zero storage. One immutable task owns every platform/protocol/socket
 * polling call. Application tasks use the existing copied socket queues. All
 * object and blob lifetimes survive fault and stop; no reinit exists. */
struct a733_radio_session {
    struct a733_radio_session *self;
    struct a733_radio_session_config config;
    struct a733_radio_platform *platform;
    struct a733_radio_borrow borrow;
    struct aic8800_sdio_transport transport;
    struct aic8800_firmware firmware;
    struct aic8800_runtime runtime;
    struct aic8800_wifi wifi;
    struct aic8800_data data;
    struct aic8800_security security;
    struct aic8800_supplicant supplicant;
    struct aic8800_dispatch dispatcher;
    struct sunstone_net sockets;
#ifdef SUNSTONE_NETWORK_TASK
    /* The network task on this owner (aic8800_netdev.h), in place of the sockets' FreeRTOS+TCP, which stays idle. */
    struct aic8800_netdev netdev;
#endif
    atomic_uint busy;
    uint64_t deadline,last_now;
    /* Time spent proving the platform live (live) and in the network service (sunstone_net_poll_owned), on the
     * platform's microsecond clock, with the calls of each; the owner's profile reads them. */
    uint64_t live_calls,live_us,net_calls,net_us;
    uint64_t proven_at; /* when the platform proof last passed, while config.proof_us is set; 0 none */
    unsigned stage,fault,renew_pending;
    unsigned stop_requested;
    /* Where the first failure was decided: the source line of the fail call and the stage then. Zero while healthy;
     * an external retain records no line. */
    unsigned fail_line,fail_stage,fail_detail; /* fail_stage: the stage | detail << 9; the detail is a refusal group mask in ADOPT, otherwise the
                                         * transport error (3:0) and Wi-Fi error (6:4) of a live fault */
    unsigned bootstrap_only,reconnect_phase,reconnect_lost;
    uint64_t discarded_data; /* Ordinary frames received without a consumer. */
    uint64_t reconnect_deadline,reconnect_open;
    uint16_t reconnect_reason;
    struct aic8800_wifi_target reconnect_target;
    struct aic8800_supplicant_config reconnect_security;
};
/* Serialized owner request. Poll returns DOWN only after hardware shutdown.
 * The absolute deadline is never renewed. Held protocol records remain pinned;
 * all session admissions refuse after stop. WLAN DOWN alone does not prove the
 * Bluetooth peer stopped: that requires the separately authenticated PM2 reset. */
int a733_radio_session_stop(struct a733_radio_session *,uint64_t absolute_deadline_us);
int a733_radio_session_peer_stopped(struct a733_radio_session *);
/* An attached Bluetooth owner releases only after its protocol traffic ends.
 * Before release, held checks the existing firmware generation and resource
 * ownership without opening admission: 1 live, 0 contention, -1 fault/refusal.
 * Release is permanent and invalidates held. No-Bluetooth sessions need no
 * release call. Every operation is serialized on the session owner task. */
int a733_radio_session_stop_release(struct a733_radio_session *);
int a733_radio_session_stop_held(struct a733_radio_session *);
/* Pure init, before first platform poll. Requires the actual initialized
 * platform and immutable firmware blobs. Firmware identity is an expectation;
 * the actual transport reads it again before the engine can claim ownership.
 * All callbacks are bounded and non-reentrant; callback backing is separate
 * from the retained object graph. Constructors consume fresh storage even if
 * a later profile is refused; no partial initialization may be retried.
 * Runtime chip-ID and entropy callbacks remain real platform prerequisites;
 * no identifier, timer or deterministic entropy fallback is supplied. */
int a733_radio_session_init(struct a733_radio_session *,struct a733_radio_platform *,
    const struct a733_radio_session_config *);
/* Same actual firmware/runtime/dispatcher graph, without Wi-Fi management,
 * security or IP activation. No entropy or network credentials are required. */
int a733_radio_session_init_bootstrap(struct a733_radio_session *,struct a733_radio_platform *,
    const struct a733_radio_session_config *);
/* Owner-only authenticated completed firmware generation; 1 ready,0 pending/
 * contention,-1 invalid/fault. Readiness establishes bootstrap, not HCI. A
 * full session reports it too, also while Wi-Fi reconnects or recovers, so a
 * Bluetooth client on the same owner task shares the one firmware load. */
int a733_radio_session_bootstrap(struct a733_radio_session *,uint64_t *generation);
enum a733_radio_session_result a733_radio_session_poll(struct a733_radio_session *);
/* Owner-only external prerequisite failure. Closes network admission before
 * further protocol work and retains the existing complete resource graph. */
enum a733_radio_session_result a733_radio_session_retain(struct a733_radio_session *);
/* Serialized owner task only. Each admission directly authenticates the real
 * platform borrow. Deadlines must fit the current runtime lease. RF, association
 * and open-port authority remain explicit lower-layer inputs. */
/* Healthy reconnect with fixed IPv4 or DHCP to an admitted access point of the
 * same network: same SSID and security, any BSSID and admitted channel, with
 * that access point's beacon evidence and, for WPA2, its RSN configuration.
 * The same access point remains admitted. All sockets must have completed
 * CLOSE and every copied reply must be consumed. New submissions stay closed
 * until the same IP interface publishes a fresh address. Fault/unsolicited loss
 * is refused. DHCP restarts in the IP task; security config is required for WPA2.
 * Success admits bounded work; poll returns PENDING until NETWORK is restored. */
int a733_radio_session_reconnect(struct a733_radio_session *,const struct aic8800_wifi_target *,
    const struct aic8800_supplicant_config *,uint64_t open_authority,uint16_t reason,uint64_t deadline);
/* Poll returns LOST while the network is offline after a clean unsolicited
 * disconnection (see aic8800_network_lost). Recovery admits the same targets
 * and credentials as reconnect, so it may roam to another access point. It
 * skips port closure, the pairwise delete and the disconnect command, deletes
 * group keys, then reassociates, retrying refused or failed associations until
 * the deadline, and restores the address as reconnect does. Sockets survive;
 * their requests wait or time out meanwhile. */
int a733_radio_session_recover(struct a733_radio_session *,const struct aic8800_wifi_target *,
    const struct aic8800_supplicant_config *,uint64_t open_authority,uint64_t deadline);
int a733_radio_session_scan(struct a733_radio_session *,uint64_t deadline);
int a733_radio_session_connect(struct a733_radio_session *,const struct aic8800_wifi_target *,uint64_t deadline);
int a733_radio_session_disconnect(struct a733_radio_session *,uint16_t reason,uint64_t deadline);
int a733_radio_session_authorize_open(struct a733_radio_session *,uint64_t record);
int a733_radio_session_start_security(struct a733_radio_session *,const struct aic8800_supplicant_config *,uint64_t deadline);
/* Config must name this session's transport, dispatcher and recorded owner task.
 * Real entropy providers and completed data/security authorization are required.
 * Actual FreeRTOS+TCP and bounded socket queues stay on the same polling task. */
int a733_radio_session_start_network(struct a733_radio_session *,const struct sunstone_net_config *);
/* Owner task. Return a network that the IP task has acknowledged offline (sunstone_net_offline, then
 * aic8800_network_offline_ready) to the management layer: the sockets stay attached but idle, and ordinary frames are
 * counted and discarded again until the session stops. With the network task, the first call stops its passes and a
 * later one parks once its last transfer has left (aic8800_netdev_park). 1 when parked; 0 while the fence is
 * outstanding or the session is in another state. */
int a733_radio_session_park_network(struct a733_radio_session *);
/* Copies are independent of the entire retained session/platform graph and blobs.
 * Event/diagnostic copies remain available after fault; their bytes grant no RF
 * or network authority. Scan completion requires a healthy runtime. */
int a733_radio_session_take_event(struct a733_radio_session *,struct aic8800_dispatch_event *);
int a733_radio_session_take_record(struct a733_radio_session *,struct aic8800_dispatch_record *);
int a733_radio_session_take_scan(struct a733_radio_session *,struct aic8800_wifi_scan_summary *);
#endif
