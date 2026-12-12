#ifndef SUNSTONE_BT_CLASSIC_FIXTURE_H
#define SUNSTONE_BT_CLASSIC_FIXTURE_H

/* Buffer declarations for the existing four-peer protocol scenarios. Each
 * test call site owns its storage for the lifetime of that simulated stack. */
enum { FIXTURE_ACL_LINKS=4, FIXTURE_L2CAP_CHANNELS=4, FIXTURE_SCO_LINKS=4,
       FIXTURE_MEDIA=4, FIXTURE_KEYS=4 };
#define fixture_acl_init(acl,hci) ({ \
    static struct bt_acl_link links[FIXTURE_ACL_LINKS]; \
    bt_acl_init((acl),(hci),links,FIXTURE_ACL_LINKS); \
})
#define fixture_l2cap_init(l2cap,acl,mtu,rtx,ertx,policy,context) ({ \
    static struct bt_l2cap_link links[FIXTURE_ACL_LINKS]; \
    static struct bt_l2cap_channel channels[FIXTURE_L2CAP_CHANNELS]; \
    bt_l2cap_init((l2cap),(acl),(mtu),(rtx),(ertx),(policy),(context),links,channels,FIXTURE_L2CAP_CHANNELS); \
})
#define fixture_sdp_init(server,l2cap,profile,response,query,policy,context) ({ \
    static struct bt_sdp_server_session sessions[FIXTURE_L2CAP_CHANNELS]; \
    bt_sdp_server_init((server),(l2cap),(profile),(response),(query),(policy),(context),sessions,FIXTURE_L2CAP_CHANNELS); \
})
#define fixture_rfcomm_init(registry,l2cap,psm,service,context) ({ \
    static struct bt_rfcomm *sessions[FIXTURE_ACL_LINKS]; \
    bt_rfcomm_registry_init((registry),(l2cap),(psm),(service),(context),sessions,FIXTURE_ACL_LINKS); \
})
#define fixture_sco_init(sco,acl,binding) ({ \
    static struct bt_sco_link links[FIXTURE_SCO_LINKS]; \
    static uint64_t held[sizeof(((struct fixture *)0)->slots)/sizeof(struct bt_h4_record)]; \
    bt_sco_init((sco),(acl),(binding),links,FIXTURE_SCO_LINKS,held); \
})
#define fixture_avdtp_init(avdtp,l2cap,capabilities,response,policy,context) ({ \
    static struct bt_avdtp_media slots[FIXTURE_MEDIA]; \
    bt_avdtp_init((avdtp),(l2cap),(capabilities),(response),(policy),(context),slots,FIXTURE_MEDIA); \
})
#define fixture_security_init(security,acl,owner,recovery,policy,timeout) ({ \
    static struct bt_conn connections[FIXTURE_ACL_LINKS]; \
    static struct bt_keys_link_key keys[FIXTURE_KEYS]; \
    bt_security_init((security),(acl),(owner),(recovery),(policy),(timeout),connections,keys,FIXTURE_KEYS); \
})
#endif
