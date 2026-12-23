/* SPDX-License-Identifier: Apache-2.0 */
#define main previous_l2cap_model
#include "avdtp-l2cap-fixture.h"
#undef main
#include "bt_avrcp.h"

struct remote_control {
    struct simulation lower;
    struct bt_avrcp avrcp;
    unsigned outputs, next_id, presses, releases, completions, allow;
    enum bt_avrcp_status last_status;
    enum bt_avrcp_operation last_operation;
    unsigned last_released;
};

static int authorize_avrcp(void *context, uint64_t link, uint16_t psm, unsigned incoming)
{
    const struct remote_control *test = context;
    assert(link == test->lower.link && incoming <= 1);
    return test->allow ? psm == 0x17 : -1;
}

static int operate_avrcp(void *context, enum bt_avrcp_operation operation, unsigned released)
{
    struct remote_control *test = context;
    if (operation != BT_AVRCP_PLAY)
        return -1;
    if (released)
        ++test->releases;
    else
        ++test->presses;
    return 1;
}

static void completed_avrcp(void *context, enum bt_avrcp_operation operation,
                            unsigned released, enum bt_avrcp_status result)
{
    struct remote_control *test = context;
    ++test->completions;
    test->last_status = result;
    test->last_operation = operation;
    test->last_released = released;
}

static void setup_avrcp(struct remote_control *test)
{
    ready(&test->lower.f, &test->lower.a);
    test->lower.link = begin_connect(&test->lower.f, &test->lower.a, 1);
    connected(&test->lower.f, &test->lower.a, test->lower.link, 0x23);
    test->lower.wire_cursor = test->lower.f.tn;
    test->lower.automatic_credits = 1;
    test->allow = 1;
    assert(bt_avrcp_init(&test->avrcp, &test->lower.q, 100000, authorize_avrcp,
                         operate_avrcp, completed_avrcp, test) == 1);
    assert(fixture_l2cap_init(&test->lower.q, &test->lower.a, BT_L2CAP_MTU, 1000000, 60000000,
                              bt_avrcp_admit, &test->avrcp) == 1);
}

static int poll_avrcp(struct remote_control *test)
{
    test->lower.f.room = 1024;
    ++test->lower.f.now;
    assert(bt_l2cap_step(&test->lower.q, 64, UINT64_MAX) == 1);
    wire(&test->lower);
    return bt_avrcp_pump(&test->avrcp);
}

static unsigned output_avrcp(struct remote_control *test)
{
    for (unsigned i = 0; test->outputs == test->lower.outputs && i < 400; ++i)
        assert(poll_avrcp(test) >= 0);
    assert(test->outputs < test->lower.outputs);
    for (unsigned i = 0; i < 5; ++i)
        assert(poll_avrcp(test) >= 0);
    return test->outputs++;
}

static void expect_avrcp(struct remote_control *test, unsigned remote, const uint8_t *bytes, size_t length)
{
    const unsigned index = output_avrcp(test);
    struct l2cap_hdr header;
    memcpy(&header, test->lower.output[index], sizeof(header));
    assert(header.cid == remote && header.len == length);
    assert(!memcmp(test->lower.output[index] + sizeof(header), bytes, length));
}

static unsigned open_avrcp(struct remote_control *test, unsigned remote, unsigned incoming)
{
    struct simulation *lower = &test->lower;
    unsigned local;
    if (incoming) {
        const struct l2cap_conn_req request = {0x17, (uint16_t)remote};
        signal_in(lower, L2CAP_CONN_REQ, ++test->next_id, &request, sizeof(request));
        const struct l2cap_cmd_hdr *output = command_out(lower, output_avrcp(test), L2CAP_CONN_RSP);
        struct l2cap_conn_rsp response;
        memcpy(&response, output + 1, sizeof(response));
        assert(!response.result && response.scid == remote);
        local = response.dcid;
    } else {
        assert(bt_avrcp_open(&test->avrcp, lower->link, UINT64_MAX) == 1);
        const struct l2cap_cmd_hdr *output = command_out(lower, output_avrcp(test), L2CAP_CONN_REQ);
        struct l2cap_conn_req request;
        memcpy(&request, output + 1, sizeof(request));
        assert(request.psm == 0x17);
        local = request.scid;
        const struct l2cap_conn_rsp response = {(uint16_t)remote, (uint16_t)local, 0, 0};
        signal_in(lower, L2CAP_CONN_RSP, output->ident, &response, sizeof(response));
    }
    const struct l2cap_cmd_hdr *output = command_out(lower, output_avrcp(test), L2CAP_CONF_REQ);
    const uint8_t accepted[] = {(uint8_t)local, (uint8_t)(local >> 8), 0, 0, 0, 0};
    signal_in(lower, L2CAP_CONF_RSP, output->ident, accepted, sizeof(accepted));
    const uint8_t options[] = {(uint8_t)local, (uint8_t)(local >> 8), 0, 0, 1, 2, 0, 4};
    signal_in(lower, L2CAP_CONF_REQ, ++test->next_id, options, sizeof(options));
    command_out(lower, output_avrcp(test), L2CAP_CONF_RSP);
    return local;
}

