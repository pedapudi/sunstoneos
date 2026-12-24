#include "wifi-status.h"
#include "FreeRTOS.h"
#include "task.h"

/* One radio owner writes. The SMP critical section protects just the copy and prevents a reader
 * from preempting the writer while it holds the lock. */
static struct os_wifi_status record;

void os_wifi_status_publish(const struct os_wifi_status *s)
{
    if (memcmp(&record, s, sizeof record) == 0) return;
    taskENTER_CRITICAL();
    memcpy(&record, s, sizeof record);
    taskEXIT_CRITICAL();
}

void os_wifi_status_read(struct os_wifi_status *out)
{
    taskENTER_CRITICAL();
    memcpy(out, &record, sizeof *out);
    taskEXIT_CRITICAL();
}

static void line(struct text *t, const char *label)
{
    word(t, "  ");
    word(t, label);
    for (size_t n = strlen(label); n < 11; ++n) word(t, " ");
}

static void decimal_places(struct text *t, uint64_t thousandths)
{
    number(t, thousandths / 1000);
    if (thousandths % 1000 / 100) { word(t, "."); number(t, thousandths % 1000 / 100); }
}

static void address(struct text *t, uint32_t a)
{
    for (unsigned i = 0; i < 4; ++i) {
        if (i) word(t, ".");
        number(t, (a >> (24 - 8 * i)) & 255u);
    }
}

static void duration(struct text *t, uint64_t us)
{
    uint64_t s = us / 1000000u;
    if (s >= 86400) { number(t, s / 86400); word(t, " d "); s %= 86400; }
    if (s >= 3600) { number(t, s / 3600); word(t, " h "); s %= 3600; }
    if (s >= 60) { number(t, s / 60); word(t, " min "); s %= 60; }
    number(t, s);
    word(t, " s");
}

/* What the person can do about each reason the station is not online. */
static const char *remedy(const struct os_wifi_status *s, enum os_wifi_commands commands)
{
    switch (s->cause) {
    case OS_WIFI_NO_SAVED_NETWORK:
    case OS_WIFI_AUTH_FAILED:
        if (commands == OS_WIFI_SSH_SETTINGS) return "save the network with wifi join NAME [SSID]";
        if (commands == OS_WIFI_USB_SETUP) return "run sunstone.py usb setup --ssid SSID on the host";
        return "check the Wi-Fi profile on the card";
    case OS_WIFI_OUT_OF_RANGE:
        return commands == OS_WIFI_SSH_SETTINGS ? "check the name with wifi scan and wifi list" :
            "move closer to the access point and check the network name";
    case OS_WIFI_REFUSED: return "the access point refused the board; it retries by itself";
    case OS_WIFI_RADIO_FAILED: return "run dmesg over USB to check radio startup";
    default: return NULL;
    }
}

void os_ethernet_status_text(struct text *t, uint32_t ipv4)
{
    word(t, "eth0   ");
    if (!ipv4) { word(t, "no address\n"); return; }
    word(t, "online\n");
    line(t, "address");
    address(t, ipv4);
    word(t, "\n");
}

void os_net_status_text(struct text *t, const struct os_wifi_status *s)
{
    static const char *const phases[] = {"not started", "starting", "searching", "joining", "waiting for an address", "online",
        "not connected", "stopped"};
    word(t, "wifi0  ");
    word(t, s->phase < sizeof phases / sizeof *phases ? phases[s->phase] : "unknown");
    word(t, "\n");
    if (s->address) {
        line(t, "address");
        address(t, s->address);
        if (s->gateway) { word(t, ", gateway "); address(t, s->gateway); }
        if (s->dns) { word(t, ", dns "); address(t, s->dns); }
        word(t, "\n");
    }
    line(t, "traffic");
    number(t, s->received_bytes); word(t, " bytes received, ");
    number(t, s->sent_bytes); word(t, " bytes sent\n");
}

