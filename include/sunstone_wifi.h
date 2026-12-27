#ifndef SUNSTONE_WIFI_H
#define SUNSTONE_WIFI_H
/* What an application asks of the Wi-Fi station. Power save lets the station
 * doze between the access point's beacons while the access point buffers its
 * traffic: it saves power and costs latency and throughput.
 *
 * An application states its choice by defining ss_wifi in its image:
 *
 *     const struct ss_wifi ss_wifi = { .power = SS_WIFI_LOW_POWER };
 *
 * The OS reads it when it opens the station, before the first association.
 * An image that defines no ss_wifi gets SS_WIFI_LOW_LATENCY: the station stays
 * awake, for real-time use on mains power. SS_WIFI_LOW_POWER selects the
 * radio's legacy power save, for a battery device that accepts the latency.
 * docs/radio-wifi.md has the measurements. */
enum ss_wifi_power { SS_WIFI_LOW_LATENCY, SS_WIFI_LOW_POWER };
struct ss_wifi { enum ss_wifi_power power; };
#ifdef __cplusplus
extern "C" {
#endif
extern const struct ss_wifi ss_wifi;
#ifdef __cplusplus
}
#endif
#endif
