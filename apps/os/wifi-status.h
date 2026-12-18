#ifndef SUNSTONE_OS_WIFI_STATUS_H
#define SUNSTONE_OS_WIFI_STATUS_H
/* What the Wi-Fi station knows about its link, for the shell's wifi command. The radio owner publishes one record per
 * pass (apps/os/board-radio.c owner_calls) and any task may read it without a call to the owner, so the USB0 console
 * and an SSH session see the same state. Times are microseconds on the deadline clock (sunstone_deadline_now_us). */
#include "obs-text.h"

/* Where the station is. A phase says what it is doing; the cause says why it is not online. */
enum os_wifi_phase {
    OS_WIFI_NOT_STARTED,    /* the station starts at the first network use */
    OS_WIFI_STARTING,       /* firmware and scanner coming up */
    OS_WIFI_SEARCHING,      /* scanning for a saved network */
    OS_WIFI_JOINING,        /* associating or running the key handshake */
    OS_WIFI_ADDRESSING,     /* joined, waiting for DHCP */
    OS_WIFI_ONLINE,
    OS_WIFI_WAITING,        /* between attempts */
    OS_WIFI_STOPPED,        /* shut down for a stop or a failure */
};
/* Why a station that is not online is not: the last attempt's outcome. */
enum os_wifi_cause {
    OS_WIFI_NO_CAUSE,
    OS_WIFI_NO_SAVED_NETWORK,   /* nothing configured to join */
    OS_WIFI_OUT_OF_RANGE,       /* a scan found no saved network */
    OS_WIFI_REFUSED,            /* the access point refused the association */
    OS_WIFI_AUTH_FAILED,        /* the key handshake failed: usually a wrong passphrase */
    OS_WIFI_LINK_LOST,          /* the link dropped */
};
struct os_wifi_status {
    uint8_t phase, cause;
    uint8_t ssid[32], ssid_bytes;       /* the network being joined or joined */
    /* The signal and rate as the scan that chose the access point saw them, until the firmware answers a probe
     * (SUNSTONE_NET_CALL_WIFI_STATUS, asked by each wifi or net command): measured_us is when it did, 0 before. The scan's rate
     * is what the access point's beacon lets this chip expect; the firmware's is the rate of its last transmission. */
    uint8_t has_signal, has_rate, rate_measured;
    uint64_t measured_us;
    int8_t signal_dbm;
    uint16_t frequency_mhz;             /* 0 until a channel is chosen */
    uint8_t width_mhz;                  /* 20, 40 or 80 */
    uint32_t rate_kbit;
    uint32_t address, gateway, dns;     /* IPv4, host order; 0 for none */
    uint64_t online_since_us;           /* when the address was leased */
    uint32_t reconnects;                /* links restored since the station started */
    uint8_t refused, auth_failed;       /* consecutive failures of the current attempt run */
    uint16_t disconnect_reason;         /* the last disconnection's IEEE 802.11 reason code, 0 for none */
    uint8_t saved_networks;
    uint64_t received_bytes, sent_bytes;
};

/* Asks the radio owner to publish the record (apps/os/wifi-probe.c), measuring the signal and rate first when it is online.
 * Nothing publishes it otherwise. start posts the call and returns its deadline on the deadline clock, or 0 when there is
 * nothing to ask (the radio is not built, or another command's call is still out): the record then stays as it was. done
 * is 1 once the owner has completed the call, by that deadline at the latest. probe is start and a wait for done, for a task
 * that may block (the application's). */
int os_wifi_station_built(void);
uint64_t os_wifi_status_probe_start(uint64_t timeout_us);
int os_wifi_status_probe_done(void);
void os_wifi_status_probe(uint64_t timeout_us);
/* Radio owner only. */
void os_wifi_status_publish(const struct os_wifi_status *);
/* Any task: a consistent copy of the latest record. */
void os_wifi_status_read(struct os_wifi_status *);
/* Appends the interface lines of the net command: state, address, gateway, DNS server and traffic. */
void os_net_status_text(struct text *t, const struct os_wifi_status *);
/* Appends the person-readable status, one fact to a line, to t; now_us is the reader's clock reading. */
void os_wifi_status_text(struct text *t, const struct os_wifi_status *, uint64_t now_us);

#endif