void os_wifi_status_text(struct text *t, const struct os_wifi_status *s, uint64_t now_us, enum os_wifi_commands commands)
{
    static const char *const phases[] = {"not started", "starting", "searching for a saved network", "joining",
        "joined, waiting for an address", "online", "not connected, retrying", "stopped"};
    static const char *const causes[] = {"", "no saved network", "no saved network in range",
        "the access point refused the board", "authentication failed (wrong passphrase?)", "the link was lost",
        "the radio service failed"};
    word(t, "wifi0  ");
    word(t, s->phase < sizeof phases / sizeof *phases ? phases[s->phase] : "unknown");
    word(t, "\n");
    if (s->phase == OS_WIFI_NOT_STARTED) {
        line(t, "note");
        word(t, "the station starts at the first network use\n");
    }
    if (s->ssid_bytes) {
        line(t, "network");
        printable(t, (const char *)s->ssid, s->ssid_bytes, false);
        word(t, "\n");
    }
    if (s->has_signal) {
        line(t, "signal");
        word(t, s->signal_dbm < 0 ? "-" : "");
        number(t, (uint64_t)(s->signal_dbm < 0 ? -(int)s->signal_dbm : s->signal_dbm));
        if (!s->measured_us) word(t, " dBm when it joined\n");
        else {
            const uint64_t age = now_us > s->measured_us ? (now_us - s->measured_us) / 1000000u : 0;
            if (age < 3) word(t, " dBm\n");
            else { word(t, " dBm, measured "); number(t, age); word(t, " s ago\n"); }
        }
    }
    if (s->frequency_mhz) {
        line(t, "channel");
        const unsigned f = s->frequency_mhz;
        /* IEEE 802.11 channel numbers: 2.4 GHz 2407 + 5 n (14 at 2484), 5 GHz 5000 + 5 n. */
        const unsigned channel = f == 2484 ? 14 : f < 2484 ? (f - 2407) / 5 : (f - 5000) / 5;
        number(t, channel);
        word(t, f < 3000 ? " (2.4 GHz" : " (5 GHz");
        if (s->width_mhz) { word(t, ", "); number(t, s->width_mhz); word(t, " MHz wide"); }
        word(t, ", ");
        number(t, f);
        word(t, " MHz)\n");
    }
    if (s->has_rate) {
        line(t, "link rate");
        decimal_places(t, s->rate_kbit);
        word(t, s->rate_measured ? " Mbit/s, the last transmission's rate\n" : " Mbit/s expected from the access point's beacon\n");
    }
    if (s->address) {
        line(t, "address");
        address(t, s->address);
        if (s->gateway) { word(t, ", gateway "); address(t, s->gateway); }
        word(t, "\n");
        if (s->phase == OS_WIFI_ONLINE && now_us >= s->online_since_us) {
            line(t, "connected");
            duration(t, now_us - s->online_since_us);
            word(t, "\n");
        }
    }
    if (s->phase != OS_WIFI_ONLINE && s->cause) {
        line(t, "why");
        word(t, causes[s->cause < sizeof causes / sizeof *causes ? s->cause : 0]);
        word(t, "\n");
        const char *fix = remedy(s, commands);
        if (fix) { line(t, "to do"); word(t, fix); word(t, "\n"); }
    }
    if (s->disconnect_reason) {
        line(t, "last drop");
        word(t, "reason code ");
        number(t, s->disconnect_reason);
        word(t, "\n");
    }
    line(t, "saved");
    number(t, s->saved_networks);
    word(t, s->saved_networks == 1 ? " network\n" : " networks\n");
    line(t, "attempts");
    number(t, s->reconnects);
    word(t, s->reconnects == 1 ? " reconnect" : " reconnects");
    word(t, ", refused "); number(t, s->refused);
    word(t, ", authentication failed "); number(t, s->auth_failed);
    word(t, "\n");
    if (s->received_bytes || s->sent_bytes) {
        line(t, "traffic");
        number(t, s->received_bytes); word(t, " bytes received, ");
        number(t, s->sent_bytes); word(t, " bytes sent\n");
    }
}
