/* SPDX-License-Identifier: Apache-2.0 */
#include "bt-hfp-fixture.h"

static void gateway_configure(struct fixture *f, struct bt_acl *a)
{
    config_ready(f, a);
}

static void commands_and_indicators(void)
{
    struct gateway g;establish(&g);
    command_bytes(&g,"AT+CMER=,,,0,\r");response_bytes(&g,"\r\nOK\r\n");assert(!g.ag.reporting && g.ag.cmer_mode==3);
    command_bytes(&g,"AT+CMER=,,,1\r");response_bytes(&g,"\r\nOK\r\n");assert(g.ag.reporting);
    command_bytes(&g,"AT+BIA=0,0,0,0,,0,,1,0,1\r");response_bytes(&g,"\r\nOK\r\n");assert(g.ag.active==94);
    const uint8_t actual[]={1,1,2,0,4,1,3};assert(bt_hfp_ag_indicators(&g.ag,actual)==1);
    response_bytes(&g,"\r\n+CIEV: 2,1\r\n\r\n+CIEV: 3,2\r\n\r\n+CIEV: 5,4\r\n\r\n+CIEV: 7,3\r\n");
    command_bytes(&g,"AT+CIND?\r");response_bytes(&g,"\r\n+CIND: 1,1,2,0,4,1,3\r\n\r\nOK\r\n");
    command_bytes(&g,"AT+VGM=15\rAT+VGS=0\r");response_bytes(&g,"\r\nOK\r\n\r\nOK\r\n");assert(g.ag.gain_valid==3 && g.ag.microphone_gain==15 && !g.ag.speaker_gain);
    command_bytes(&g,"AT+BVRA=1\rAT+BAC=1,2\rAT+VGM=16\r");response_bytes(&g,"\r\nERROR\r\n\r\nERROR\r\n\r\nERROR\r\n");
    assert(g.ag.phase==BT_HFP_AG_READY && g.sdp.profile.brsf_features==BT_HFP_AG_FEATURES);
    uint8_t invalid[]={0,0,0,0,6,0,4};struct bt_hfp_ag before=g.ag;
    assert(bt_hfp_ag_indicators(&g.ag,invalid)==-1 && !memcmp(&before,&g.ag,sizeof(before)));
    assert(bt_hfp_ag_indicators(&g.ag,g.ag.indicators)==-1);
    puts("AG command, omitted CMER, indicator and gain assertions passed");
}
static void close_success(void)
{
    struct gateway g;establish(&g);
    /* Account for every credit-only frame before the separate close reply. */
    while(g.rf.d.next_output<g.rf.d.lower.outputs){unsigned out=g.rf.d.next_output++;
        const uint8_t *p=g.rf.d.lower.output[out]+4;
        expected_frame(&g.rf,out,14,RFCOMM_UIH|0x10,0,0,0,p[3]);}
    rin(&g.rf,0,RFCOMM_DISC|0x10,1,0,0,-1);
    expected_frame(&g.rf,rout(&g.rf),0,RFCOMM_UA|0x10,1,0,0,-1);l2close(&g.rf);
    assert(bt_hfp_ag_step(&g.ag,64,32,UINT64_MAX)==0 && g.ag.phase==BT_HFP_AG_CLOSED);
    assert(bt_hfp_ag_release(&g.ag)==1 && bt_rfcomm_release(&g.rf.client)==1);
    assert(g.sdp.sessions[0].channel==1 && g.rf.d.lower.q.channels[0].state==BT_L2CAP_OPEN);
}