static void target_test(void)
{
    static struct remote_control test;
    setup_avrcp(&test);
    const unsigned remote = 0x70;
    const unsigned local = open_avrcp(&test, remote, 1);
    const uint8_t play[] = {0x40, 0x11, 0x0e, 0, 0x48, 0x7c, 0x44, 0};
    test.lower.automatic_credits = 0;
    incoming_pdu(&test.lower, local, play, sizeof(play), 0);
    const uint8_t accepted[] = {0x42, 0x11, 0x0e, 9, 0x48, 0x7c, 0x44, 0};
    expect_avrcp(&test, remote, accepted, sizeof(accepted));
    assert(test.avrcp.tx_serial && !test.avrcp.reply_by);
    test.lower.f.now += 101000;
    const uint8_t credit[] = {1, 0x23, 0, 1, 0};
    event(&test.lower.f, HCI_EV_NUM_COMP_PKTS, credit, sizeof(credit));
    assert(poll_avrcp(&test) == 1 && !test.avrcp.tx_serial);
    test.lower.automatic_credits = 1;
    const uint8_t release[] = {0x50, 0x11, 0x0e, 0, 0x48, 0x7c, 0xc4, 0};
    incoming_pdu(&test.lower, local, release, sizeof(release), 0);
    const uint8_t finished[] = {0x52, 0x11, 0x0e, 9, 0x48, 0x7c, 0xc4, 0};
    expect_avrcp(&test, remote, finished, sizeof(finished));
    assert(test.presses == 1 && test.releases == 1);
    const uint8_t pause[] = {0x30, 0x11, 0x0e, 0, 0x48, 0x7c, 0x46, 0};
    incoming_pdu(&test.lower, local, pause, sizeof(pause), 0);
    const uint8_t rejected[] = {0x32, 0x11, 0x0e, 0x0a, 0x48, 0x7c, 0x46, 0};
    expect_avrcp(&test, remote, rejected, sizeof(rejected));
    const uint8_t unit[] = {0x60, 0x11, 0x0e, 1, 0xff, 0x30, 0xff, 0xff, 0xff, 0xff, 0xff};
    incoming_pdu(&test.lower, local, unit, sizeof(unit), 0);
    const uint8_t stable[] = {0x62, 0x11, 0x0e, 0x0c, 0xff, 0x30, 7, 0x48, 0xff, 0xff, 0xff};
    expect_avrcp(&test, remote, stable, sizeof(stable));
    const uint8_t unknown[] = {0x90, 0x12, 0x34};
    incoming_pdu(&test.lower, local, unknown, sizeof(unknown), 0);
    const uint8_t invalid_profile[] = {0x93, 0x12, 0x34};
    expect_avrcp(&test, remote, invalid_profile, sizeof(invalid_profile));
    /* Unsupported fragmentation does not misparse a continuation as an action. */
    const uint8_t fragment[] = {0x48, 0x11, 0x0e, 0, 0x48, 0x7c, 0x44, 0};
    incoming_pdu(&test.lower, local, fragment, sizeof(fragment), 0);
    for (unsigned i = 0; i < 20; ++i)
        assert(poll_avrcp(&test) == 1);
    assert(test.outputs == test.lower.outputs && test.presses == 1);
    test.allow = 0;
    assert(poll_avrcp(&test) == -1 && test.avrcp.faulted);
}

static void controller_test(void)
{
    static struct remote_control test;
    setup_avrcp(&test);
    const unsigned remote = 0x72;
    const unsigned local = open_avrcp(&test, remote, 0);
    const uint64_t deadline = test.lower.f.now + 200;
    assert(bt_avrcp_send(&test.avrcp, BT_AVRCP_NEXT, 1, deadline) == 1);
    assert(bt_avrcp_deadline(&test.avrcp, UINT64_MAX) == deadline);
    const uint8_t next[] = {0, 0x11, 0x0e, 0, 0x48, 0x7c, 0xcb, 0};
    expect_avrcp(&test, remote, next, sizeof(next));
    assert(bt_avrcp_send(&test.avrcp, BT_AVRCP_PLAY, 0, deadline) == 0);
    const uint8_t wrong_label[] = {0x12, 0x11, 0x0e, 9, 0x48, 0x7c, 0xcb, 0};
    incoming_pdu(&test.lower, local, wrong_label, sizeof(wrong_label), 0);
    const uint8_t wrong_operation[] = {2, 0x11, 0x0e, 9, 0x48, 0x7c, 0x44, 0};
    incoming_pdu(&test.lower, local, wrong_operation, sizeof(wrong_operation), 0);
    const uint8_t accepted[] = {2, 0x11, 0x0e, 9, 0x48, 0x7c, 0xcb, 0};
    incoming_pdu(&test.lower, local, accepted, sizeof(accepted), 0);
    for (unsigned i = 0; i < 20; ++i)
        assert(poll_avrcp(&test) == 1);
    assert(test.completions == 1 && test.last_status == BT_AVRCP_ACCEPTED &&
           test.last_operation == BT_AVRCP_NEXT && test.last_released);
    assert(bt_avrcp_send(&test.avrcp, BT_AVRCP_STOP, 0, deadline) == 1);
    const uint8_t stop[] = {0x10, 0x11, 0x0e, 0, 0x48, 0x7c, 0x45, 0};
    expect_avrcp(&test, remote, stop, sizeof(stop));
    test.lower.f.now = deadline;
    assert(poll_avrcp(&test) == 1);
    assert(test.completions == 2 && test.last_status == BT_AVRCP_TIMED_OUT && test.avrcp.closing);
    const struct l2cap_cmd_hdr *output = command_out(&test.lower, output_avrcp(&test), L2CAP_DISCONN_REQ);
    const uint8_t response[] = {(uint8_t)remote, 0, (uint8_t)local, 0};
    signal_in(&test.lower, L2CAP_DISCONN_RSP, output->ident, response, sizeof(response));
    for (unsigned i = 0; test.avrcp.channel && i < 20; ++i)
        assert(poll_avrcp(&test) >= 0);
    assert(!test.avrcp.channel);
}

int main(void)
{
    target_test();
    controller_test();
    puts("AVRCP controller and target, response binding, transport close and security refusal passed");
    return 0;
}
