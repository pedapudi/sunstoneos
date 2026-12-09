/* Native FreeRTOS/IP tasks with real radio data/SDIO/controller workers.
 * Firmware authentication/decryption and entropy are synthetic checkpoint
 * inputs, not board or production-entropy evidence. */
#define AIC8800_RUNTIME_FIXTURE_MAIN network_runtime_unused_main
#include "aic8800-runtime.c"
#undef AIC8800_RUNTIME_FIXTURE_MAIN
#include "sunstone_net.h"
#include "aic8800_supplicant.h"
#include "NetworkBufferManagement.h"
#include "FreeRTOS_IP_Private.h"
#include "platform.h"
static struct sunstone_net net;
static struct aic8800_wifi wifi;
static struct aic8800_data data;
static struct aic8800_security security;
static struct aic8800_supplicant supplicant;
static StaticTask_t app_task;static StackType_t app_stack[4096];
static uint8_t local_mac[]={2,1,2,3,4,5},peer_mac[]={2,17,34,51,68,85};
static uint8_t local_ip[]={10,0,0,2},peer_ip[]={10,0,0,1};
static struct {uint8_t bytes[1514];unsigned length;} peer_rx[8];
static unsigned peer_head,peer_count,udp_packets,tcp_packets,syn_packets;
static unsigned ping_replies,ping_after; /* echo replies the peer has seen, and its TCP data segments before the first */
static uint64_t peer_pn;
static uint32_t tcp_next,peer_next=9001;
static int case_offline;
static int entropy_failure,case_entropy,case_late,case_alias,case_inbound,case_rekey,case_sae,case_window,case_upload,case_request,case_credit,case_buffers;
/* The window case: the peer answers one request with WINDOW_SEGMENTS full segments at once and counts the stack's ACKs. */
#define WINDOW_SEGMENTS 8u
static uint32_t upload_first,upload_total,upload_repeats,upload_opened;
static unsigned window_acks,window_largest,window_scale; /* window_scale: the stack's offered shift + 1, 0 none */static uint32_t window_acked,window_first;
int sae_native_case(void);
static unsigned dns_queries;
static unsigned inbound_resets,backlog_refusals;
FreeRTOS_Socket_t *__real_prvHandleListen_IPV4(FreeRTOS_Socket_t *,NetworkBufferDescriptor_t *);
FreeRTOS_Socket_t *__wrap_prvHandleListen_IPV4(FreeRTOS_Socket_t *parent,NetworkBufferDescriptor_t *packet)
{
 unsigned full=parent->u.xTCP.usChildCount>=parent->u.xTCP.usBacklog;
 FreeRTOS_Socket_t *child=__real_prvHandleListen_IPV4(parent,packet);
 if(case_inbound&&full){assert(!child&&parent->u.xTCP.usChildCount==1);++backlog_refusals;}
 return child;
}
static int inbound_cancel,inbound_timeout,inbound_queue,inbound_late,inbound_loss,inbound_pending;
static unsigned accept_full_queue;
Socket_t __real_FreeRTOS_accept(Socket_t,struct freertos_sockaddr *,socklen_t *);
Socket_t __wrap_FreeRTOS_accept(Socket_t socket,struct freertos_sockaddr *peer,socklen_t *bytes)
{
    assert(xIsCallingFromIPTask());
    FreeRTOS_Socket_t *parent=socket;
    if(inbound_queue&&parent->u.xTCP.pxPeerSocket&&parent->u.xTCP.pxPeerSocket->u.xTCP.bits.bPassAccept){
        IPStackEvent_t event={eNoEvent,NULL};unsigned n=0;
        while(n<ipconfigEVENT_QUEUE_LENGTH&&xSendEventStructToIPTask(&event,0)==pdPASS)++n;
        assert(xSendEventStructToIPTask(&event,0)==pdFAIL);++accept_full_queue;
    }
    Socket_t child=__real_FreeRTOS_accept(socket,peer,bytes);
    if(child&&child!=FREERTOS_INVALID_SOCKET){
        if(inbound_loss){atomic_store(&net.network.address_ready,0);atomic_store(&net.network.address_failed,1);}
        if(inbound_late)vTaskDelay(20); /* Explicit modeled post-accept scheduling delay. */
    }
    return child;
}
int32_t __real_FreeRTOS_sendto(Socket_t,const void *,size_t,BaseType_t,const struct freertos_sockaddr *,socklen_t);
int32_t __wrap_FreeRTOS_sendto(Socket_t socket,const void *p,size_t n,BaseType_t flags,const struct freertos_sockaddr *peer,socklen_t bytes)
{
    int32_t result=__real_FreeRTOS_sendto(socket,p,n,flags,peer,bytes);
    if(case_late&&result>0)vTaskDelay(20);
    return result;
}
static uint16_t be16(const uint8_t *p){return (uint16_t)((unsigned)p[0]<<8|p[1]);}
static uint32_t be32(const uint8_t *p){return (uint32_t)be16(p)<<16|be16(p+2);}
static void store16(uint8_t *p,uint16_t x){p[0]=(uint8_t)(x>>8);p[1]=(uint8_t)x;}
static void store32(uint8_t *p,uint32_t x){store16(p,(uint16_t)(x>>16));store16(p+2,(uint16_t)x);}
static uint32_t sum(const uint8_t *p,unsigned bytes,uint32_t total)
{for(unsigned i=0;i+1<bytes;i+=2)total+=be16(p+i);if(bytes&1)total+=(uint32_t)p[bytes-1]<<8;return total;}
static uint16_t checksum(uint32_t total){while(total>>16)total=(total&65535)+(total>>16);return (uint16_t)~total;}
static uint16_t protocol_checksum(const uint8_t *ip,const uint8_t *p,unsigned bytes,unsigned protocol)
{return checksum(sum(p,bytes,sum(ip+12,8,bytes+protocol)));}
static void enqueue(const uint8_t *p,unsigned n)
{assert(peer_count<8&&n<=1514);unsigned at=(peer_head+peer_count)%8;memcpy(peer_rx[at].bytes,p,n);peer_rx[at].length=n;++peer_count;}
static void ip_header(uint8_t *p,unsigned payload,unsigned proto)
{
    memcpy(p,local_mac,6);memcpy(p+6,peer_mac,6);p[12]=8;p[13]=0;
    uint8_t *ip=p+14;ip[0]=0x45;store16(ip+2,(uint16_t)(20+payload));ip[8]=64;ip[9]=(uint8_t)proto;
    memcpy(ip+12,peer_ip,4);memcpy(ip+16,local_ip,4);store16(ip+10,checksum(sum(ip,20,0)));
}
static void inbound_packet(unsigned port,uint32_t seq,uint32_t ack,uint8_t flags,const void *bytes,unsigned count)
{
    uint8_t frame[1514]={0};assert(count<=1460);ip_header(frame,20+count,6);uint8_t *tcp=frame+34;
    store16(tcp,(uint16_t)port);store16(tcp+2,7400);store32(tcp+4,seq);store32(tcp+8,ack);
    tcp[12]=5<<4;tcp[13]=flags;store16(tcp+14,8192);if(count)memcpy(tcp+20,bytes,count);
    store16(tcp+16,protocol_checksum(frame+14,tcp,20+count,6));enqueue(frame,54+count);
}
static void peer(const uint8_t *p,unsigned n)
{
    assert(n>=14);assert(!memcmp(p+6,local_mac,6));
    if(be16(p+12)==0x806){
        assert(n>=42&&be16(p+14)==1&&be16(p+16)==0x800&&p[18]==6&&p[19]==4);
        if(be16(p+20)!=1||memcmp(p+38,peer_ip,4))return;
        uint8_t reply[42]={0};memcpy(reply,local_mac,6);memcpy(reply+6,peer_mac,6);store16(reply+12,0x806);
        memcpy(reply+14,p+14,6);store16(reply+20,2);memcpy(reply+22,peer_mac,6);memcpy(reply+28,peer_ip,4);
        memcpy(reply+32,local_mac,6);memcpy(reply+38,local_ip,4);enqueue(reply,sizeof(reply));return;
    }
    assert(be16(p+12)==0x800&&n>=34);const uint8_t *ip=p+14;unsigned ihl=(ip[0]&15)*4,bytes=be16(ip+2);
    assert(ihl>=20&&ihl<=bytes&&bytes<=n-14&&!checksum(sum(ip,ihl,0)));
    if(memcmp(ip+16,peer_ip,4))return;
    const uint8_t *payload=ip+ihl;unsigned length=bytes-ihl;
    if(ip[9]==1){assert(length>=8&&payload[0]==0&&checksum(sum(payload,length,0))==0);if(!ping_replies++)ping_after=tcp_packets;return;}
    if(ip[9]==17){
        assert(length>=8&&be16(payload+4)==length&&!protocol_checksum(ip,payload,length,17));
        if(case_rekey&&be16(payload+2)==53){++dns_queries;return;} /* No DNS server answers. */
        assert(case_credit!=2); /* the credit-stall case's frame must not reach the air */
        ++udp_packets;
        uint8_t reply[1514]={0};ip_header(reply,length,17);memcpy(reply+34,payload,length);
        store16(reply+34,be16(payload+2));store16(reply+36,be16(payload));store16(reply+40,0);
        store16(reply+40,protocol_checksum(reply+14,reply+34,length,17));enqueue(reply,34+length);return;
    }
    if(ip[9]!=6||length<20||protocol_checksum(ip,payload,length,6)){platform_puts("peer protocol/length/checksum/flags ");platform_hex(ip[9]);platform_hex(length);platform_hex(protocol_checksum(ip,payload,length,6));platform_hex(payload[13]);platform_puts("\n");}
    assert(ip[9]==6&&length>=20&&!protocol_checksum(ip,payload,length,6));
    unsigned header=(payload[12]>>4)*4;assert(header>=20&&header<=length);
    uint8_t flags=payload[13];unsigned data_bytes=length-header;
    if(case_inbound){
        if(flags&4){++inbound_resets;return;}
        if(flags&2){assert((flags&0x12)==0x12&&be16(payload+2)==9000&&be32(payload+8)==peer_next);
            ++syn_packets;tcp_next=be32(payload+4)+1;inbound_packet(9000,peer_next,tcp_next,0x10,NULL,0);return;}
        if(data_bytes){assert(be32(payload+4)==tcp_next);++tcp_packets;tcp_next+=data_bytes;
            inbound_packet(9000,peer_next,tcp_next,0x18,payload+header,data_bytes);peer_next+=data_bytes;}
        return;
    }
    /* The upload case's peer acknowledges nothing until the whole upload has arrived: everything the stack sends before
     * that is in its send window. */
    /* A SYN's window is never scaled: the peer opens its scaled window with an acknowledgement of the handshake. */
    if(case_upload&&!(flags&2)&&!data_bytes&&!upload_opened){upload_opened=1;inbound_packet(9000,peer_next,tcp_next,0x10,NULL,0);return;}
    /* The buffers case's peer acknowledges every data segment at once, as a host on the LAN does. */
    if(case_buffers&&!(flags&2)&&data_bytes){
        if((int32_t)(be32(payload+4)+data_bytes-tcp_next)<=0){++upload_repeats;inbound_packet(9000,peer_next,tcp_next,0x10,NULL,0);return;}
        assert(be32(payload+4)==tcp_next);++tcp_packets;tcp_next+=data_bytes;inbound_packet(9000,peer_next,tcp_next,0x10,NULL,0);return;
    }
    if(case_buffers&&!(flags&2))return;
    if(case_upload&&!(flags&2)&&data_bytes){
        /* A retransmission (the stack's timer may fire while the peer stays silent) is already counted. */
        if((int32_t)(be32(payload+4)+data_bytes-tcp_next)<=0){++upload_repeats;return;}
        if(be32(payload+4)!=tcp_next){platform_puts("upload gap ");platform_hex(be32(payload+4)-tcp_next);platform_hex(tcp_packets);platform_puts("\n");}
        assert(be32(payload+4)==tcp_next);++tcp_packets;tcp_next+=data_bytes;
        if(tcp_next-upload_first==upload_total)inbound_packet(9000,peer_next,tcp_next,0x10,NULL,0);
        return;
    }
    /* The window and upload cases' peer offers window scaling (RFC 7323) in its SYN-ACK, so the stack's own offer takes
     * effect; its own window is 8,192 << 7 bytes, 1 MiB. */
    if((case_window||case_upload)&&(flags&2)){
        for(unsigned at=20;at<header;){
            const uint8_t kind=payload[at];
            if(kind==0)break;
            if(kind==1){++at;continue;}
            assert(at+1<header&&payload[at+1]>=2&&at+payload[at+1]<=header);
            if(kind==3&&payload[at+1]==3)window_scale=payload[at+2]+1u;
            at+=payload[at+1];
        }
        ++syn_packets;tcp_next=be32(payload+4)+1;
        uint8_t reply[58]={0};ip_header(reply,24,6);uint8_t *tcp=reply+34;
        store16(tcp,be16(payload+2));store16(tcp+2,be16(payload));tcp[12]=6<<4;store16(tcp+14,8192);
        store32(tcp+4,9000);store32(tcp+8,tcp_next);tcp[13]=0x12;tcp[20]=1;tcp[21]=3;tcp[22]=3;tcp[23]=7;
        store16(tcp+16,protocol_checksum(reply+14,tcp,24,6));enqueue(reply,58);return;
    }
    if(case_window&&!(flags&2)&&!data_bytes){++window_acks;window_acked=be32(payload+8);if(!window_first)window_first=window_acked;
        if(be16(payload+14)>window_largest)window_largest=be16(payload+14);return;}
    if(!(flags&2)&&!data_bytes)return;
    if(case_window&&data_bytes){assert(be32(payload+4)==tcp_next);++tcp_packets;tcp_next+=data_bytes;return;}
    uint8_t reply[1514]={0};ip_header(reply,20+data_bytes,6);uint8_t *tcp=reply+34;
    store16(tcp,be16(payload+2));store16(tcp+2,be16(payload));tcp[12]=5<<4;store16(tcp+14,8192);
    if(flags&2){++syn_packets;tcp_next=be32(payload+4)+1;store32(tcp+4,9000);store32(tcp+8,tcp_next);tcp[13]=0x12;}
    else{++tcp_packets;assert(be32(payload+4)==tcp_next);tcp_next+=data_bytes;store32(tcp+4,peer_next);store32(tcp+8,tcp_next);
        tcp[13]=0x18;memcpy(tcp+20,payload+header,data_bytes);peer_next+=data_bytes;}
    store16(tcp+16,protocol_checksum(reply+14,tcp,20+data_bytes,6));enqueue(reply,54+data_bytes);
}
static void pump_rx(void)
{
    if(!peer_count||m.card[1][4]||transport.pending||transport.held||transport.cursor!=transport.rx_bytes)return;
    const uint8_t *p=peer_rx[peer_head].bytes;unsigned n=peer_rx[peer_head].length;
    assert(n>=14);memset(receive,0,sizeof(receive));unsigned bytes=24+8+8+n-14;
    receive[0]=(uint8_t)bytes;receive[1]=(uint8_t)(bytes>>8);receive[16]=0xc0;receive[36]=12;receive[48]=0x40;receive[49]=1;receive[50]=3;receive[51]=0xff;
    receive[60]=8;receive[61]=0x42;memcpy(receive+64,p,6);memcpy(receive+70,peer_mac,6);memcpy(receive+76,p+6,6);
    ++peer_pn;receive[84]=(uint8_t)peer_pn;receive[85]=(uint8_t)(peer_pn>>8);receive[87]=0x20;
    for(unsigned i=0;i<4;++i)receive[88+i]=(uint8_t)(peer_pn>>(16+8*i));
    const uint8_t snap[]={0xaa,0xaa,3,0,0,0};memcpy(receive+92,snap,6);memcpy(receive+98,p+12,n-12);
    m.card[1][4]=(uint8_t)((60+bytes+511)/512);peer_head=(peer_head+1)%8;--peer_count;
}
static uint64_t clock_base=100;
static int network_clock(void *context,uint64_t *now)
{m.now=clock_base+xTaskGetTickCount();pump_rx();return now_cb(context,now);}
static int network_write(void *context,uint32_t offset,uint32_t value)
{
    int ok=write_cb(context,offset,value);
    if(offset==0x200&&m.write&&m.position==m.bytes){
        /* Every frame of the transfer, up to its end mark (aic8800_data.h AIC8800_DATA_AGGREGATE). */
        for(unsigned at=0;at+4<=m.bytes;){
            const unsigned length=(m.transmitted[at]|(unsigned)m.transmitted[at+1]<<8)&0x0fffu;if(!length)break;
            assert(m.transmitted[at+2]==1);unsigned payload=m.transmitted[at+4]|(unsigned)m.transmitted[at+5]<<8;
            assert(payload<=1500&&length==28+payload&&at+4+length<=m.bytes);uint8_t ethernet[1514];
            memcpy(ethernet,m.transmitted+at+12,14);memcpy(ethernet+14,m.transmitted+at+32,payload);peer(ethernet,payload+14);
            at+=(4+length+3)&~3u;
        }
    }
    return ok;
}
static unsigned random_calls; /* words the stack drew (checks/radio-network-dhcp-dns.c sizes the address stage's from it) */
static int random32(void *context,uint32_t *value)
{assert(context==&m);++random_calls;if(entropy_failure)return 0;*value=0x13579bdf;return 1;}
static int sequence(void *context,uint32_t src,uint16_t sport,uint32_t dst,uint16_t dport,uint32_t *value)
{(void)src;(void)sport;(void)dst;(void)dport;return random32(context,value);}
static void checkpoint(void)
{
    reset_model();host.state=SUNXI_SDIO_READY;host.card_hz=375000;host.config.ops.read32=transport_read;
    host.config.ops.write32=network_write;host.config.ops.now=network_clock;
    card.host=&host;card.initialized=1;card.state=SDIO_CARD_READY;card.function_count=2;card.capabilities=2;
    card.functions[1].has_manufacturer=1;card.functions[1].manufacturer=0xc8a1;card.functions[1].device=0x0082;
    card.functions[2].has_manufacturer=1;card.functions[2].manufacturer=0xc8a1;card.functions[2].device=0x0182;
    card.functions[1].max_block_bytes=512;card.functions[1].enable_timeout_ms=100;m.card[1][3]=3;
    struct aic8800_transport_config tc={.variant=AIC8800_TRANSPORT_D80_BOOTSTRAP,.pad=AIC8800_PAD_KEEP,
        .ticks_per_ms=1,.command_timeout=2000,.poll_interval=1};assert(aic8800_transport_init(&transport,&card,&tc));
    firmware.initialized=1;firmware.owner=&transport;firmware.state=AIC8800_FW_START_CONFIRMED;
    transport.firmware=&firmware;transport.state=AIC8800_TRANSPORT_START_CONFIRMED;
    struct aic8800_runtime_config rc={.read_platform_id=platform_id,.context=&m,.binding_timeout=3000};
    assert(aic8800_runtime_init(&runtime,&rc));/* The buffers case's 2,000 frames take about 85 s of model time (about 42 ticks a frame). */
    assert(aic8800_transport_start_runtime(&transport,&runtime,m.now+(case_buffers?200000:60000)));
    /* The runtime's start sequence (4, then 0x11 to function 1 register 2, 5 ms, register 1) on the model clock, which
     * the scheduler's tick then continues. */
    host.config.ops.now=now_cb;
    for(unsigned i=0;i<200&&transport.power.starting;++i)step();
    assert(!transport.power.starting);clock_base=m.now-xTaskGetTickCount();host.config.ops.now=network_clock;
    struct aic8800_wifi_config wc={.rf_profile_record=1,.channel_policy_record=2,.profile=1,.channel_count=1,.channels={{2412,0,1,17}}};
    assert(aic8800_wifi_init(&wifi,&wc));assert(aic8800_transport_start_wifi(&transport,&wifi,m.now+(case_buffers?190000:50000)));
    wifi.state=AIC8800_WIFI_READY;wifi.vif=1;wifi.max_stations=8;wifi.max_vifs=4;wifi.ap_index=3;wifi.link=AIC8800_WIFI_SECURED;wifi.association_generation=1;
    memcpy(wifi.mac,local_mac,6);memcpy(wifi.target.bssid,peer_mac,6);wifi.target.security=AIC8800_WIFI_WPA2_PSK_CCMP;
    assert(aic8800_data_init(&data));assert(aic8800_transport_start_data(&transport,&data));
    security.initialized=1;security.owner=&transport;security.wifi=&wifi;security.supplicant=&supplicant;
    security.generation=1;security.last_now=m.now;security.authorized=security.port_confirmed=1;
    security.keys[0].valid=1;security.keys[0].pairwise=1;security.keys[0].generation=1;
    supplicant.initialized=1;supplicant.owner=&transport;supplicant.security=&security;supplicant.wifi=&wifi;supplicant.data=&data;
    supplicant.generation=1;supplicant.last_now=m.now;supplicant.deadline=m.now+50000;supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;
    supplicant.config.command_timeout=3000;supplicant.config.ticks_per_second=1000;
    transport.security=&security;transport.supplicant=&supplicant;data.security=&security;
}
static struct sunstone_net_reply call(struct sunstone_net_request *request)
{
    uint64_t ticket;assert(sunstone_net_submit(&net,request,&ticket));struct sunstone_net_reply reply;
    assert(sunstone_net_receive(&net,&reply,request->timeout+100));assert(reply.ticket==ticket);return reply;
}
static uint64_t open_socket(int tcp,unsigned port)
{
    struct sunstone_net_request r={.operation=tcp?SUNSTONE_NET_OPEN_TCP:SUNSTONE_NET_OPEN_UDP,.port=(uint16_t)port,.timeout=3000};
    struct sunstone_net_reply result=call(&r);if(result.result!=SUNSTONE_NET_OK){platform_puts("open result/transport/data/phase/error ");platform_hex(result.result);platform_hex(transport.state);platform_hex(data.state);platform_hex(transport.phase);platform_hex(transport.error);platform_puts("\n");}
    assert(result.result==SUNSTONE_NET_OK&&result.handle);return result.handle;
}
static void close_socket(uint64_t handle)
{struct sunstone_net_request r={.operation=SUNSTONE_NET_CLOSE,.handle=handle,.timeout=3000};assert(call(&r).result==SUNSTONE_NET_OK);}
static void exchange(uint64_t handle,const char *text)
{
    struct sunstone_net_request r={.operation=SUNSTONE_NET_SEND,.handle=handle,.port=9000,.timeout=5000,.bytes=(uint16_t)strlen(text)};
    memcpy(r.address,peer_ip,4);memcpy(r.payload,text,r.bytes);struct sunstone_net_reply result=call(&r);
    assert(result.result==SUNSTONE_NET_OK&&result.stack_result==r.bytes);
    r.operation=SUNSTONE_NET_RECEIVE;r.bytes=1472;result=call(&r);
    if(result.result!=SUNSTONE_NET_OK){platform_puts("receive result/transport/error/held/rx/tx/peer ");platform_hex(result.result);platform_hex(transport.state);platform_hex(transport.error);platform_hex(transport.held);platform_hex(net.network.rx_packets);platform_hex(net.network.tx_bus_completions);platform_hex(peer_count);platform_puts("\n");}
    assert(result.result==SUNSTONE_NET_OK&&result.bytes==strlen(text)&&!memcmp(result.payload,text,result.bytes));
}
/* Model the supplicant's group-handshake transition: authority is withdrawn
 * while link, association generation and lease stay unchanged. */