static void backpressure_timeout_and_close(void)
{
    struct gateway g;establish(&g);g.rf.d.lower.automatic_credits=0;
    command_bytes(&g,"AT+VGM=4\r");assert(ag_poll(&g)==1);uint64_t tx=g.ag.transmit;assert(tx);
    /* Close retains the accepted response until actual controller retirement. */
    for(unsigned i=0;i<8;++i)assert(ag_poll(&g)==1);
    assert(g.ag.transmit==tx && bt_hfp_ag_close(&g.ag,g.rf.d.lower.f.now+100)==1);
    assert(bt_hfp_ag_step(&g.ag,64,32,UINT64_MAX)==1 && g.ag.transmit==tx && bt_hfp_ag_release(&g.ag)==-1);
    g.rf.d.lower.f.now=g.rf.client.close_deadline;
    assert(bt_hfp_ag_step(&g.ag,64,32,UINT64_MAX)==-1 && g.ag.phase==BT_HFP_AG_FAULT && g.ag.transmit==tx);
    /* A fresh session stalls CMER response before any UART acceptance. */
    incoming_start(&g);ag_init(&g);command_bytes(&g,"AT+BRSF=0\r");response_bytes(&g,"\r\n+BRSF: 0\r\n\r\nOK\r\n");
    command_bytes(&g,"AT+CIND=?\rAT+CIND?\r");
    response_bytes(&g,"\r\n+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3)),(\"callheld\",(0-2)),(\"signal\",(0-5)),(\"roam\",(0,1)),(\"battchg\",(0-5))\r\n\r\nOK\r\n\r\n+CIND: 0,0,0,0,0,0,4\r\n\r\nOK\r\n");
    command_bytes(&g,"AT+CMER=3,0,0,1\r");g.rf.d.lower.f.room=0;
    assert(bt_hfp_ag_step(&g.ag,64,32,UINT64_MAX)==1 && g.ag.phase==BT_HFP_AG_INITIALIZING);
    g.rf.d.lower.f.now=g.ag.response_deadline;
    assert(bt_hfp_ag_step(&g.ag,64,32,UINT64_MAX)==-1 && g.ag.error==BT_HFP_AG_EXPIRED && g.ag.transmit);
}
/* Whatever ended the service, the end of the headset's link releases it, for that headset's next connection. */
static void fault_ends_with_link(void)
{
    const uint8_t lost[]={0,0x23,0,0x13};
    for(unsigned serial=0;serial<2;++serial){
        struct gateway g;incoming_start(&g);ag_init(&g);
        if(serial){assert(bt_hfp_ag_close(&g.ag,g.rf.d.lower.f.now+100)==1);g.rf.d.lower.f.now=g.rf.client.close_deadline;}
        else g.rf.d.lower.f.now=g.ag.setup_deadline;      /* a headset that says nothing */
        assert(bt_hfp_ag_step(&g.ag,64,32,UINT64_MAX)==-1 && g.ag.phase==BT_HFP_AG_FAULT);
        assert(g.rf.client.phase==(serial?BT_RFCOMM_FAULT:BT_RFCOMM_OPEN) && bt_hfp_ag_release(&g.ag)==-1);
        event(&g.rf.d.lower.f,HCI_EV_DISCONN_COMPLETE,lost,sizeof(lost));lower_poll(&g);
        assert(g.rf.d.lower.a.links[0].state==BT_ACL_CLOSED);g.rf.allowed=0;
        for(unsigned i=0;i<6 && g.rf.client.phase!=BT_RFCOMM_CLOSED;++i){assert(bt_rfcomm_pump(&g.rf.client)>=0);lower_poll(&g);}
        assert(g.rf.client.phase==BT_RFCOMM_CLOSED && bt_hfp_ag_release(&g.ag)==1 && g.ag.phase==BT_HFP_AG_OFF);
        assert(bt_rfcomm_release(&g.rf.client)==1);
    }
}
static void malformed_and_security(void)
{
    struct gateway g;incoming_start(&g);ag_init(&g);
    command_bytes(&g,"AT+CIND?\rAT+BRSF=4294967296\r");response_bytes(&g,"\r\nERROR\r\n\r\nERROR\r\n");
    char line[59];memset(line,'A',58);line[58]=0;
    for(unsigned i=0;i<3;++i){command_bytes(&g,line);for(unsigned j=0;j<3;++j)assert(ag_poll(&g)==1);}
    assert(g.ag.discard);command_bytes(&g,"\rAT+BRSF=0\r");response_bytes(&g,"\r\nERROR\r\n\r\n+BRSF: 0\r\n\r\nOK\r\n");
    command_bytes(&g,"AT+C");assert(ag_poll(&g)==1 && g.ag.line_deadline);g.rf.d.lower.f.now=g.ag.line_deadline;
    assert(bt_hfp_ag_step(&g.ag,64,32,UINT64_MAX)==-1 && g.ag.error==BT_HFP_AG_EXPIRED && g.ag.line_length==4);
    incoming_start(&g);ag_init(&g);g.rf.allowed=0;unsigned accesses=g.rf.d.lower.f.accesses;
    assert(bt_hfp_ag_step(&g.ag,64,32,UINT64_MAX)==-1 && g.ag.error==BT_HFP_AG_LOWER && g.rf.d.lower.f.accesses==accesses);
}
static void call(struct gateway *g,const char *command,const char *expected)
{command_bytes(g,command);response_bytes(g,expected);}
static const char cind_test[]="\r\n+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3)),(\"callheld\",(0-2)),(\"signal\",(0-5)),(\"roam\",(0,1)),(\"battchg\",(0-5))\r\n\r\nOK\r\n";
/* The queries headsets send after setup keep their answers without call
 * control; call commands are refused. */
