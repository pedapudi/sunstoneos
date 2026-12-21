#ifndef SUNSTONE_A733_RADIO_H
#define SUNSTONE_A733_RADIO_H
#include "a733_radio_platform.h"
#include "aic8800_firmware.h"
#include "aic8800_runtime.h"
#include "aic8800_supplicant.h"
#include "sunstone_net.h"
/* The AIC8800 station over SDIO: the platform (power, pins, SDC1), the transport, the firmware upload, the runtime and
 * the Wi-Fi, data, security and network layers, run by one owner task. The bring-up (transport setup, identity reads,
 * firmware upload) is bounded by bootstrap_deadline; once the firmware has started, the runtime has no deadline of its
 * own, and each operation (scan, connect, security, ...) is bounded by the deadline its caller passes. */
struct a733_radio_config {
    TaskHandle_t owner_task;
    uint64_t owner,bootstrap_deadline;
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
enum a733_radio_state { A733_STATION_PENDING,A733_STATION_BUSY,
    A733_STATION_MANAGEMENT,A733_STATION_NETWORK,A733_STATION_FAILED,A733_STATION_INVALID,
    A733_STATION_ENUMERATED,A733_STATION_DOWN };
/* Private, zero storage. One task owns every platform, protocol and network polling call. A failure runs the
 * platform's failure shutdown (the module powered off where the hardware still answers) and the radio stays FAILED. */
struct a733_radio {
    struct a733_radio *self;
    struct a733_radio_config config;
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
    /* The network task on this owner (aic8800_netdev.h). */
    struct aic8800_netdev netdev;
    atomic_uint busy;
    /* The bring-up's bound (config.bootstrap_deadline) until the firmware has started, then A733_RADIO_NO_DEADLINE. */
    uint64_t deadline,last_now;
    /* Time spent in the network task (aic8800_netdev_poll), on the platform's microsecond clock, with its calls; the
     * owner's profile reads them. */
    uint64_t net_calls,net_us;
    unsigned stage,fault;
    unsigned stop_requested;
    /* Where the first failure was decided: the source line of the fail call and the stage then. Zero while healthy;
     * an external failure records no line. */
    unsigned fail_line,fail_stage,fail_detail; /* fail_stage: the stage | detail << 9; the detail is a refusal group mask in ADOPT, otherwise the
                                         * transport error (3:0) and Wi-Fi error (6:4) of a live fault */
    unsigned bootstrap_only;
    uint64_t discarded_data; /* Ordinary frames received without a consumer. */
};
/* Owner task. Poll returns DOWN only after hardware shutdown. WLAN DOWN alone does not prove the Bluetooth peer
 * stopped: that requires the PM2 reset (peer_stopped). */
int a733_radio_stop(struct a733_radio *,uint64_t deadline);
int a733_radio_peer_stopped(struct a733_radio *);
/* An attached Bluetooth owner releases the module only after its protocol traffic ends. Before release, held reports
 * whether the stop still holds the module: 1 held, 0 contention, -1 failure. Without Bluetooth no release is needed. */
int a733_radio_stop_release(struct a733_radio *);
int a733_radio_stop_held(struct a733_radio *);
/* Init, before the first platform poll, over zeroed storage and an initialized platform. Firmware identity is an
 * expectation; the transport reads it again before the firmware engine claims the module. Runtime chip-ID and entropy
 * callbacks remain real platform prerequisites; no identifier, timer or deterministic entropy fallback is supplied. */
int a733_radio_init(struct a733_radio *,struct a733_radio_platform *,const struct a733_radio_config *);
/* The same firmware/runtime/dispatcher graph, without Wi-Fi management, security or IP activation. No entropy or
 * network credentials are required. */
int a733_radio_init_bootstrap(struct a733_radio *,struct a733_radio_platform *,const struct a733_radio_config *);
/* Owner only: the firmware generation once the runtime runs; 1 ready, 0 pending or contention, -1 failure. Readiness
 * establishes bootstrap, not HCI. A full station reports it too, so a Bluetooth client on the same owner task shares
 * the one firmware load. */
int a733_radio_bootstrap(struct a733_radio *,uint64_t *generation);
enum a733_radio_state a733_radio_poll(struct a733_radio *);
/* Owner only: a failure found outside the radio (a prerequisite of the owner failed). Closes network admission and
 * runs the failure shutdown. */
enum a733_radio_state a733_radio_fail(struct a733_radio *);
/* Owner task only. Each operation's deadline bounds it; RF, association and open-port authority remain explicit
 * lower-layer inputs. */
int a733_radio_scan(struct a733_radio *,uint64_t deadline);
/* Owner task, management stage. The lifting of NO_IR on the channel of that index (never one that requires radar
 * detection); scans then probe with the wildcard SSID. */
int a733_radio_permit_initiation(struct a733_radio *,unsigned channel_index);
/* The scan over the configured channels of the mask (bit i: channel i of the Wi-Fi configuration), in one request. */
int a733_radio_scan_channels(struct a733_radio *,uint64_t mask,uint64_t deadline);
int a733_radio_connect(struct a733_radio *,const struct aic8800_wifi_target *,uint64_t deadline);
int a733_radio_disconnect(struct a733_radio *,uint16_t reason,uint64_t deadline);
int a733_radio_authorize_open(struct a733_radio *,uint64_t record);
int a733_radio_start_security(struct a733_radio *,const struct aic8800_supplicant_config *,uint64_t deadline);
/* Link-loss recovery primitives: retire and detach the previous association's keys/supplicant,
 * rearm security on a new association generation, tear down IPv4 on link loss, and resume the
 * network task once re-authorized. */
int a733_radio_retire_security(struct a733_radio *,uint64_t deadline);
int a733_radio_finish_security(struct a733_radio *);
int a733_radio_rearm_security(struct a733_radio *,const struct aic8800_supplicant_config *,uint64_t deadline);
/* Config must name this radio's transport, dispatcher and owner task. Real entropy providers and completed
 * data/security authorization are required. The network task runs in this owner's polls, so it needs the event-driven
 * owner (SUNSTONE_A733_RADIO_IRQ); other builds refuse. */
int a733_radio_start_network(struct a733_radio *,const struct sunstone_net_config *);
/* Owner task. Return the network to the management layer: the first call stops the network task's passes and a later
 * one parks once its last transfer has left (aic8800_netdev_park); ordinary frames are then counted and discarded
 * until resumed or the radio stops. 1 when parked; 0 while the transfer is outstanding or in another state. */
int a733_radio_park_network(struct a733_radio *);
int a733_radio_link_down(struct a733_radio *);
int a733_radio_resume_network(struct a733_radio *);
/* Copies of events, diagnostic records and scan results; event and record copies remain available after a failure.
 * Scan completion requires a healthy runtime. */
int a733_radio_take_event(struct a733_radio *,struct aic8800_dispatch_event *);
int a733_radio_take_record(struct a733_radio *,struct aic8800_dispatch_record *);
int a733_radio_take_scan(struct a733_radio *,struct aic8800_wifi_scan_summary *);
#endif