static void rekey_pause(void)
{
    security.authorized=0;supplicant.state=AIC8800_SUPPLICANT_HANDSHAKE;
    unsigned n=0;while(aic8800_network_ready(&net.network)){assert(++n<100);vTaskDelay(1);}
    vTaskDelay(20); /* Many owner and IP-task passes observe the pause. */
    assert(!atomic_load(&net.network.failed)&&!atomic_load(&net.network.address_failed)&&
        atomic_load(&net.network.address_ready));
}
static void rekey_resume(void)
{
    supplicant.state=AIC8800_SUPPLICANT_AUTHORIZED;security.authorized=1;
    unsigned n=0;while(!aic8800_network_ready(&net.network)){assert(++n<100);vTaskDelay(1);}
}
static void application(void *context)
{
    (void)context;
    if(case_sae){
#ifdef SUNSTONE_AIC8800_SAE
        assert(sae_native_case());platform_exit(0);
#else
        platform_panic("sae case needs SUNSTONE_RADIO_SAE",0);
#endif
    }
    if(case_alias){
        static _Alignas(8) uint8_t immutable_blob[16];
        firmware.config.blobs[0]=(struct aic8800_firmware_blob){immutable_blob,sizeof(immutable_blob)};
        struct sunstone_net_request r={.operation=SUNSTONE_NET_OPEN_UDP,.timeout=10};
        assert(!sunstone_net_submit(&net,&r,(uint64_t *)immutable_blob));
        assert(!sunstone_net_receive(&net,(struct sunstone_net_reply *)immutable_blob,0));
        assert(!net.clients[0].pending&&!immutable_blob[0]);
        platform_puts("PASS network: application outputs cannot overwrite retained firmware blobs\n");platform_exit(0);
    }
    assert(sunstone_net_activate(&net));
    for(unsigned i=0;i<100&&!aic8800_network_ready(&net.network);++i)vTaskDelay(1);
    assert(aic8800_network_ready(&net.network));
    if(case_rekey){
        uint64_t listener=open_socket(1,7400);
        struct sunstone_net_request r={.operation=SUNSTONE_NET_LISTEN,.handle=listener,.timeout=1000};
        assert(call(&r).result==SUNSTONE_NET_OK);
        r.operation=SUNSTONE_NET_ACCEPT;r.timeout=5000;uint64_t ticket;struct sunstone_net_reply reply;
        assert(sunstone_net_submit(&net,&r,&ticket));vTaskDelay(5);
        rekey_pause();assert(!sunstone_net_receive(&net,&reply,0));rekey_resume();
        inbound_packet(9000,9000,0,2,NULL,0);
        assert(sunstone_net_receive(&net,&reply,r.timeout+100)&&reply.ticket==ticket);
        assert(reply.result==SUNSTONE_NET_OK&&reply.handle&&reply.handle!=listener&&reply.port==9000);
        /* Output is admitted again after the second port-open confirmation. */
        uint64_t child=reply.handle;
        r=(struct sunstone_net_request){.operation=SUNSTONE_NET_SEND,.handle=child,.timeout=1000,.bytes=5,.payload={'r','e','k','e','y'}};
        assert(call(&r).stack_result==5);
        r=(struct sunstone_net_request){.operation=SUNSTONE_NET_RECEIVE,.handle=child,.timeout=1000,.bytes=5};
        reply=call(&r);assert(reply.result==SUNSTONE_NET_OK&&reply.bytes==5&&!memcmp(reply.payload,"rekey",5));
        close_socket(child);close_socket(listener);
        /* A RESOLVE published to the IP task before the pause waits for it. */
        vTaskSuspend(FreeRTOS_GetIPTaskHandle());
        r=(struct sunstone_net_request){.operation=SUNSTONE_NET_RESOLVE,.timeout=300,.bytes=12};memcpy(r.payload,"example.test",12);
        assert(sunstone_net_submit(&net,&r,&ticket));
        unsigned n=0;while(atomic_load(&net.dns[0].state)!=SUNSTONE_DNS_START){assert(++n<100);vTaskDelay(1);}
        rekey_pause();vTaskResume(FreeRTOS_GetIPTaskHandle());vTaskDelay(20);
        assert(atomic_load(&net.dns[0].state)==SUNSTONE_DNS_START&&!sunstone_net_receive(&net,&reply,0));
        rekey_resume();
        assert(sunstone_net_receive(&net,&reply,r.timeout+100)&&reply.ticket==ticket&&reply.result==SUNSTONE_NET_TIMEOUT);
        assert(!atomic_load(&net.network.failed)&&!atomic_load(&net.network.address_failed));
        platform_puts("rekey DNS queries ");platform_hex(dns_queries);platform_puts("\n");
        platform_puts("PASS network: group-key pause keeps pending ACCEPT and RESOLVE until port reopens\n");platform_exit(0);
    }
    if(case_inbound){
        uint64_t listener=open_socket(1,7400);
        struct sunstone_net_request r={.operation=SUNSTONE_NET_LISTEN,.handle=listener,.timeout=1000};
        assert(call(&r).result==SUNSTONE_NET_OK);
        unsigned reserved=0;for(unsigned i=0;i<4;++i)reserved+=net.sockets[i].parent!=0;assert(reserved==1);
        if(inbound_cancel||inbound_timeout){
            vTaskSuspend(FreeRTOS_GetIPTaskHandle());r.operation=SUNSTONE_NET_ACCEPT;r.timeout=inbound_timeout?10:1000;
            uint64_t ticket;assert(sunstone_net_submit(&net,&r,&ticket));vTaskDelay(15);
            if(inbound_cancel){assert(sunstone_net_cancel(&net,ticket));vTaskDelay(2);}
            struct sunstone_net_reply fenced;assert(!sunstone_net_receive(&net,&fenced,0));
            vTaskResume(FreeRTOS_GetIPTaskHandle());assert(sunstone_net_receive(&net,&fenced,100));
            assert(fenced.ticket==ticket&&fenced.handle==listener&&fenced.result==(inbound_timeout?SUNSTONE_NET_TIMEOUT:SUNSTONE_NET_CANCELED));
            close_socket(listener);for(unsigned i=0;i<4;++i)assert(!net.sockets[i].parent&&!net.sockets[i].socket);
            platform_puts("PASS inbound TCP: cancellation/deadline waits for IP-task fence before listener disposal\n");platform_exit(0);
        }
        inbound_packet(9000,9000,0,2,NULL,0);inbound_packet(9001,19000,0,2,NULL,0);
        if(inbound_pending){
            struct sunstone_net_socket *parent=NULL;for(unsigned i=0;i<4;++i)if(net.sockets[i].handle==listener)parent=&net.sockets[i];assert(parent);
            unsigned n=0;while(!(xEventGroupGetBits(((FreeRTOS_Socket_t *)parent->socket)->xEventGroup)&eSOCKET_ACCEPT)){assert(++n<1000);vTaskDelay(1);}
            assert(listCURRENT_LIST_LENGTH(&xBoundTCPSocketsList)==2);
            close_socket(listener);assert(listCURRENT_LIST_LENGTH(&xBoundTCPSocketsList)==0);
            for(unsigned i=0;i<4;++i)assert(!net.sockets[i].parent&&!net.sockets[i].socket);
            platform_puts("PASS inbound TCP: listener disposal recursively closes unaccepted child before reservation release\n");platform_exit(0);
        }
        if(inbound_late){
            struct sunstone_net_socket *parent=NULL;for(unsigned i=0;i<4;++i)if(net.sockets[i].handle==listener)parent=&net.sockets[i];assert(parent);
            unsigned n=0;while(!(xEventGroupGetBits(((FreeRTOS_Socket_t *)parent->socket)->xEventGroup)&eSOCKET_ACCEPT)){assert(++n<1000);vTaskDelay(1);}
            r.timeout=10;
        }
        r.operation=SUNSTONE_NET_ACCEPT;struct sunstone_net_reply accepted=call(&r);
        if(inbound_late||inbound_loss){
            assert(accepted.result==(inbound_late?SUNSTONE_NET_TIMEOUT:SUNSTONE_NET_ADDRESS_LOST)&&accepted.handle&&accepted.handle!=listener&&accepted.port==9000);
            close_socket(accepted.handle);close_socket(listener);
            for(unsigned i=0;i<4;++i)assert(!net.sockets[i].parent&&!net.sockets[i].socket);
            platform_puts("PASS inbound TCP: late/address-lost accepted child identity survives through both disposal fences\n");platform_exit(0);
        }
        assert(accepted.result==SUNSTONE_NET_OK&&accepted.handle&&accepted.handle!=listener&&
            accepted.port==9000&&!memcmp(accepted.address,peer_ip,4));
        struct sunstone_net_socket *parent=NULL;for(unsigned i=0;i<4;++i)if(net.sockets[i].handle==listener)parent=&net.sockets[i];
        assert(parent&&((FreeRTOS_Socket_t *)parent->socket)->u.xTCP.usChildCount==1);
        /* A further arrival while the accepted child is live must reach the
         * actual backlog check. Initial burst frames may be dropped by RX. */
        inbound_packet(9002,29000,0,2,NULL,0);
        unsigned waited=0;while(!backlog_refusals){assert(++waited<1000);vTaskDelay(1);}
        r=(struct sunstone_net_request){.operation=SUNSTONE_NET_SEND,.handle=accepted.handle,.timeout=1000,.bytes=6,.payload={'c','o','p','i','e','d'}};
        assert(call(&r).stack_result==6);memset(r.payload,0xa5,sizeof(r.payload));
        for(unsigned off=0;off<6;off+=2){r.operation=SUNSTONE_NET_RECEIVE;r.bytes=2;
            struct sunstone_net_reply copied=call(&r);assert(copied.result==SUNSTONE_NET_OK&&copied.bytes==2&&!memcmp(copied.payload,"copied"+off,2));}
        platform_puts("inbound SYNACK/data/backlog/fullqueue counts ");platform_hex(syn_packets);platform_hex(tcp_packets);platform_hex(backlog_refusals);platform_hex(accept_full_queue);platform_hex(net.network.rx_packets);platform_puts("\n");
        assert(syn_packets==1&&tcp_packets==1&&backlog_refusals>=1&&(!inbound_queue||accept_full_queue==1));
        close_socket(accepted.handle);reserved=0;for(unsigned i=0;i<4;++i)reserved+=net.sockets[i].parent!=0;assert(reserved==1);
        uint64_t extra[2]={open_socket(0,7500),open_socket(0,7501)};
        r=(struct sunstone_net_request){.operation=SUNSTONE_NET_OPEN_UDP,.port=7502,.timeout=100};assert(call(&r).result==SUNSTONE_NET_BUSY);
        close_socket(listener);for(unsigned i=0;i<4;++i)assert(!net.sockets[i].parent);
        close_socket(extra[0]);close_socket(extra[1]);
        platform_puts("PASS inbound TCP: actual SYN backlog cap, copied exchange, reserved ledger and both disposal fences\n");platform_exit(0);
    }
    if(case_entropy){
        uint64_t tcp=open_socket(1,7400);entropy_failure=1;unsigned old_syn=syn_packets;
        /* A temporary refusal fails one random-number call; only the
         * initial-sequence hook, which cannot report failure, closes output. */
        uint32_t word=1;assert(xApplicationGetRandomNumber(&word)==pdFALSE&&!word&&aic8800_network_ready(&net.network));
        struct sunstone_net_request r=(struct sunstone_net_request){.operation=SUNSTONE_NET_CONNECT,.handle=tcp,.timeout=1000,.port=9000};memcpy(r.address,peer_ip,4);
        struct sunstone_net_reply retained=call(&r);assert(retained.result==SUNSTONE_NET_LINK_LOST&&syn_packets==old_syn&&!aic8800_network_ready(&net.network));
        platform_puts("PASS network: temporary random refusal stays open; sequence failure blocks SYN output\n");
        platform_exit(0);
    }
    if(case_late){
        uint64_t udp=open_socket(0,7450);
        struct sunstone_net_request r={.operation=SUNSTONE_NET_SEND,.handle=udp,.timeout=10,.port=9000,.bytes=4};memcpy(r.address,peer_ip,4);
        struct sunstone_net_reply result=call(&r);
        assert(result.result==SUNSTONE_NET_TIMEOUT&&result.stack_result==4&&result.handle==udp);
        close_socket(udp);platform_puts("PASS network: late send retains actual accepted-byte result and handle\n");platform_exit(0);
    }
    assert(!pvPortMalloc(configTOTAL_HEAP_SIZE)); /* Definite refusal preserves the finite heap. */
    if(case_window){
        /* A burst of full segments into the bandwidth-delay window: the stack acknowledges at least every second
         * segment (patches/freertos-tcp-send.patch) rather than one ACK when its 20 ms delayed-ACK
         * timer runs out, and advertises the 1,148-segment window, scaled (FreeRTOSIPConfig.h). Receive vectors carry legacy rate
         * code 12, 54 Mbit/s; the data path keeps it for the record. */
        uint64_t tcp=open_socket(1,7400); /* inbound_packet addresses local port 7400 */
        struct sunstone_net_request r={.operation=SUNSTONE_NET_CONNECT,.handle=tcp,.timeout=5000,.port=9000};
        memcpy(r.address,peer_ip,4);assert(call(&r).result==SUNSTONE_NET_OK);
        r=(struct sunstone_net_request){.operation=SUNSTONE_NET_SEND,.handle=tcp,.port=9000,.timeout=5000,.bytes=3};
        memcpy(r.address,peer_ip,4);memcpy(r.payload,"GET",3);
        assert(call(&r).result==SUNSTONE_NET_OK);
        for(unsigned i=0;tcp_packets!=1;++i){assert(i<100);vTaskDelay(1);}
        /* The whole burst waits in the IP task's queue, so the stack meets the segments back to back, as a radio
         * delivers an aggregate, and no delayed-ACK timer runs between them. */
        TaskHandle_t ip_task=FreeRTOS_GetIPTaskHandle();vTaskSuspend(ip_task);
        uint64_t before=net.network.rx_packets,replaced=net.network.acks_replaced,refused=net.network.tx_refused;
        unsigned acks=window_acks;uint32_t start=peer_next;window_first=0;
        vTaskSuspendAll();
        uint8_t segment[1460];
        for(unsigned i=0;i<WINDOW_SEGMENTS;++i){memset(segment,'a'+(int)i,sizeof(segment));
            inbound_packet(9000,peer_next,tcp_next,0x10,segment,sizeof(segment));peer_next+=sizeof(segment);}
        (void)xTaskResumeAll();
        for(unsigned i=0;net.network.rx_packets-before<WINDOW_SEGMENTS;++i){assert(i<1000);vTaskDelay(1);}
        vTaskResume(ip_task);
        for(unsigned i=0;window_acked!=peer_next;++i){assert(i<1000);vTaskDelay(1);}
        acks=window_acks-acks;replaced=net.network.acks_replaced-replaced;
        platform_puts("window ACKs/replaced/first-acked/largest/rate/dropped ");platform_hex(acks);platform_hex(replaced);
        platform_hex(window_first-start);platform_hex(window_largest);platform_hex(data.rx_rate);platform_hex(net.network.rx_dropped);
        platform_puts("\n");
        /* The stack writes an ACK for every second segment; one ACK for the whole burst is its unpatched delayed ACK.
         * The adapter's acknowledgement slot replaces each that the owner has not yet taken with the next, so the peer
         * sees fewer, the first of them acknowledging the segments of every one replaced before it, and none is refused. */
        /* The window is half the stream, 1,676,080 bytes: the stack offers the smallest shift that fits it in 16 bits (5)
         * and advertises it scaled. */
        unsigned shift=0;while((ipconfigTCP_RX_BUFFER_LENGTH/2u)>>shift>0xffffu)++shift;
        assert(shift==5&&window_scale==shift+1u);
        assert(acks+replaced==WINDOW_SEGMENTS/2&&acks&&net.network.tx_refused==refused);
        assert(window_first-start<=2*1460u*(1u+(unsigned)replaced)&&window_largest==(ipconfigTCP_RX_BUFFER_LENGTH/2u)>>shift);
        assert(data.rx_rate==54&&!net.network.rx_dropped);
        unsigned received=0;
        while(received<WINDOW_SEGMENTS*1460u){
            r=(struct sunstone_net_request){.operation=SUNSTONE_NET_RECEIVE,.handle=tcp,.timeout=5000,.bytes=1472};
            struct sunstone_net_reply reply=call(&r);assert(reply.result==SUNSTONE_NET_OK&&reply.bytes);
            for(unsigned i=0;i<reply.bytes;++i)assert(reply.payload[i]=='a'+(int)((received+i)/1460u));
            received+=reply.bytes;
        }
        assert(received==WINDOW_SEGMENTS*1460u);
        platform_puts("PASS network: a burst into the window is acknowledged every second segment; 54 Mbit/s rate kept\n");
        platform_exit(0);
    }
    if(case_credit){
        /* Run 92c1c521's stall: the chip's free transmit buffers stay at 2, the reserve, so the frame the owner holds
         * cannot go; a datagram from the peer is waiting to be received. Receiving must not depend on transmitting:
         * the datagram reaches the socket while the frame still waits. */
        uint64_t udp=open_socket(0,7300);
        struct sunstone_net_request r={.operation=SUNSTONE_NET_SEND,.handle=udp,.port=9000,.timeout=1000,.bytes=1};
        memcpy(r.address,peer_ip,4);r.payload[0]='a';assert(call(&r).result==SUNSTONE_NET_OK);
        r=(struct sunstone_net_request){.operation=SUNSTONE_NET_RECEIVE,.handle=udp,.timeout=1000,.bytes=32};
        assert(call(&r).result==SUNSTONE_NET_OK); /* the echo: the address is resolved and the path works */
        m.card[1][3]=2;const uint64_t sent=net.network.tx_bus_completions;
        r=(struct sunstone_net_request){.operation=SUNSTONE_NET_SEND,.handle=udp,.port=9000,.timeout=1000,.bytes=1};
        memcpy(r.address,peer_ip,4);r.payload[0]='b';case_credit=2; /* the peer stops echoing */
        assert(call(&r).result==SUNSTONE_NET_OK);
        for(unsigned i=0;aic8800_network_tx_depth(&net.network)!=1u;++i){assert(i<100);vTaskDelay(1);}
        uint8_t frame[64]={0};ip_header(frame,8+3,17);uint8_t *u=frame+34;store16(u,9000);store16(u+2,7300);store16(u+4,8+3);
        memcpy(u+8,"rx!",3);store16(u+6,protocol_checksum(frame+14,u,8+3,17));enqueue(frame,34+8+3);
        r=(struct sunstone_net_request){.operation=SUNSTONE_NET_RECEIVE,.handle=udp,.timeout=1000,.bytes=32};
        const struct sunstone_net_reply got=call(&r);
        platform_puts("credit stall receive/depth/sent ");platform_hex(got.result);platform_hex(aic8800_network_tx_depth(&net.network));
        platform_hex(net.network.tx_bus_completions-sent);platform_puts("\n");
        assert(got.result==SUNSTONE_NET_OK&&got.bytes==3&&!memcmp(got.payload,"rx!",3));
        assert(net.network.tx_bus_completions==sent&&aic8800_network_tx_depth(&net.network)==1u);
        platform_puts("PASS network: with the chip's buffers held at the reserve, a received datagram still arrives\n");
        platform_exit(0);
    }
    if(case_upload){
        /* An upload of 32 full payloads (47,104 bytes, 33 segments) to a peer that acknowledges nothing until all of it has
         * arrived: the send window (half of ipconfigTCP_TX_BUFFER_LENGTH) holds the whole upload in flight, and the
         * stack's bursts outrun the modelled bus (375 kHz, about 35 ms a frame), so the adapter's queue fills and its
         * backpressure must lose nothing: the peer asserts every segment arrives in order. The two-segment window
         * this replaces stops after two segments; a queue that drops leaves a gap after its eighth frame. */
        uint64_t tcp=open_socket(1,7400);
        struct sunstone_net_request r={.operation=SUNSTONE_NET_CONNECT,.handle=tcp,.timeout=5000,.port=9000};
        memcpy(r.address,peer_ip,4);assert(call(&r).result==SUNSTONE_NET_OK);
        const UBaseType_t free_before=uxGetNumberOfFreeNetworkBuffers();
        const unsigned total=case_buffers?2000u*1460u:32u*SUNSTONE_NET_BYTES;unsigned sent=0,sends=0;
        upload_first=tcp_next;upload_total=total;
        while(!case_buffers&&sent<total){
            r=(struct sunstone_net_request){.operation=SUNSTONE_NET_SEND,.handle=tcp,.port=9000,.timeout=5000,
                .bytes=(uint16_t)(total-sent<SUNSTONE_NET_BYTES?total-sent:SUNSTONE_NET_BYTES)};
            memcpy(r.address,peer_ip,4);for(unsigned i=0;i<r.bytes;++i)r.payload[i]=(uint8_t)(sent+i);
            struct sunstone_net_reply reply=call(&r);
            assert(reply.result==SUNSTONE_NET_OK&&reply.stack_result>0&&(unsigned)reply.stack_result<=r.bytes);
            sent+=(unsigned)reply.stack_result;++sends;
        }
        if(case_request){
            /* With the adapter's queue full, the IP task still serves a socket request at once: it does not wait in
             * output for a slot, which a bus frame time frees (about 35 ticks here). Requests, received frames and
             * timers all wait for the IP task. */
            for(unsigned i=0;aic8800_network_tx_depth(&net.network)!=AIC8800_NETWORK_TX_SLOTS+1u;++i){assert(i<1000);vTaskDelay(1);}
            const TickType_t start=xTaskGetTickCount();const uint64_t udp=open_socket(0,7300);
            const TickType_t took=xTaskGetTickCount()-start;
            platform_puts("upload request ticks/depth ");platform_hex(took);platform_hex(aic8800_network_tx_depth(&net.network));platform_puts("\n");
            assert(udp&&took<5);
            /* A ping's reply goes ahead of the queued data: the peer sees at most the data frame on the bus and the one
             * the owner took before the request arrived, not the queue of eight. */
            for(unsigned i=0;aic8800_network_tx_depth(&net.network)!=AIC8800_NETWORK_TX_SLOTS+1u;++i){assert(i<1000);vTaskDelay(1);}
            uint8_t echo[14+20+16]={0};ip_header(echo,16,1);uint8_t *icmp=echo+34;icmp[0]=8;store16(icmp+4,0x5353);store16(icmp+6,1);
            memcpy(icmp+8,"ping-ahead",10);store16(icmp+2,checksum(sum(icmp,16,0)));
            const unsigned before=tcp_packets;enqueue(echo,sizeof(echo));
            for(unsigned i=0;!ping_replies;++i){assert(i<1000);vTaskDelay(1);}
            platform_puts("upload ping data frames ahead ");platform_hex(ping_after-before);platform_puts("\n");
            assert(ping_after-before<=2);
            platform_puts("PASS network: the IP task serves a request, and a ping's reply goes ahead of the data, while the adapter queue is full of upload segments\n");
            platform_exit(0);
        }
        if(case_buffers){
            /* Run on demand (--case upload-buffers), not in the gate: about 5 minutes under QEMU.
             * Stalled uploads on the board stopped after 153 to 159 full segments (223,380 to 232,140 bytes). If the
             * transmit or receive path kept a network buffer per frame, an upload of 2,000 segments would drain the
             * pool; every buffer must be free again once the peer has acknowledged it all. */
            const unsigned total=2000u*1460u;unsigned sent=0;
            while(sent<total){
                r=(struct sunstone_net_request){.operation=SUNSTONE_NET_SEND,.handle=tcp,.port=9000,.timeout=5000,
                    .bytes=(uint16_t)(total-sent<SUNSTONE_NET_BYTES?total-sent:SUNSTONE_NET_BYTES)};
                memcpy(r.address,peer_ip,4);for(unsigned i=0;i<r.bytes;++i)r.payload[i]=(uint8_t)(sent+i);
                struct sunstone_net_reply reply=call(&r);
                assert(reply.result==SUNSTONE_NET_OK&&reply.stack_result>0);sent+=(unsigned)reply.stack_result;
            }
            for(unsigned i=0;tcp_next-upload_first!=total;++i){
                if((i%20000)==1000||i==200000){platform_puts("buffers progress segments/free/lowest/depth/repeats/completions ");
                    platform_hex(tcp_packets);platform_hex(uxGetNumberOfFreeNetworkBuffers());platform_hex(uxGetMinimumFreeNetworkBuffers());
                    platform_hex(aic8800_network_tx_depth(&net.network));platform_hex(upload_repeats);
                    platform_hex(net.network.tx_bus_completions);platform_puts("\n transport state/phase/held/pending/credit/irq_wait data state peer queued card rx ");
                    platform_hex(transport.state);platform_hex(transport.phase);platform_hex(transport.held);platform_hex(transport.pending);
                    platform_hex(transport.credit_read);platform_hex(transport.irq_wait);platform_hex(data.state);platform_hex(peer_count);
                    platform_hex(m.card[1][4]);platform_hex(transport.flow.reason);platform_hex(net.network.owns_current);platform_hex(net.network.active);
                    platform_hex(aic8800_network_tx_refused(&net.network));platform_hex(net.network.rx_packets);platform_hex(net.network.rx_dropped);
                    platform_puts(" errors transport/data/ticks/data deadline/transport deadline ");platform_hex(transport.error);platform_hex(data.error);
                    platform_hex(xTaskGetTickCount());platform_hex(data.deadline);platform_hex(transport.deadline);platform_puts("\n");}
                assert(i<200000);vTaskDelay(1);}
            for(unsigned i=0;uxGetNumberOfFreeNetworkBuffers()!=free_before&&i<1000;++i)vTaskDelay(1);
            platform_puts("buffers before/after/lowest/segments/repeats ");platform_hex(free_before);
            platform_hex(uxGetNumberOfFreeNetworkBuffers());platform_hex(uxGetMinimumFreeNetworkBuffers());
            platform_hex(tcp_packets);platform_hex(upload_repeats);platform_puts("\n");
            assert(uxGetNumberOfFreeNetworkBuffers()==free_before&&tcp_packets>=2000);
            platform_puts("PASS network: a 2,000-segment upload, every segment acknowledged, returns every network buffer\n");
            platform_exit(0);
        }
        for(unsigned i=0;tcp_next-upload_first!=total;++i){
            if(i==3000){platform_puts("upload stalled ");platform_hex(tcp_next-upload_first);platform_hex(tcp_packets);
                platform_hex(upload_repeats);platform_hex(aic8800_network_tx_depth(&net.network));
                platform_hex(aic8800_network_tx_refused(&net.network));platform_hex(net.network.tx_bus_completions);platform_puts("\n");}
            assert(i<3000);vTaskDelay(1);}
        platform_puts("upload sends ");platform_hex(sends);platform_hex(tcp_packets);platform_hex(upload_repeats);platform_puts("\n");
        assert(sends==32&&tcp_packets>=33&&window_scale&&!aic8800_network_tx_refused(&net.network));
        platform_puts("PASS network: the send window holds a 33-segment upload in flight, and the full adapter queue holds back the stack without a loss\n");
        platform_exit(0);
    }
    uint64_t udp=open_socket(0,7000);
    /* UDP output holds a datagram whose next hop has no ARP entry, asks for the address and sends the datagram when the
     * reply arrives (patches/freertos-tcp-udp-arp-hold.patch): the first datagram to the peer arrives and is echoed. */
    struct sunstone_net_request probe={.operation=SUNSTONE_NET_SEND,.handle=udp,.port=9000,.timeout=1000,.bytes=1};
    memcpy(probe.address,peer_ip,4);probe.payload[0]='p';assert(call(&probe).result==SUNSTONE_NET_OK);
    probe=(struct sunstone_net_request){.operation=SUNSTONE_NET_RECEIVE,.handle=udp,.timeout=1000,.bytes=32};
    struct sunstone_net_reply echoed=call(&probe);
    assert(echoed.result==SUNSTONE_NET_OK&&echoed.bytes==1&&echoed.payload[0]=='p'&&udp_packets==1);
    exchange(udp,"native UDP");
    struct sunstone_net_request r={.operation=SUNSTONE_NET_RECEIVE,.handle=udp,.timeout=10,.bytes=32};
    assert(call(&r).result==SUNSTONE_NET_TIMEOUT);exchange(udp,"UDP after timeout");
    uint64_t tcp=open_socket(1,7001);r=(struct sunstone_net_request){.operation=SUNSTONE_NET_CONNECT,.handle=tcp,.timeout=5000,.port=9000};
    memcpy(r.address,peer_ip,4);assert(call(&r).result==SUNSTONE_NET_OK);exchange(tcp,"native TCP");
    assert(syn_packets==1&&tcp_packets==1&&udp_packets==3&&net.network.rx_packets>=4);
    close_socket(tcp);close_socket(udp);
    /* Definite socket limit refusal and successful disposal permit reuse. */
    uint64_t handles[4];for(unsigned i=0;i<4;++i)handles[i]=open_socket(0,7100+i);
    r=(struct sunstone_net_request){.operation=SUNSTONE_NET_OPEN_TCP,.timeout=100,.port=7200};assert(call(&r).result==SUNSTONE_NET_BUSY);
    for(unsigned i=0;i<4;++i)close_socket(handles[i]);
    /* A timed-out close retains its handle after disposal. The allocator may
     * immediately reuse its address for a different owned socket. */
    uint64_t old_handle=open_socket(0,7250);struct sunstone_net_socket *old_record=NULL;
    for(unsigned i=0;i<4;++i)if(net.sockets[i].handle==old_handle)old_record=&net.sockets[i];
    assert(old_record);uintptr_t old_address=(uintptr_t)old_record->socket;
    vTaskSuspend(FreeRTOS_GetIPTaskHandle());
    r=(struct sunstone_net_request){.operation=SUNSTONE_NET_CLOSE,.handle=old_handle,.timeout=10};
    assert(call(&r).result==SUNSTONE_NET_TIMEOUT);vTaskResume(FreeRTOS_GetIPTaskHandle());
    for(unsigned i=0;i<100&&!atomic_load(&old_record->disposed);++i)vTaskDelay(1);
    assert(atomic_load(&old_record->disposed)&&!atomic_load(&old_record->disposal_address));
    uint64_t reused=open_socket(0,7251);struct sunstone_net_socket *new_record=NULL;
    for(unsigned i=0;i<4;++i)if(net.sockets[i].handle==reused)new_record=&net.sockets[i];
    assert(new_record&&(uintptr_t)new_record->socket==old_address);
    close_socket(reused);close_socket(old_handle);
    /* Output spans may not overwrite any retained radio object. */
    r=(struct sunstone_net_request){.operation=SUNSTONE_NET_OPEN_UDP,.timeout=10};
    assert(!sunstone_net_submit(&net,&r,(uint64_t *)&host));
    assert(!sunstone_net_receive(&net,(struct sunstone_net_reply *)&transport,0));
    /* Queue saturation cannot create an unbounded bind wait. The timeout reply
     * retains its allocated socket, then explicit close observes real disposal. */
    TaskHandle_t ip_task=FreeRTOS_GetIPTaskHandle();vTaskSuspend(ip_task);
    IPStackEvent_t event={eNoEvent,NULL};unsigned queued=0;while(xSendEventStructToIPTask(&event,0)==pdPASS){assert(++queued<=ipconfigEVENT_QUEUE_LENGTH);}
    r=(struct sunstone_net_request){.operation=SUNSTONE_NET_OPEN_UDP,.timeout=10,.port=7300};struct sunstone_net_reply retained=call(&r);
    assert(retained.result==SUNSTONE_NET_TIMEOUT&&retained.handle);vTaskResume(ip_task);close_socket(retained.handle);
    if(case_offline){
        /* Taken offline while the transport reads a frame: the adapter queues nothing new, but it still finishes that
         * accepted read, so the read does not wait out its deadline (run a983ea13). */
        const uint64_t transfers=transport.completed_transfers;
        uint8_t frame[60]={0};memcpy(frame,local_mac,6);memcpy(frame+6,peer_mac,6);frame[12]=0x08;frame[13]=0x00;
        enqueue(frame,sizeof(frame));
        vTaskSuspend(net.worker);
        /* The worker's own steps, here, until the transport has submitted the frame's read. */
        for(unsigned i=0;i<2000&&!(transport.pending&&host.request.command==53&&!(host.request.argument>>31));++i){aic8800_network_poll(&net.network);m.now+=1;}
        assert(transport.pending&&host.request.command==53&&!(host.request.argument>>31)&&!net.network.active&&aic8800_network_offline(&net.network));
        vTaskResume(net.worker);
        for(unsigned i=0;i<500&&(transport.pending||transport.held);++i)vTaskDelay(1);
        assert(transport.state!=AIC8800_TRANSPORT_FAULT&&!transport.pending&&!transport.held);
        assert(transport.completed_transfers>transfers);
        platform_puts("PASS network: offline finishes the transport's accepted read\n");platform_exit(0);
    }
    {
        udp=open_socket(0,7400);++wifi.association_generation;
        r=(struct sunstone_net_request){.operation=SUNSTONE_NET_SEND,.handle=udp,.timeout=1000,.port=9000,.bytes=4};memcpy(r.address,peer_ip,4);
        retained=call(&r);assert(retained.result==SUNSTONE_NET_LINK_LOST&&!aic8800_network_ready(&net.network));
        assert(net.sockets[0].socket||net.sockets[1].socket||net.sockets[2].socket||net.sockets[3].socket);
        platform_puts("PASS network: real TCP/UDP, bounded sockets/bind/disposal; generation change revokes retained handles\n");
    }
    platform_exit(0);
}
_Noreturn void __assert_func(const char *file,int line,const char *function,const char *expression)
{(void)function;(void)expression;platform_panic(file,(unsigned)line);}
void vApplicationStackOverflowHook(TaskHandle_t task,char *name){(void)task;platform_panic(name,0);}
static void arguments(void)
{
    char command[128]={0};uint64_t block[2]={(uintptr_t)command,sizeof(command)};
    register uint64_t operation __asm__("x0")=0x15;register uint64_t *arg __asm__("x1")=block;
    __asm__ volatile("hlt #0xf000":"+r"(operation):"r"(arg):"memory");
    if(operation==0)for(unsigned i=0;i+7<sizeof(command);++i){
        if(!memcmp(command+i,"entropy",7))case_entropy=1;
        if(!memcmp(command+i,"late",4))case_late=1;
        if(!memcmp(command+i,"offline",7))case_offline=1;
        if(i+6<=sizeof(command)&&!memcmp(command+i,"window",6))case_window=1;
        if(i+6<=sizeof(command)&&!memcmp(command+i,"upload",6))case_upload=1;
        if(i+14<=sizeof(command)&&!memcmp(command+i,"upload-request",14))case_request=1;
        if(i+14<=sizeof(command)&&!memcmp(command+i,"upload-buffers",14))case_buffers=1;
        if(i+12<=sizeof(command)&&!memcmp(command+i,"credit-stall",12))case_credit=1;
        if(!memcmp(command+i,"alias",5))case_alias=1;
        if(i+3<=sizeof(command)&&!memcmp(command+i,"sae",3))case_sae=1;
        if(!memcmp(command+i,"inbound",7))case_inbound=1;
        if(i+5<=sizeof(command)&&!memcmp(command+i,"rekey",5))case_rekey=case_inbound=1;
        if(!memcmp(command+i,"cancel",6))inbound_cancel=1;
        if(!memcmp(command+i,"timeout",7))inbound_timeout=1;
        if(!memcmp(command+i,"queue",5))inbound_queue=1;
        if(!memcmp(command+i,"pending",7))inbound_pending=1;
        if(i+10<=sizeof(command)&&!memcmp(command+i,"late-child",10))inbound_late=1;
        if(i+10<=sizeof(command)&&!memcmp(command+i,"lost-child",10))inbound_loss=1;
    }
}
void kernel_main(void)
{
    platform_init();arguments();checkpoint();
    TaskHandle_t app=xTaskCreateStatic(application,"network-app",4096,NULL,5,app_stack,&app_task);assert(app);
    struct sunstone_net_config c={.network={.transport=&transport,.tx_timeout=5000,.queue_timeout=5000,
        .random32=random32,.sequence=sequence,.entropy_context=&m,.entropy_record=1,
        .address={10,0,0,2},.netmask={255,255,255,0},.gateway={10,0,0,1}},.bootstrap=app,.clients={app}};
    if(case_rekey)memcpy(c.network.dns,(uint8_t[]){10,0,0,1},4);
    assert(sunstone_net_init(&net,&c));vTaskStartScheduler();platform_panic("scheduler",0);
}