static void queries(void)
{
    struct gateway g;establish(&g);
    call(&g,"ATA\r","\r\nERROR\r\n");
    call(&g,"AT+CMEE=1\r","\r\nOK\r\n");assert(g.ag.control.cmee);
    call(&g,"AT+CLIP=1\r","\r\nOK\r\n");call(&g,"AT+CCWA=1\r","\r\nOK\r\n");
    call(&g,"AT+COPS=3,0\r","\r\nOK\r\n");call(&g,"AT+COPS?\r","\r\n+COPS: 0\r\n\r\nOK\r\n");
    call(&g,"AT+CNUM\r","\r\nOK\r\n");call(&g,"AT+CLCC\r","\r\nOK\r\n");
    assert(g.ag.control.clip && g.ag.control.ccwa && g.ag.control.format);
    call(&g,"AT+BCC\r","\r\n+CME ERROR: 3\r\n");
    call(&g,"ATA\r","\r\nERROR\r\n");call(&g,"ATD1;\r","\r\nERROR\r\n");call(&g,"AT+CHUP\r","\r\nERROR\r\n");
    call(&g,"AT+BLDN\r","\r\nERROR\r\n");call(&g,"AT+VTS=5\r","\r\nERROR\r\n");
    puts("AG queries without call control: CMEE, CLIP, CCWA, COPS, CNUM, CLCC and BCC passed; call commands refused");
}
/* HFP 1.9 4.25: the HF button (AT+BVRA) and AG-initiated +BVRA. */
static void voice_establish(struct gateway *g,unsigned hf)
{
    incoming_start_features(g,BT_HFP_AG_VOICE);const uint8_t actual[]={0,0,0,0,0,0,4};
    assert(bt_hfp_ag_init(&g->ag,&g->rf.client,actual,100000000,1000000,0,2)==-1);
    assert(bt_hfp_ag_init(&g->ag,&g->rf.client,actual,100000000,1000000,0,1)==1 && g->ag.voice);
    char brsf[24];snprintf(brsf,sizeof(brsf),"AT+BRSF=%u\r",hf);call(g,brsf,"\r\n+BRSF: 4\r\n\r\nOK\r\n");
    /* Before the service-level connection both directions are refused. */
    g->ag.voice_admit=1;assert(bt_hfp_ag_voice(&g->ag,1)==-1);call(g,"AT+BVRA=1\r","\r\nERROR\r\n");g->ag.voice_admit=0;
    command_bytes(g,"AT+CIND=?\rAT+CIND?\r");
    char both[300];snprintf(both,sizeof(both),"%s\r\n+CIND: 0,0,0,0,0,0,4\r\n\r\nOK\r\n",cind_test);response_bytes(g,both);
    call(g,"AT+CMER=3,0,0,1\r","\r\nOK\r\n");assert(g->ag.phase==BT_HFP_AG_READY);
}
static void voice_recognition(void)
{
    struct gateway g;voice_establish(&g,BT_HFP_AG_HF_VOICE);
    /* Refused while the application does not admit an activation, while
     * recognition is off for =0, and for enhanced status. */
    call(&g,"AT+BVRA=1\r","\r\nERROR\r\n");call(&g,"AT+BVRA=0\r","\r\nERROR\r\n");
    g.ag.voice_admit=1;call(&g,"AT+BVRA=2\r","\r\nERROR\r\n");call(&g,"AT+BVRA=\r","\r\nERROR\r\n");
    call(&g,"AT+BVRA=11\r","\r\nERROR\r\n");assert(!g.ag.recognition && g.ag.phase==BT_HFP_AG_READY);
    /* An admitted request commits only once the UART accepts the whole OK. */
    command_bytes(&g,"AT+BVRA=1\r");g.rf.d.lower.f.room=0;assert(bt_hfp_ag_step(&g.ag,64,32,UINT64_MAX)==1);
    assert(g.ag.response_length && g.ag.pending_recognition && !g.ag.recognition && bt_hfp_ag_voice(&g.ag,0)==-1);
    response_bytes(&g,"\r\nOK\r\n");assert(g.ag.recognition);
    call(&g,"AT+BVRA=1\r","\r\nERROR\r\n");assert(bt_hfp_ag_voice(&g.ag,1)==-1);
    call(&g,"AT+BVRA=0\r","\r\nOK\r\n");assert(!g.ag.recognition);
    call(&g,"AT+BVRA=0\r","\r\nERROR\r\n");
    /* AG-initiated start and end; one response owns the serial stream. */
    assert(bt_hfp_ag_voice(&g.ag,0)==-1 && bt_hfp_ag_voice(&g.ag,2)==-1);
    assert(bt_hfp_ag_voice(&g.ag,1)==1 && !g.ag.recognition && bt_hfp_ag_voice(&g.ag,1)==0);
    response_bytes(&g,"\r\n+BVRA: 1\r\n");assert(g.ag.recognition);
    assert(bt_hfp_ag_voice(&g.ag,0)==1);response_bytes(&g,"\r\n+BVRA: 0\r\n");assert(!g.ag.recognition);
    /* A partial command line also owns it. */
    command_bytes(&g,"AT+BV");assert(ag_poll(&g)==1 && g.ag.line_deadline && bt_hfp_ag_voice(&g.ag,1)==0);
    call(&g,"RA=1\r","\r\nOK\r\n");assert(g.ag.recognition);
    /* An unanswered +BVRA expires like any response. */
    call(&g,"AT+BVRA=0\r","\r\nOK\r\n");assert(bt_hfp_ag_voice(&g.ag,1)==1);
    g.rf.d.lower.f.room=0;assert(bt_hfp_ag_step(&g.ag,64,32,UINT64_MAX)==1);g.rf.d.lower.f.now=g.ag.response_deadline;
    assert(bt_hfp_ag_step(&g.ag,64,32,UINT64_MAX)==-1 && g.ag.error==BT_HFP_AG_EXPIRED && !g.ag.recognition);
    /* A headset without voice recognition is refused both ways. */
    struct gateway plain;voice_establish(&plain,0);plain.ag.voice_admit=1;
    call(&plain,"AT+BVRA=1\r","\r\nERROR\r\n");assert(bt_hfp_ag_voice(&plain.ag,1)==-1 && !plain.ag.recognition);
    puts("AG voice recognition: admitted AT+BVRA commits at acceptance, AG +BVRA, refusals and expiry passed");
}
#ifdef SUNSTONE_BT_HFP_CALL_CONTROL
/* Call control: one call, AG-owned call indicators, RING/CLIP alerts,
 * HF answer/reject/terminate/dial and the mandatory status queries. */
