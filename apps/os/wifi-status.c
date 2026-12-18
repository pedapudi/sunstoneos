#include "wifi-status.h"
#include <stdatomic.h>

/* One writer, many readers: the sequence is odd while the record is being written. */
static _Atomic uint32_t sequence;
static struct os_wifi_status record;

void os_wifi_status_publish(const struct os_wifi_status *s)
{
    const uint32_t n = atomic_load_explicit(&sequence, memory_order_relaxed);
    atomic_store_explicit(&sequence, n + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    memcpy(&record, s, sizeof record);
    atomic_store_explicit(&sequence, n + 2, memory_order_release);
}

void os_wifi_status_read(struct os_wifi_status *out)
{
    uint32_t before;
    do {
        while ((before = atomic_load_explicit(&sequence, memory_order_acquire)) & 1u) {}
        memcpy(out, &record, sizeof *out);
        atomic_thread_fence(memory_order_acquire);
    } while (atomic_load_explicit(&sequence, memory_order_relaxed) != before);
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
static const char *remedy(const struct os_wifi_status *s)
{
    switch (s->cause) {
    case OS_WIFI_NO_SAVED_NETWORK: return "save one: wifi join NAME [SSID] over SSH, or setup wifi over the USB cable";
    case OS_WIFI_OUT_OF_RANGE: return "move closer, or check the name with: wifi scan, wifi list";
    case OS_WIFI_AUTH_FAILED: return "re-save the network with the right passphrase: wifi join NAME [SSID]";
    case OS_WIFI_REFUSED: return "the access point refused the board; it retries by itself";
    default: return NULL;
    }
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

void os_wifi_status_text(struct text *t, const struct os_wifi_status *s, uint64_t now_us)
{
    static const char *const phases[] = {"not started", "starting", "searching for a saved network", "joining",
        "joined, waiting for an address", "online", "not connected, retrying", "stopped"};
    static const char *const causes[] = {"", "no saved network", "no saved network in range",
        "the access point refused the board", "authentication failed (wrong passphrase?)", "the link was lost"};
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
        const char *fix = remedy(s);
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
