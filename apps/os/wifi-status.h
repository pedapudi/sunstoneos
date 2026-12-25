#ifndef SUNSTONE_OS_WIFI_STATUS_H
#define SUNSTONE_OS_WIFI_STATUS_H
/* The Wi-Fi station's link state for the shell's wifi and net commands. The radio owner publishes changes
 * after each pass (apps/os/board-radio.c) and any task may read them without a call to the owner, so the USB0 console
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
    OS_WIFI_RADIO_FAILED,       /* the radio owner cannot serve the station */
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

/* Requests a signal and rate measurement when online. start returns the call's deadline, or 0 if the
 * radio is not built or another command has started a measurement. Read the latest snapshot
 * when done is 1 or the deadline expires. probe waits up to the deadline for a task that may block. */
int os_wifi_station_built(void);
uint64_t os_wifi_status_probe_start(uint64_t timeout_us, uint64_t *generation);
int os_wifi_status_probe_done(uint64_t generation);
void os_wifi_status_probe(uint64_t timeout_us);
/* Radio owner only. */
void os_wifi_status_publish(const struct os_wifi_status *);
/* Any task: a consistent copy of the latest record. */
void os_wifi_status_read(struct os_wifi_status *);
/* Appends the interface lines of the net command: state, address, gateway, DNS server and traffic. */
void os_net_status_text(struct text *t, const struct os_wifi_status *);
void os_ethernet_status_text(struct text *t, uint32_t ipv4);
/* Appends the person-readable status, one fact to a line, to t; now_us is the reader's clock reading. */
enum os_wifi_commands { OS_WIFI_READ_ONLY, OS_WIFI_USB_SETUP, OS_WIFI_SSH_SETTINGS };
void os_wifi_status_text(struct text *t, const struct os_wifi_status *, uint64_t now_us, enum os_wifi_commands commands);

#endif
