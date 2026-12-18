#include "net-observe.h"

#define LENGTH(a) (sizeof(a) / sizeof((a)[0]))
#define ENUM(n, labels_, m) {n, SS_OBS_ENUM, "", SS_OBS_GAUGE, m, 0, labels_, LENGTH(labels_)}
#define U64(n, unit_, kind_, m) {n, SS_OBS_U64, unit_, kind_, m, 0, NULL, 0}

static struct ss_obs_value number(uint64_t x) { return (struct ss_obs_value){.present=true,.as.u64=x}; }

static bool publish(struct ss_obs_writer *writer, const char *path, const struct ss_obs_field *schema,
                    size_t count, const struct ss_obs_value *values, uint64_t now)
{
    if (!writer->object) {
        const struct ss_obs_def def = {.path=path, .schema={schema, count}};
        if (os_obs_register(&def, writer)) return false;
    }
    const struct ss_obs_sample sample = {.ticks=now, .frequency=1000000, .values=values, .count=count};
    return ss_obs_publish(writer, &sample) == 0;
}

void os_observe_socket(struct ss_obs_writer *w, bool udp, bool listening, uint16_t port, const struct stcp_conn *c, uint64_t now)
{
    static const char *const protocols[] = {"tcp", "udp"};
    static const char *const states[] = {"closed", "listen", "syn-sent", "syn-received", "established",
        "fin-wait-1", "fin-wait-2", "close-wait", "closing", "last-ack", "time-wait"};
    _Static_assert(STCP_TIME_WAIT + 1 == LENGTH(states), "TCP state labels");
    static const struct ss_obs_field fields[] = {
        ENUM("protocol", protocols, "Transport protocol"),
        ENUM("state", states, "TCP connection state"),
        U64("acked", "bytes", SS_OBS_COUNTER, "TCP stream bytes cumulatively acknowledged"),
        U64("srtt", "us", SS_OBS_GAUGE, "Smoothed TCP round-trip time"),
        U64("port", "", SS_OBS_GAUGE, "Local port, zero until bound"),
    };
    struct ss_obs_value values[LENGTH(fields)] = {number(udp)};
    values[4] = number(port);
    if (!udp) values[1] = number(listening ? STCP_LISTEN : STCP_CLOSED);
    if (c) {
        struct stcp_info info;
        stcp_info(c, &info);
        values[1] = number(info.state);
        values[2] = number(info.bytes_acked);
        if (info.srtt_us) values[3] = number(info.srtt_us);
    }
    publish(w, "socket/", fields, LENGTH(fields), values, now);
}

void os_observe_wifi(unsigned stage, unsigned link, bool fault, const struct net *net, uint64_t now)
{
    static const char *const stages[] = {"starting", "connecting", "securing", "online", "scanning", "scanned",
        "shutting-down", "down"};
    static const char *const links[] = {"down", "connecting", "associated-open", "security-pending",
        "disconnecting", "unresolved", "secured"};
    static const struct ss_obs_field fields[] = {
        ENUM("stage", stages, "Radio owner stage"),
        ENUM("link", links, "Last station link state"),
        U64("received", "bytes", SS_OBS_COUNTER, "Ethernet bytes received by the network task"),
        U64("sent", "bytes", SS_OBS_COUNTER, "Ethernet bytes committed to the device"),
        {"addressed", SS_OBS_BOOL, "", SS_OBS_GAUGE, "IPv4 address assigned", 0, NULL, 0},
        {"fault", SS_OBS_BOOL, "", SS_OBS_GAUGE, "Radio owner reported failure", 0, NULL, 0},
    };
    static struct ss_obs_writer writer;
    static unsigned old_stage, old_link;
    static bool old_network, old_addressed, old_fault;
    static uint64_t old_rx, old_tx;
    struct net_stats stats = {0};
    if (net) net_stats(net, &stats);
    bool addressed = net && net_address(net);
    if (writer.object && old_stage == stage && old_link == link && old_network == !!net &&
        old_addressed == addressed && old_fault == fault && old_rx == stats.rx_bytes && old_tx == stats.tx_bytes) return;
    struct ss_obs_value values[LENGTH(fields)] = {number(stage), number(link)};
    if (net) {
        values[2] = number(stats.rx_bytes);
        values[3] = number(stats.tx_bytes);
        values[4] = (struct ss_obs_value){.present=true,.as.boolean=addressed};
    }
    values[5] = (struct ss_obs_value){.present=true,.as.boolean=fault};
    if (publish(&writer, "net/wifi0", fields, LENGTH(fields), values, now)) {
        old_stage = stage; old_link = link; old_network = !!net; old_addressed = addressed;
        old_rx = stats.rx_bytes; old_tx = stats.tx_bytes; old_fault = fault;
    }
}

void os_observe_bt(unsigned state, unsigned links, unsigned fault, unsigned detail, unsigned restarts, uint64_t now)
{
    static const char *const states[] = {"waiting", "wake-low", "identifying", "configuring", "open", "closing", "closed", "retained", "ending"};
    static const struct ss_obs_field fields[] = {
        ENUM("state", states, "Bluetooth controller status"),
        U64("links", "", SS_OBS_GAUGE, "Open LE application links"),
        U64("fault", "", SS_OBS_GAUGE, "Latest controller fault code, zero without one"),
        U64("detail", "", SS_OBS_GAUGE, "That fault's detail word (apps/os/bluetooth-classic.c)"),
        U64("restarts", "", SS_OBS_COUNTER, "Times a failed controller was started again"),
    };
    static struct ss_obs_writer writer;
    static unsigned previous_state, previous_links, previous_fault, previous_restarts;
    if (writer.object && previous_state == state && previous_links == links && previous_fault == fault &&
        previous_restarts == restarts) return;
    struct ss_obs_value values[] = {number(state), number(links), number(fault), number(detail), number(restarts)};
    if (publish(&writer, "bt/hci0", fields, LENGTH(fields), values, now)) {
        previous_state = state; previous_links = links; previous_fault = fault; previous_restarts = restarts;
    }
}