static void call_establish(struct gateway *g,unsigned codecs)
{
    incoming_start_features(g,BT_HFP_AG_CALL_FEATURES|(codecs?512u:0u));
    const uint8_t service[]={1,0,0,0,5,0,4},busy[]={1,1,0,0,5,0,4};
    assert(bt_hfp_ag_init_calls(&g->ag,&g->rf.client,busy,100000000,1000000,codecs,0,1000000)==-1);
    assert(bt_hfp_ag_init_calls(&g->ag,&g->rf.client,service,100000000,1000000,codecs,0,60000001)==-1);
    assert(bt_hfp_ag_init_calls(&g->ag,&g->rf.client,service,100000000,1000000,codecs,0,1000000)==1 && g->ag.calls);
    if(codecs){command_bytes(g,"AT+BRSF=128\r");response_bytes(g,"\r\n+BRSF: 864\r\n\r\nOK\r\n");
        command_bytes(g,"AT+BAC=1,2\r");response_bytes(g,"\r\nOK\r\n");}
    else {command_bytes(g,"AT+BRSF=0\r");response_bytes(g,"\r\n+BRSF: 352\r\n\r\nOK\r\n");}
    command_bytes(g,"AT+CIND=?\rAT+CIND?\r");
    response_bytes(g,"\r\n+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3)),(\"callheld\",(0-2)),(\"signal\",(0-5)),(\"roam\",(0,1)),(\"battchg\",(0-5))\r\n\r\nOK\r\n\r\n+CIND: 1,0,0,0,5,0,4\r\n\r\nOK\r\n");
    /* No call command is admitted before service-level setup completes. */
    command_bytes(g,"AT+CLCC\r");response_bytes(g,"\r\nERROR\r\n");
    command_bytes(g,"AT+CMER=3,0,0,1\r");response_bytes(g,"\r\nOK\r\n");assert(g->ag.phase==BT_HFP_AG_READY);
}
static void call_control(void)
{
    struct gateway g;call_establish(&g,0);
    call(&g,"ATA\r","\r\nERROR\r\n");
    call(&g,"AT+CMEE=1\r","\r\nOK\r\n");assert(g.ag.control.cmee);
    call(&g,"ATA\r","\r\n+CME ERROR: 3\r\n");call(&g,"AT+CMEE=2\r","\r\nERROR\r\n");
    call(&g,"AT+CLIP=1\r","\r\nOK\r\n");call(&g,"AT+CCWA=1\r","\r\nOK\r\n");
    call(&g,"AT+COPS=3,0\r","\r\nOK\r\n");call(&g,"AT+COPS?\r","\r\n+COPS: 0\r\n\r\nOK\r\n");
    call(&g,"AT+CNUM\r","\r\nOK\r\n");call(&g,"AT+CLCC\r","\r\nOK\r\n");
    assert(g.ag.control.clip && g.ag.control.ccwa && g.ag.control.format);
    call(&g,"AT+BCC\r","\r\n+CME ERROR: 3\r\n");call(&g,"AT+NREC=0\r","\r\nERROR\r\n");
    call(&g,"ATD>1;\r","\r\nERROR\r\n");call(&g,"AT+BLDN\r","\r\nERROR\r\n");
    call(&g,"AT+VTS=5\r","\r\n+CME ERROR: 3\r\n");call(&g,"AT+CHUP\r","\r\n+CME ERROR: 3\r\n");
    call(&g,"ATD12\"3;\r","\r\nERROR\r\n");call(&g,"ATD123\r","\r\nERROR\r\n");
    /* Application refusals leave state unchanged. */
    const uint8_t active[]={1,1,0,0,5,0,4};assert(bt_hfp_ag_indicators(&g.ag,active)==-1);
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_ALERTING,0,0)==-1 && bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_END,0,0)==-1);
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_INCOMING,"55\"5",129)==-1 && bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_INCOMING,"555",127)==-1);
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_INCOMING,0,129)==-1 && bt_hfp_ag_call(&g.ag,9,0,0)==-1);
    /* Incoming call: callsetup precedes RING and CLIP; ATA answers it. */
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_INCOMING,"5551212",129)==1);
    response_bytes(&g,"\r\n+CIEV: 3,1\r\n\r\nRING\r\n\r\n+CLIP: \"5551212\",129\r\n");
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_INCOMING,"1",129)==-1);
    call(&g,"AT+CLCC\r","\r\n+CLCC: 1,1,4,0,0,\"5551212\",129\r\n\r\nOK\r\n");
    g.rf.d.lower.f.now=g.ag.next_ring;response_bytes(&g,"\r\nRING\r\n\r\n+CLIP: \"5551212\",129\r\n");
    call(&g,"ATD1;\r","\r\n+CME ERROR: 3\r\n");
    call(&g,"ATA\r","\r\nOK\r\n\r\n+CIEV: 2,1\r\n\r\n+CIEV: 3,0\r\n");
    assert(g.ag.control.call.call==1 && !g.ag.control.call.setup && g.ag.indicators[1]==1 && !g.ag.indicators[2]);
    call(&g,"AT+CLCC\r","\r\n+CLCC: 1,1,0,0,0,\"5551212\",129\r\n\r\nOK\r\n");
    call(&g,"AT+VTS=#\r","\r\nOK\r\n");call(&g,"AT+VTS=+\r","\r\nERROR\r\n");
    assert(g.ag.control.dtmf=='#' && g.ag.control.dtmf_count==1);
    call(&g,"AT+CHUP\r","\r\nOK\r\n\r\n+CIEV: 2,0\r\n");assert(!g.ag.control.call.call);
    /* Rejecting an incoming call without a number sends RING alone. */
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_INCOMING,0,0)==1);response_bytes(&g,"\r\n+CIEV: 3,1\r\n\r\nRING\r\n");
    call(&g,"AT+CHUP\r","\r\nOK\r\n\r\n+CIEV: 3,0\r\n");
    /* HF dialing: setup2, application alerting and connection, then end. */
    call(&g,"ATD+15551212;\r","\r\nOK\r\n\r\n+CIEV: 3,2\r\n");
    assert(g.ag.control.last.length==9 && g.ag.control.last.type==145);
    call(&g,"AT+CLCC\r","\r\n+CLCC: 1,0,2,0,0,\"+15551212\",145\r\n\r\nOK\r\n");
    command_bytes(&g,"AT+CLCC\r");assert(ag_poll(&g)==1 && g.ag.response_length);
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_ALERTING,0,0)==0 && g.ag.control.call.setup==2);
    response_bytes(&g,"\r\n+CLCC: 1,0,2,0,0,\"+15551212\",145\r\n\r\nOK\r\n");
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_ALERTING,0,0)==1);response_bytes(&g,"\r\n+CIEV: 3,3\r\n");
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_ACTIVE,0,0)==1);response_bytes(&g,"\r\n+CIEV: 2,1\r\n\r\n+CIEV: 3,0\r\n");
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_END,0,0)==1);response_bytes(&g,"\r\n+CIEV: 2,0\r\n");
    call(&g,"AT+BLDN\r","\r\nOK\r\n\r\n+CIEV: 3,2\r\n");
    call(&g,"AT+CHUP\r","\r\nOK\r\n\r\n+CIEV: 3,0\r\n");
    /* Dialing needs network service; plain ERROR without extended errors. */
    const uint8_t none[]={0,0,0,0,0,0,4};assert(bt_hfp_ag_indicators(&g.ag,none)==1);
    response_bytes(&g,"\r\n+CIEV: 1,0\r\n\r\n+CIEV: 5,0\r\n");
    call(&g,"ATD1;\r","\r\n+CME ERROR: 30\r\n");call(&g,"AT+CMEE=0\r","\r\nOK\r\n");
    call(&g,"AT+BLDN\r","\r\nERROR\r\n");assert(!g.ag.control.call.setup);
    /* Without indicator reports, RING starts at once. */
    call(&g,"AT+CMER=3,0,0,0\r","\r\nOK\r\n");
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_INCOMING,"7",129)==1);
    response_bytes(&g,"\r\nRING\r\n\r\n+CLIP: \"7\",129\r\n");
    assert(bt_hfp_ag_call(&g.ag,BT_HFP_AG_CALL_ACTIVE,0,0)==1 && g.ag.indicators[1]==1);
    for(unsigned i=0;i<8;++i)assert(ag_poll(&g)==1 && !g.ag.response_length);
    /* Without ring_us the AG answers queries but has no call control. */
    struct gateway legacy;establish(&legacy);
    command_bytes(&legacy,"AT+CLCC\r");response_bytes(&legacy,"\r\nOK\r\n");
    command_bytes(&legacy,"ATA\r");response_bytes(&legacy,"\r\nERROR\r\n");
    assert(bt_hfp_ag_call(&legacy.ag,BT_HFP_AG_CALL_INCOMING,0,0)==-1);
    /* With codec negotiation the HF may request an audio connection. */
    struct gateway wide;call_establish(&wide,6);
    call(&wide,"AT+BCC\r","\r\nOK\r\n");assert(wide.ag.control.audio_requests==1);
    assert(bt_hfp_ag_select_codec(&wide.ag,2)==1);response_bytes(&wide,"\r\n+BCS: 2\r\n");
    call(&wide,"AT+BCC\r","\r\nERROR\r\n");assert(wide.ag.control.audio_requests==1);
    call(&wide,"AT+BCS=2\r","\r\nOK\r\n");assert(wide.ag.selected_codec==2);
    puts("AG call control: RING/CLIP, answer, reject, terminate, dial, redial, DTMF, CLCC, COPS, CNUM, CMEE and BCC passed");
}
#endif
int main(int argc,char **argv)
{
    if(argc!=2 || strcmp(argv[1],"--remaining"))commands_and_indicators();
    close_success();backpressure_timeout_and_close();fault_ends_with_link();malformed_and_security();queries();voice_recognition();
#ifdef SUNSTONE_BT_HFP_CALL_CONTROL
    call_control();
#endif
    puts("AG SLC, truthful SDP features, bounded AT streams/indicators, response acceptance and retained faults pass over incoming HCI/ACL/SDP/RFCOMM.");return 0;
}
