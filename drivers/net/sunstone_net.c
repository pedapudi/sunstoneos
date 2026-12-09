/* Socket event setup follows the MIT FreeRTOS+TCP socket implementation.
 * Copyright (C) 2022 Amazon.com, Inc. or its affiliates. All Rights Reserved.
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
 * of the Software, and to permit persons to whom the Software is furnished to
 * do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE. */
#include "sunstone_net.h"
#include "a733_radio_profile.h"
#include "sunstone_notify.h"
#include "a733_range.h"
#include "FreeRTOS_IP_Private.h"
#include "FreeRTOS_DNS.h"
#include "event_groups.h"
#include "sunstone_deadline.h"
#include <string.h>
/* Polling-only reference images do not link a precise timer. An event-driven
 * provider is admitted only when the complete deadline runtime is linked. */
extern int sunstone_deadline_register(void) __attribute__((weak));
extern int sunstone_deadline_wait_until(uint64_t) __attribute__((weak));
extern uint64_t sunstone_deadline_now_us(void) __attribute__((weak));
static struct sunstone_net *service;
void sunstone_net_event(void)
{if(service&&service->config.events.bind&&service->worker)xTaskNotifyGive(service->worker);}
void sunstone_net_event_from_isr(BaseType_t *woken)
{if(service&&service->config.events.bind&&service->worker)vTaskNotifyGiveFromISR(service->worker,woken);}
static uint64_t net_now_us(const struct sunstone_net *s)
{return s->config.events.bind?sunstone_deadline_now_us():(uint64_t)xTaskGetTickCount()*(1000000u/configTICK_RATE_HZ);}
static int request_expired(const struct sunstone_net *s,const struct sunstone_net_message *m)
{return net_now_us(s)>=m->deadline_us;}
static int ip_publish(struct sunstone_net *s,unsigned client,const IPStackEvent_t *event)
{
    const unsigned bit=1u<<client;
    atomic_fetch_or_explicit(&s->ip_waiters,bit,memory_order_release);
    const int sent=xSendEventStructToIPTask(event,0)==pdPASS;
    if(sent)atomic_fetch_and_explicit(&s->ip_waiters,~bit,memory_order_acq_rel);
    return sent;
}
static void ip_capacity_event(struct sunstone_net *s)
{
    /* The trace hook runs after dequeue. Subscribe-before-send ensures that
     * capacity becoming free during a failed send leaves a persistent hint. */
    if(atomic_exchange_explicit(&s->ip_waiters,0,memory_order_acq_rel))sunstone_net_event();
}
static void socket_event(Socket_t socket)
{
    struct sunstone_net *s=service;if(!s)return;
    for(unsigned i=0;i<SUNSTONE_NET_SOCKETS;++i)if(s->sockets[i].socket==socket){
        /* vSocketWakeUpUser invokes this before publishing xEventGroup bits.
         * Capture BOUND here so a higher-priority owner sees the same event. */
        FreeRTOS_Socket_t *native=socket;
        if(native->xEventBits&eSOCKET_BOUND)atomic_store_explicit(&s->sockets[i].bound_event,1,memory_order_release);
        break;
    }
    sunstone_net_event();
}
static int socket_events(Socket_t socket)
{return FreeRTOS_setsockopt(socket,0,FREERTOS_SO_WAKEUP_CALLBACK,(void *)socket_event,sizeof(SocketWakeupCallback_t))==0;}
/* A group rekey closes the controlled port and clears ready while the lease
 * remains valid. As in operation(), a waiting request pauses (BUSY) and stops
 * only for link loss, address revocation or lease expiry (which revokes). */
static enum sunstone_net_result address_stop(struct sunstone_net *s)
{
    if(atomic_load(&s->failed)||atomic_load(&s->network.failed))return SUNSTONE_NET_LINK_LOST;
    if(atomic_load(&s->network.address_failed))return SUNSTONE_NET_ADDRESS_LOST;
    if(!aic8800_network_ready(&s->network))return SUNSTONE_NET_BUSY;
    return aic8800_network_address(&s->network,NULL)?SUNSTONE_NET_OK:SUNSTONE_NET_ADDRESS_LOST;
}
static void accept_ip_step(struct sunstone_net *s)
{
    for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i){
        struct sunstone_net_accept *a=&s->accept[i];
        unsigned state=atomic_load_explicit(&a->state,memory_order_acquire);
        if(state==SUNSTONE_ACCEPT_CANCEL){atomic_store_explicit(&a->state,SUNSTONE_ACCEPT_CANCELED,memory_order_release);continue;}
        unsigned expected=SUNSTONE_ACCEPT_START;
        if(state!=expected||!atomic_compare_exchange_strong(&a->state,&expected,SUNSTONE_ACCEPT_RUNNING))continue;
        enum sunstone_net_result stopped=address_stop(s);
        unsigned expired=net_now_us(s)>=a->deadline_us;
        if(expired||(stopped!=SUNSTONE_NET_OK&&stopped!=SUNSTONE_NET_BUSY)){
            a->result=expired?SUNSTONE_NET_TIMEOUT:stopped;
            atomic_store_explicit(&a->state,SUNSTONE_ACCEPT_CANCELED,memory_order_release);continue;
        }
        if(stopped==SUNSTONE_NET_BUSY){atomic_store_explicit(&a->state,SUNSTONE_ACCEPT_START,memory_order_release);continue;}
        Socket_t listener=s->sockets[a->listener].socket;
        if(a->operation==SUNSTONE_NET_LISTEN){
            a->result=FreeRTOS_listen(listener,1);
        }else{
            socklen_t bytes=sizeof(a->peer);
            /* The pinned accept success path queues eTCPAcceptEvent with
             * portMAX_DELAY. Its IP-task sender forces that wait to zero. */
            Socket_t child=FreeRTOS_accept(listener,&a->peer,&bytes);
            if(child==NULL){atomic_store_explicit(&a->state,SUNSTONE_ACCEPT_START,memory_order_release);continue;}
            a->result=child==FREERTOS_INVALID_SOCKET?-1:0;
            if(!a->result){
                a->socket=child;
                if(!socket_events(child)){a->result=-1;}
                /* Registration precedes publication; an accepted child has
                 * left the stack's unaccepted-child automatic close set. */
                atomic_store(&s->sockets[a->child].disposal_address,(uintptr_t)child);
            }
        }
        atomic_store_explicit(&a->state,SUNSTONE_ACCEPT_DONE,memory_order_release);
    }
}
/* These two call sites are renamed only in the pinned FreeRTOS_DNS.c.
 * Every lookup and cancellation executes in the sole IP task, including its
 * normal parser/timer callbacks. No public bind/close wait is entered. */
BaseType_t sunstone_net_dns_bind(Socket_t socket,uint16_t port)
{
    configASSERT(xIsCallingFromIPTask());
    struct freertos_sockaddr a={.sin_family=FREERTOS_AF_INET,.sin_port=port};
    return vSocketBind(socket,&a,sizeof(a),pdFALSE);
}
void sunstone_net_dns_close(Socket_t socket)
{configASSERT(xIsCallingFromIPTask());if(socket&&socket!=FREERTOS_INVALID_SOCKET)(void)vSocketClose(socket);}
/* A lookup is sent as up to ipconfigDNS_REQUEST_ATTEMPTS queries, each waiting DNS_ATTEMPT_MS for its answer, all
 * within the request's deadline. This is the pinned client's blocking path (prvGetHostByNameOp_WithRetry in
 * FreeRTOS_DNS.c, lines 1394-1420): ipconfigDNS_REQUEST_ATTEMPTS attempts (default 5, FreeRTOSIPConfigDefaults.h
 * line 2569), each waiting ipconfigDNS_RECEIVE_BLOCK_TIME_TICKS (default 5000 ms, line 2600, also the Linux
 * resolver's default timeout). This profile sets that wait to zero to select the callback path, which sends one
 * query only, so the interval is named here. A query or its answer can be lost in transit; a query whose next hop
 * has no ARP entry is not lost, because the patched UDP output holds it until the ARP reply
 * (patches/freertos-tcp-udp-arp-hold.patch). */
#define DNS_ATTEMPT_MS 5000u
static void dns_result(const char *name,void *context,struct freertos_addrinfo *address)
{
    (void)name;struct sunstone_net_dns *q=context;configASSERT(xIsCallingFromIPTask());
    /* The pinned parser ignores a reply without answers, so no address means this attempt timed out (in the stack's
     * DNS timer, vDNSCheckCallBack). The stack has already removed the attempt; the next one is issued from the IP
     * task's next step, which this wake brings forward. */
    if(!address&&q->attempt_full&&q->attempts<ipconfigDNS_REQUEST_ATTEMPTS&&service){
        unsigned expected=SUNSTONE_DNS_WAIT;
        if(atomic_compare_exchange_strong(&q->state,&expected,SUNSTONE_DNS_START)){
            atomic_fetch_add_explicit(&service->dns_retries,1,memory_order_relaxed);
            IPStackEvent_t wake={eNoEvent,NULL};(void)xSendEventStructToIPTask(&wake,0);
        }
        return;
    }
    if(atomic_load(&q->state)==SUNSTONE_DNS_WAIT){
        q->address=address&&address->ai_family==FREERTOS_AF_INET&&address->ai_addr?
            address->ai_addr->sin_address.ulIP_IPv4:0;
        atomic_store(&q->callback_ready,1);
        sunstone_net_event();
    }
}
void sunstone_net_ip_step(void)
{
    struct sunstone_net *s=service;if(!s)return;configASSERT(xIsCallingFromIPTask());
    unsigned before_dns[SUNSTONE_NET_CLIENTS],before_accept[SUNSTONE_NET_CLIENTS];
    for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i){before_dns[i]=atomic_load(&s->dns[i].state);before_accept[i]=atomic_load(&s->accept[i].state);}
    aic8800_network_ip_step();
    accept_ip_step(s);
    for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i){
        struct sunstone_net_dns *q=&s->dns[i];unsigned state=atomic_load(&q->state);
        uint64_t canceled=atomic_exchange(&q->cancel_requested,0);
        if(canceled&&canceled==atomic_load(&q->ticket)&&
            (state==SUNSTONE_DNS_START||state==SUNSTONE_DNS_WAIT||state==SUNSTONE_DNS_DONE)){
            unsigned expected=state;
            if(atomic_compare_exchange_strong(&q->state,&expected,SUNSTONE_DNS_CANCEL)){
                FreeRTOS_gethostbyname_cancel(q);atomic_store(&q->state,SUNSTONE_DNS_CANCELED);
            }
            continue;
        }
        if(state==SUNSTONE_DNS_WAIT&&atomic_load(&q->callback_ready)){
            FreeRTOS_gethostbyname_cancel(q);atomic_store(&q->state,SUNSTONE_DNS_DONE);continue;
        }
        if(state!=SUNSTONE_DNS_START)continue;
        uint64_t now=net_now_us(s);
        enum sunstone_net_result stopped=address_stop(s);
        if(now>=q->deadline_us||(stopped!=SUNSTONE_NET_OK&&stopped!=SUNSTONE_NET_BUSY)){
            q->address=0;atomic_store(&q->state,SUNSTONE_DNS_DONE);continue;
        }
        if(stopped==SUNSTONE_NET_BUSY)continue;
        /* API callback timeout is milliseconds, request timeout is ticks. The
         * owner independently enforces its earlier absolute tick deadline. */
        uint64_t remaining=q->deadline_us-now;
        uint64_t milliseconds=remaining/1000+(remaining%1000!=0);
        if(!milliseconds)milliseconds=1;
        q->attempt_full=milliseconds>DNS_ATTEMPT_MS;if(q->attempt_full)milliseconds=DNS_ATTEMPT_MS;++q->attempts;
        atomic_fetch_add_explicit(&s->dns_lookups,1,memory_order_relaxed);
        atomic_store(&q->callback_ready,0);atomic_store(&q->state,SUNSTONE_DNS_WAIT);
        uint32_t value=FreeRTOS_gethostbyname_a(q->name,dns_result,q,(TickType_t)milliseconds);
        if(value){FreeRTOS_gethostbyname_cancel(q);q->address=value;atomic_store(&q->state,SUNSTONE_DNS_DONE);}
    }
    for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i)
        if(before_dns[i]!=atomic_load(&s->dns[i].state)||before_accept[i]!=atomic_load(&s->accept[i].state))sunstone_net_event();
}
static void dns_cancel(struct sunstone_net *s,unsigned client)
{
    struct sunstone_net_dns *q=&s->dns[client];unsigned state=atomic_load(&q->state);
    if(state!=SUNSTONE_DNS_IDLE&&state!=SUNSTONE_DNS_CANCELED){
        atomic_store(&q->cancel_requested,atomic_load(&q->ticket));
        IPStackEvent_t wake={eNoEvent,NULL};(void)ip_publish(s,client,&wake);
    }
}
static int independent(const struct sunstone_net *s,const void *p,size_t n)
{
    return a733_ranges_disjoint(p,n,s,sizeof(*s))&&(!s->initialized||aic8800_network_storage_valid(p,n,&s->config.network));
}
static int client(struct sunstone_net *s)
{TaskHandle_t t=xTaskGetCurrentTaskHandle();for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i)if(s->clients[i].task==t)return (int)i;return -1;}
void sunstone_net_stack_free(void *pointer)
{
    struct sunstone_net_socket *owned=NULL;
    if(service)for(unsigned i=0;i<SUNSTONE_NET_SOCKETS;++i){
        uintptr_t expected=(uintptr_t)pointer;
        if(atomic_compare_exchange_strong(&service->sockets[i].disposal_address,&expected,0)){owned=&service->sockets[i];break;}
    }
    vPortFree(pointer);
    if(owned){atomic_store(&owned->disposed,1);sunstone_net_event();}
}
static void client_ready(struct sunstone_net *s,unsigned id)
{
    TaskHandle_t task=s->clients[id].task;
    if(!s->config.events.bind||!task)return;
    unsigned index=SS_NOTIFY_OWN;
#if configUSE_APPLICATION_TASK_TAG
    if(xTaskGetApplicationTaskTag(task))index=SS_NOTIFY_DEADLINE;
#endif
    xTaskNotifyGiveIndexed(task,index);
}
static int client_gate_enter(struct sunstone_net *s,unsigned bit)
{
    if(s->config.events.bind)atomic_fetch_or_explicit(&s->client_gate_waiters,bit,memory_order_release);
    unsigned unlocked=0;
    if(!atomic_compare_exchange_strong(&s->client_gate,&unlocked,1))return 0;
    if(s->config.events.bind)atomic_fetch_and_explicit(&s->client_gate_waiters,~bit,memory_order_acquire);
    return 1;
}
static void client_gate_leave(struct sunstone_net *s)
{
    atomic_store_explicit(&s->client_gate,0,memory_order_release);
    if(!s->config.events.bind)return;
    unsigned waiting=atomic_exchange_explicit(&s->client_gate_waiters,0,memory_order_acq_rel);
    for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i)if(waiting&(1u<<i))client_ready(s,i);
    if((waiting&(1u<<SUNSTONE_NET_CLIENTS))&&s->worker)xTaskNotifyGive(s->worker);
}
static void publish_reply(struct sunstone_net *s,struct sunstone_net_pending *p,struct sunstone_net_reply *r)
{
    if(r->result==SUNSTONE_NET_OK&&request_expired(s,&p->message)){
        r->result=SUNSTONE_NET_TIMEOUT;
        if(p->slot<SUNSTONE_NET_SOCKETS&&s->sockets[p->slot].socket&&
            p->message.request.operation!=SUNSTONE_NET_SEND&&p->message.request.operation!=SUNSTONE_NET_RECEIVE)
            s->sockets[p->slot].uncertain=1;
    }
    if(p->message.request.operation==SUNSTONE_NET_RESOLVE&&r->result!=SUNSTONE_NET_OK)dns_cancel(s,p->message.client);
    atomic_store(&s->cancel[p->message.client],0);
    if(xQueueSend(s->clients[p->message.client].reply_queue,r,0)!=pdPASS){atomic_store(&s->failed,1);aic8800_network_fault(&s->network);return;}
    p->active=0;
    client_ready(s,p->message.client);
}
static void reply(struct sunstone_net *s,struct sunstone_net_pending *p,enum sunstone_net_result result,int code,const void *bytes,unsigned length,const struct freertos_sockaddr *peer)
{
    struct sunstone_net_reply r={.ticket=p->message.ticket,.handle=p->message.request.handle,.result=result,.stack_result=code,.bytes=(uint16_t)length};
    if(bytes&&length)memcpy(r.payload,bytes,length);
    if(peer){memcpy(r.address,&peer->sin_address.ulIP_IPv4,4);r.port=FreeRTOS_ntohs(peer->sin_port);}
    publish_reply(s,p,&r);
}
static struct freertos_sockaddr address(const uint8_t ip[4],uint16_t port)
{
    struct freertos_sockaddr a={.sin_len=sizeof(a),.sin_family=FREERTOS_AF_INET,.sin_port=FreeRTOS_htons(port)};
    memcpy(&a.sin_address.ulIP_IPv4,ip,4);return a;
}
static int bind_start(struct sunstone_net *s,unsigned client,struct sunstone_net_socket *record,const uint8_t ip[4],uint16_t port)
{
    FreeRTOS_Socket_t *socket=record->socket;uint32_t value;memcpy(&value,ip,4);
    socket->xLocalAddress.ulIP_IPv4=FreeRTOS_ntohl(value);socket->bits.bIsIPv6=0;socket->usLocalPort=port;
    IPStackEvent_t event={eSocketBindEvent,socket};
    return ip_publish(s,client,&event);
}
static enum sunstone_net_result accept_stop(struct sunstone_net *s,struct sunstone_net_pending *p)
{
    if(atomic_load(&s->cancel[p->message.client])==p->message.ticket)return SUNSTONE_NET_CANCELED;
    if(request_expired(s,&p->message))return SUNSTONE_NET_TIMEOUT;
    enum sunstone_net_result stopped=address_stop(s);
    return stopped==SUNSTONE_NET_BUSY?SUNSTONE_NET_OK:stopped;
}
static void accept_collect(struct sunstone_net *s,struct sunstone_net_pending *p)
{
    struct sunstone_net_accept *a=&s->accept[p->message.client];
    enum sunstone_net_result stopped=accept_stop(s,p);
    unsigned state=atomic_load_explicit(&a->state,memory_order_acquire);
    if(stopped!=SUNSTONE_NET_OK&&state==SUNSTONE_ACCEPT_START){
        unsigned expected=state;
        (void)atomic_compare_exchange_strong(&a->state,&expected,SUNSTONE_ACCEPT_CANCEL);
        state=atomic_load_explicit(&a->state,memory_order_acquire);
    }
    if(state!=SUNSTONE_ACCEPT_DONE&&state!=SUNSTONE_ACCEPT_CANCELED){
        IPStackEvent_t wake={eNoEvent,NULL};(void)ip_publish(s,p->message.client,&wake);return;
    }
    struct sunstone_net_socket *parent=&s->sockets[a->listener],*child=&s->sockets[a->child];
    enum sunstone_net_result result=state==SUNSTONE_ACCEPT_CANCELED?
        (stopped!=SUNSTONE_NET_OK?stopped:(enum sunstone_net_result)a->result):
        a->result?SUNSTONE_NET_IO:SUNSTONE_NET_OK;
    if(stopped!=SUNSTONE_NET_OK)result=stopped;
    const struct freertos_sockaddr *peer=NULL;
    if(a->operation==SUNSTONE_NET_LISTEN){
        if(state!=SUNSTONE_ACCEPT_DONE||a->result){parent->listening=0;child->parent=0;}
        else if(result!=SUNSTONE_NET_OK)parent->uncertain=1;
    }else if(a->socket){
        child->socket=a->socket;child->tcp=child->bound=1;parent->accepted=1;
        if(result!=SUNSTONE_NET_OK)child->uncertain=1;
        p->message.request.handle=child->handle;p->slot=a->child;peer=&a->peer;
    }else{child->handle=0;child->client=0;}
    atomic_store_explicit(&a->state,SUNSTONE_ACCEPT_IDLE,memory_order_release);
    reply(s,p,result,a->result,NULL,0,peer);
}
static void operation(struct sunstone_net *s,struct sunstone_net_pending *p)
{
    if(!p->active)return;
    struct sunstone_net_request *r=&p->message.request;
    /* An IP-task handoff must finish before cancellation, link/address loss,
     * timeout or CLOSE can abandon its listener or accepted child identity. */
    if((r->operation==SUNSTONE_NET_LISTEN||r->operation==SUNSTONE_NET_ACCEPT)&&p->started==3){accept_collect(s,p);return;}
    if(atomic_load(&s->cancel[p->message.client])==p->message.ticket){
        if(p->started&&p->slot<SUNSTONE_NET_SOCKETS&&r->operation!=SUNSTONE_NET_RECEIVE&&r->operation!=SUNSTONE_NET_SEND)
            s->sockets[p->slot].uncertain=1;
        reply(s,p,SUNSTONE_NET_CANCELED,0,NULL,0,NULL);return;
    }
    if(request_expired(s,&p->message)){
        if(p->started&&p->slot<SUNSTONE_NET_SOCKETS&&r->operation!=SUNSTONE_NET_RECEIVE&&r->operation!=SUNSTONE_NET_SEND)
            s->sockets[p->slot].uncertain=1;
        reply(s,p,SUNSTONE_NET_TIMEOUT,0,NULL,0,NULL);return;
    }
    if(r->operation==SUNSTONE_NET_EVENT){
        struct sunstone_net_reply result={.ticket=p->message.ticket,.result=SUNSTONE_NET_OK};
        if(s->network.receive&&aic8800_dispatch_take_event(s->network.receive,&result.event))publish_reply(s,p,&result);
        else if(atomic_load(&s->failed)||atomic_load(&s->network.failed))reply(s,p,SUNSTONE_NET_LINK_LOST,0,NULL,0,NULL);
        return;
    }
    if(r->operation!=SUNSTONE_NET_CLOSE&&!aic8800_network_ready(&s->network)){
        if(atomic_load(&s->failed)||atomic_load(&s->network.failed)){reply(s,p,SUNSTONE_NET_LINK_LOST,0,NULL,0,NULL);return;}
        return;
    }
    if(r->operation==SUNSTONE_NET_ADDRESS){
        if(!aic8800_network_address(&s->network,NULL)){
            if(atomic_load(&s->network.address_failed))reply(s,p,SUNSTONE_NET_ADDRESS_LOST,0,NULL,0,NULL);
            return;
        }
        struct sunstone_net_reply result={.ticket=p->message.ticket,.result=SUNSTONE_NET_OK,.bytes=16};
        uint32_t values[4];if(!aic8800_network_status(&s->network,values))return;
        memcpy(result.address,values,4);memcpy(result.payload,values,sizeof(values));publish_reply(s,p,&result);return;
    }
    if(r->operation!=SUNSTONE_NET_CLOSE&&!aic8800_network_address(&s->network,NULL)){
        if(atomic_load(&s->network.address_failed))reply(s,p,SUNSTONE_NET_ADDRESS_LOST,0,NULL,0,NULL);
        return;
    }
    if(r->operation==SUNSTONE_NET_RESOLVE){
        struct sunstone_net_dns *q=&s->dns[p->message.client];unsigned state=atomic_load(&q->state);
        if(!p->started){
            if(!atomic_load(&s->network.dns_value)){reply(s,p,SUNSTONE_NET_IO,0,NULL,0,NULL);return;}
            if(state==SUNSTONE_DNS_CANCELED){atomic_store(&q->state,SUNSTONE_DNS_IDLE);state=SUNSTONE_DNS_IDLE;}
            if(state!=SUNSTONE_DNS_IDLE){reply(s,p,SUNSTONE_NET_BUSY,0,NULL,0,NULL);return;}
            memcpy(q->name,r->payload,r->bytes);q->name[r->bytes]=0;q->ticket=p->message.ticket;
            q->submitted=p->message.submitted;q->timeout=r->timeout;q->deadline_us=p->message.deadline_us;q->address=0;
            q->attempts=0;atomic_store(&q->state,SUNSTONE_DNS_START);p->started=1;
        }else if(state==SUNSTONE_DNS_DONE){
            unsigned expected=SUNSTONE_DNS_DONE;
            if(!atomic_compare_exchange_strong(&q->state,&expected,SUNSTONE_DNS_IDLE))return;
            uint32_t ip=q->address;
            /* DONE is published only after the IP task's final access. */
            struct sunstone_net_reply result={.ticket=p->message.ticket,.result=ip?SUNSTONE_NET_OK:SUNSTONE_NET_IO};
            memcpy(result.address,&ip,4);publish_reply(s,p,&result);return;
        }
        IPStackEvent_t wake={eNoEvent,NULL};(void)ip_publish(s,p->message.client,&wake);return;
    }
    if(!p->started){
        p->slot=SUNSTONE_NET_SOCKETS;
        if(r->operation==SUNSTONE_NET_OPEN_TCP||r->operation==SUNSTONE_NET_OPEN_UDP){
            if(xIPIsNetworkTaskReady()==pdFALSE)return;
            for(unsigned i=0;i<SUNSTONE_NET_SOCKETS;++i)if(!s->sockets[i].socket&&!s->sockets[i].parent){p->slot=i;break;}
            if(p->slot==SUNSTONE_NET_SOCKETS){reply(s,p,SUNSTONE_NET_BUSY,0,NULL,0,NULL);return;}
            if(s->next_handle==UINT64_MAX){reply(s,p,SUNSTONE_NET_INVALID,0,NULL,0,NULL);return;}
            struct sunstone_net_socket *record=&s->sockets[p->slot];
            record->socket=FreeRTOS_socket(FREERTOS_AF_INET,r->operation==SUNSTONE_NET_OPEN_TCP?FREERTOS_SOCK_STREAM:FREERTOS_SOCK_DGRAM,0);
            if(record->socket==FREERTOS_INVALID_SOCKET){record->socket=NULL;reply(s,p,SUNSTONE_NET_BUSY,0,NULL,0,NULL);return;}
            atomic_store(&record->disposal_address,(uintptr_t)record->socket);
            if(!socket_events(record->socket)){record->uncertain=1;reply(s,p,SUNSTONE_NET_IO,-1,NULL,0,NULL);return;}
            record->client=p->message.client;record->tcp=r->operation==SUNSTONE_NET_OPEN_TCP;record->handle=++s->next_handle;
            r->handle=record->handle;p->started=1;
            /* Socket defaults have zero send/receive waits in the private profile. */
            if(!bind_start(s,p->message.client,record,(const uint8_t *)&(uint32_t){atomic_load(&s->network.address_value)},r->port))return;
            p->started=2;return;
        }
        for(unsigned i=0;i<SUNSTONE_NET_SOCKETS;++i)if(s->sockets[i].socket&&s->sockets[i].handle==r->handle&&
            s->sockets[i].client==p->message.client){p->slot=i;break;}
        if(p->slot==SUNSTONE_NET_SOCKETS){reply(s,p,SUNSTONE_NET_INVALID,0,NULL,0,NULL);return;}
        if(r->operation!=SUNSTONE_NET_CLOSE&&(s->sockets[p->slot].uncertain||s->sockets[p->slot].closing)){reply(s,p,SUNSTONE_NET_BUSY,0,NULL,0,NULL);return;}
        p->started=s->sockets[p->slot].closing?2:1;
    }
    struct sunstone_net_socket *record=&s->sockets[p->slot];
    if(record->listening&&r->operation!=SUNSTONE_NET_LISTEN&&r->operation!=SUNSTONE_NET_ACCEPT&&r->operation!=SUNSTONE_NET_CLOSE){reply(s,p,SUNSTONE_NET_INVALID,0,NULL,0,NULL);return;}
    if(r->operation==SUNSTONE_NET_OPEN_TCP||r->operation==SUNSTONE_NET_OPEN_UDP){
        if(p->started==1){if(bind_start(s,p->message.client,record,(const uint8_t *)&(uint32_t){atomic_load(&s->network.address_value)},r->port))p->started=2;return;}
        FreeRTOS_Socket_t *socket=record->socket;
        if(!atomic_load_explicit(&record->bound_event,memory_order_acquire)&&!(xEventGroupGetBits(socket->xEventGroup)&eSOCKET_BOUND))return;
        if(listLIST_ITEM_CONTAINER(&socket->xBoundSocketListItem)==NULL){record->uncertain=1;reply(s,p,SUNSTONE_NET_IO,0,NULL,0,NULL);return;}
        record->bound=1;reply(s,p,SUNSTONE_NET_OK,0,NULL,0,NULL);return;
    }
    int result=0;struct freertos_sockaddr peer=address(r->address,r->port);
    switch(r->operation){
    case SUNSTONE_NET_LISTEN:
    case SUNSTONE_NET_ACCEPT:{
        if(!record->tcp||!record->bound){reply(s,p,SUNSTONE_NET_INVALID,0,NULL,0,NULL);return;}
        unsigned child=SUNSTONE_NET_SOCKETS;
        if(r->operation==SUNSTONE_NET_LISTEN){
            for(unsigned i=0;i<SUNSTONE_NET_SOCKETS;++i)if(s->sockets[i].listening){reply(s,p,SUNSTONE_NET_BUSY,0,NULL,0,NULL);return;}
            for(unsigned i=0;i<SUNSTONE_NET_SOCKETS;++i)if(!s->sockets[i].socket&&!s->sockets[i].parent){child=i;break;}
            if(child==SUNSTONE_NET_SOCKETS){reply(s,p,SUNSTONE_NET_BUSY,0,NULL,0,NULL);return;}
            record->listening=1;s->sockets[child].parent=p->slot+1;
        }else{
            if(!record->listening||record->accepted||s->next_handle==UINT64_MAX){reply(s,p,SUNSTONE_NET_INVALID,0,NULL,0,NULL);return;}
            for(unsigned i=0;i<SUNSTONE_NET_SOCKETS;++i)if(s->sockets[i].parent==p->slot+1){child=i;break;}
            if(child==SUNSTONE_NET_SOCKETS||s->sockets[child].socket){reply(s,p,SUNSTONE_NET_BUSY,0,NULL,0,NULL);return;}
            s->sockets[child].handle=++s->next_handle;s->sockets[child].client=p->message.client;
        }
        struct sunstone_net_accept *a=&s->accept[p->message.client];
        configASSERT(atomic_load(&a->state)==SUNSTONE_ACCEPT_IDLE);
        a->operation=r->operation;a->listener=p->slot;a->child=child;
        a->submitted=p->message.submitted;a->timeout=r->timeout;a->deadline_us=p->message.deadline_us;a->socket=NULL;a->result=0;
        memset(&a->peer,0,sizeof(a->peer));
        atomic_store_explicit(&a->state,SUNSTONE_ACCEPT_START,memory_order_release);p->started=3;
        IPStackEvent_t wake={eNoEvent,NULL};(void)ip_publish(s,p->message.client,&wake);return;
    }
    case SUNSTONE_NET_CONNECT:
        if(!record->tcp){reply(s,p,SUNSTONE_NET_INVALID,0,NULL,0,NULL);return;}
        if(p->started==1){result=FreeRTOS_connect(record->socket,&peer,sizeof(peer));p->started=2;
            if(result&&result!=-pdFREERTOS_ERRNO_EWOULDBLOCK){record->uncertain=1;reply(s,p,SUNSTONE_NET_IO,result,NULL,0,NULL);return;}}
        result=FreeRTOS_issocketconnected(record->socket);if(!result)return;
        reply(s,p,result>0?SUNSTONE_NET_OK:SUNSTONE_NET_IO,result,NULL,0,NULL);return;
    case SUNSTONE_NET_SEND:
        result=record->tcp?FreeRTOS_send(record->socket,r->payload,r->bytes,0):FreeRTOS_sendto(record->socket,r->payload,r->bytes,0,&peer,sizeof(peer));
        radio_timeline_log(s->network.timeline,RADIO_TL_NET_SEND,result>0?0u:!result||result==-pdFREERTOS_ERRNO_EWOULDBLOCK?1u:
            record->tcp&&result==-pdFREERTOS_ERRNO_ENOSPC?2u:3u,result>0?(unsigned)result/4u:0u);
        /* A connected TCP socket whose send stream is full returns -ENOSPC without a send wait (FreeRTOS_send,
         * FreeRTOS_Sockets.c); the request waits, as for EWOULDBLOCK, until an acknowledgement frees the stream and the
         * socket's wake callback runs the service again, or until its bound. */
        if(!result||result==-pdFREERTOS_ERRNO_EWOULDBLOCK||(record->tcp&&result==-pdFREERTOS_ERRNO_ENOSPC))return;
        reply(s,p,result>0?SUNSTONE_NET_OK:SUNSTONE_NET_IO,result,NULL,0,NULL);return;
    case SUNSTONE_NET_RECEIVE:{
        uint8_t bytes[SUNSTONE_NET_BYTES];socklen_t peer_bytes=sizeof(peer);
        result=record->tcp?FreeRTOS_recv(record->socket,bytes,r->bytes,0):FreeRTOS_recvfrom(record->socket,bytes,r->bytes,0,&peer,&peer_bytes);
        if(!result||result==-pdFREERTOS_ERRNO_EWOULDBLOCK)return;
        reply(s,p,result>0?SUNSTONE_NET_OK:SUNSTONE_NET_IO,result,bytes,result>0?(unsigned)result:0,record->tcp?NULL:&peer);return;}
    case SUNSTONE_NET_CLOSE:
        if(p->started==1){IPStackEvent_t event={eSocketCloseEvent,record->socket};
            if(!ip_publish(s,p->message.client,&event))return;
            record->closing=1;p->started=2;return;}
        if(!atomic_load(&record->disposed))return;
        if(record->listening)for(unsigned i=0;i<SUNSTONE_NET_SOCKETS;++i)
            if(s->sockets[i].parent==p->slot+1)s->sockets[i].parent=0;
        record->socket=NULL;record->handle=0;record->client=0;
        record->tcp=record->bound=record->closing=record->uncertain=0;
        record->listening=record->accepted=0;
        atomic_store(&record->disposal_address,0);atomic_store(&record->disposed,0);
        atomic_store(&record->bound_event,0);
        reply(s,p,SUNSTONE_NET_OK,0,NULL,0,NULL);return;
    default:reply(s,p,SUNSTONE_NET_INVALID,0,NULL,0,NULL);return;
    }
}
static void service_step(struct sunstone_net *s)
{
    A733_PROFILE_BEGIN(began);
    if(atomic_load(&s->failed))aic8800_network_fault(&s->network);
    aic8800_network_poll(&s->network);
    A733_PROFILE_BEGIN(requests);
    /* Clean link loss closes new submissions until sunstone_net_resume. */
    if(aic8800_network_lost(&s->network))atomic_store(&s->offline,1);
    struct sunstone_net_message message;
    /* An empty queue is seen from its count alone, without the receive's cross-core lock; a client wakes the
     * service after queueing (sunstone_net_submit), and the wait looks again (worker_wait). */
    if(uxQueueMessagesWaitingFromISR(s->requests)&&xQueueReceive(s->requests,&message,0)==pdPASS){
        radio_timeline_log(s->network.timeline,RADIO_TL_NET_TAKE,message.request.operation,message.request.bytes/4u);
        struct sunstone_net_pending *p=&s->pending[message.client];configASSERT(!p->active);
        *p=(struct sunstone_net_pending){.message=message,.active=1,.slot=SUNSTONE_NET_SOCKETS};
        /* Capacity is a publication too. The registered client handle exists
         * before a failed nonblocking submit, so a raced dequeue is retained. */
        for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i)client_ready(s,i);
    }
    for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i)operation(s,&s->pending[i]);
    A733_PROFILE_END(A733_PROFILE_REQUESTS,requests);A733_PROFILE_END(A733_PROFILE_SERVICE,began);
}
static int worker_wait(struct sunstone_net *s)
{
    const int ready=s->config.events.work_pending(s->config.events.context);
    if(ready<0)return 0;
    if(ready){s->wake_cause=1;return 1;}
    if(uxQueueMessagesWaiting(s->requests)){s->wake_cause=2;return 1;}
    uint64_t until=s->config.events.deadline_us(s->config.events.context);
    const uint64_t now=net_now_us(s);
    /* A valid timer can mature between service_step and this snapshot. Give
     * that deadline one service pass; unchanged expiry cannot busy-loop. */
    if(until&&until<=now){
        if(s->transport_due_us==until)return 0;
        s->transport_due_us=until;s->wake_cause=3;return 1;
    }
    s->transport_due_us=0;
    for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i){
        struct sunstone_net_pending *p=&s->pending[i];
        if(!p->active||p->deadline_seen)continue;
        const uint64_t end=p->message.deadline_us;
        /* An expired ACCEPT may still await the IP task's disposal fence.
         * Classify expiry once, then wait for that fence's publication. */
        if(now>=end){p->deadline_seen=1;s->wake_cause=4;return 1;}
        if(!until||end<until)until=end;
    }
    if(!until){(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);s->wake_cause=5;return 1;}
    const int waited=sunstone_deadline_wait_until(until);
    s->wake_cause=waited==SUNSTONE_DEADLINE_EXPIRED?7:6;
    return waited!=SUNSTONE_DEADLINE_ERROR;
}
static void worker(void *context)
{
    struct sunstone_net *s=context;
    const int events=s->config.events.bind!=NULL;
    if(events&&(!sunstone_deadline_register()||s->config.events.bind(s->config.events.context,s->worker)!=1)){
        atomic_store(&s->failed,1);for(;;)vTaskSuspend(NULL);
    }
    s->event_bound=(uint8_t)events;
    while(!atomic_load(&s->activation))(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    if(!aic8800_network_activate(&s->network,&s->config.network))atomic_store(&s->failed,1);
    for(;;){
        service_step(s);
        if(events){if(!worker_wait(s)){atomic_store(&s->failed,1);aic8800_network_fault(&s->network);for(;;)vTaskSuspend(NULL);}}
        else vTaskDelay(1); /* The unqualified polling reference lacks an IRQ provider. */
    }
}
static int initialize(struct sunstone_net *s,const struct sunstone_net_config *c,unsigned owned)
{
    if(!s||!c||service||s->initialized||!independent(s,c,sizeof(*c))||!c->bootstrap||
        !aic8800_network_storage_valid(s,sizeof(*s),&c->network)||
        (!!c->events.bind!=!!c->events.deadline_us)||(!!c->events.bind!=!!c->events.work_pending)||
        (c->events.bind&&(!sunstone_deadline_register||!sunstone_deadline_wait_until||!sunstone_deadline_now_us))||
        (owned ? (xTaskGetSchedulerState()!=taskSCHEDULER_RUNNING || xTaskGetCurrentTaskHandle()!=c->bootstrap) :
         xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED))return 0;
    for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i)if(c->clients[i])for(unsigned j=0;j<i;++j)if(c->clients[j]==c->clients[i])return 0;
    memset(s,0,sizeof(*s));s->initialized=1;s->owned_poll=(uint8_t)owned;s->config=*c;service=s;
    s->requests=xQueueCreateStatic(SUNSTONE_NET_CLIENTS,sizeof(struct sunstone_net_message),s->request_storage,&s->request_queue);
    for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i){s->clients[i].task=c->clients[i];s->clients[i].reply_queue=xQueueCreateStatic(1,sizeof(struct sunstone_net_reply),s->clients[i].storage,&s->clients[i].queue);}
    s->worker=owned ? c->bootstrap : xTaskCreateStatic(worker,"network",SUNSTONE_NET_STACK_WORDS,s,4,s->stack,&s->task);
    return s->requests&&s->worker;
}
int sunstone_net_init(struct sunstone_net *s,const struct sunstone_net_config *c)
{return initialize(s,c,0);}
int sunstone_net_init_owned(struct sunstone_net *s,const struct sunstone_net_config *c)
{return initialize(s,c,1);}
int sunstone_net_poll_owned(struct sunstone_net *s)
{
    if(!s || !s->initialized || !s->owned_poll || !atomic_load(&s->activation) ||
        xTaskGetCurrentTaskHandle()!=s->worker)return 0;
    service_step(s);return 1;
}
int sunstone_net_wait_owned(struct sunstone_net *s)
{
    if(!s||!s->initialized||!s->owned_poll||!s->event_bound||
       !atomic_load(&s->activation)||xTaskGetCurrentTaskHandle()!=s->worker)return 0;
    return worker_wait(s);
}
int sunstone_net_activate(struct sunstone_net *s)
{
    if(!s||!s->initialized||xTaskGetCurrentTaskHandle()!=s->config.bootstrap||atomic_load(&s->activation))return 0;
    if(s->owned_poll && !aic8800_network_activate(&s->network,&s->config.network)){
        atomic_store(&s->failed,1);aic8800_network_fault(&s->network);
        atomic_store(&s->activation,1);return 0;
    }
    if(s->owned_poll&&s->config.events.bind&&(!sunstone_deadline_register()||
        s->config.events.bind(s->config.events.context,s->worker)!=1)){
        atomic_store(&s->failed,1);aic8800_network_fault(&s->network);atomic_store(&s->activation,1);return 0;
    }
    if(s->owned_poll)s->event_bound=s->config.events.bind!=NULL;
    atomic_store(&s->activation,1);xTaskNotifyGive(s->worker);return 1;
}
int sunstone_net_submit(struct sunstone_net *s,const struct sunstone_net_request *r,uint64_t *ticket)
{
    if(!s||!s->initialized||!independent(s,r,sizeof(*r))||!independent(s,ticket,sizeof(*ticket))||
        !r->timeout||r->timeout>(TickType_t)(portMAX_DELAY/2)||r->operation>SUNSTONE_NET_ACCEPT||r->bytes>SUNSTONE_NET_BYTES||
        ((r->operation==SUNSTONE_NET_SEND||r->operation==SUNSTONE_NET_RECEIVE)&&!r->bytes))return 0;
    if((r->operation==SUNSTONE_NET_LISTEN||r->operation==SUNSTONE_NET_ACCEPT)&&
       (!r->handle||r->bytes||r->port||r->address[0]||r->address[1]||r->address[2]||r->address[3]))return 0;
    if(r->operation==SUNSTONE_NET_RESOLVE){
        if(!r->bytes||r->bytes>=SUNSTONE_NET_NAME_BYTES||r->handle||r->port)return 0;
        unsigned label=0;
        for(unsigned j=0;j<r->bytes;++j){unsigned ch=r->payload[j];
            if(ch=='.'){if(!label)return 0;label=0;continue;}
            if(!((ch>='a'&&ch<='z')||(ch>='A'&&ch<='Z')||(ch>='0'&&ch<='9')||ch=='-')||++label>63)return 0;}
        if(!label)return 0;
    }
    int i=client(s);if(i<0)return 0;struct sunstone_net_client *c=&s->clients[i];
    if(!client_gate_enter(s,1u<<(unsigned)i))return 0;
    if(atomic_load(&s->offline)||c->pending||c->next_ticket==UINT64_MAX){client_gate_leave(s);return 0;}
    const uint64_t whole=(uint64_t)r->timeout/configTICK_RATE_HZ;
    const uint64_t fraction=((uint64_t)r->timeout%configTICK_RATE_HZ)*1000000u/configTICK_RATE_HZ;
    if(whole>(UINT64_MAX-fraction)/1000000u){client_gate_leave(s);return 0;}
    const uint64_t now=net_now_us(s),span=whole*1000000u+fraction;
    if(!span||now>UINT64_MAX-span){client_gate_leave(s);return 0;}
    struct sunstone_net_message m={.request=*r,.client=(unsigned)i,.ticket=++c->next_ticket,
        .submitted=xTaskGetTickCount(),.deadline_us=now+span};
    radio_timeline_log(s->network.timeline,RADIO_TL_NET_SUBMIT,r->operation,r->bytes/4u);
    if(xQueueSend(s->requests,&m,0)!=pdPASS){client_gate_leave(s);return 0;}
    c->pending=m.ticket;*ticket=m.ticket;client_gate_leave(s);sunstone_net_event();return 1;
}
int sunstone_net_receive(struct sunstone_net *s,struct sunstone_net_reply *reply,TickType_t wait)
{
    if(!s||!s->initialized||!independent(s,reply,sizeof(*reply))||wait>(TickType_t)(portMAX_DELAY/2))return 0;
    int i=client(s);if(i<0||!s->clients[i].pending)return 0;
    if(xQueueReceive(s->clients[i].reply_queue,reply,wait)!=pdPASS)return 0;
    if(reply->ticket!=s->clients[i].pending){atomic_store(&s->failed,1);return 0;}
    atomic_store_explicit(&s->clients[i].pending,0,memory_order_release);return 1;
}

int sunstone_net_cancel(struct sunstone_net *s,uint64_t ticket)
{
    if(!s||!s->initialized||!ticket)return 0;int i=client(s);
    if(i<0||s->clients[i].pending!=ticket)return 0;
    atomic_store(&s->cancel[i],ticket);sunstone_net_event();return 1;
}

int sunstone_net_tx_room(void){return aic8800_network_tx_room();}
void sunstone_net_ip_event(unsigned event,void *data)
{
    sunstone_net_ip_step();aic8800_network_ip_event(event,data);
    if(service)ip_capacity_event(service);
}
int sunstone_net_offline(struct sunstone_net *s)
{
    if(!s||!s->initialized||!s->owned_poll||xTaskGetCurrentTaskHandle()!=s->config.bootstrap||
       atomic_load(&s->failed)||atomic_load(&s->offline))return 0;
    if(!client_gate_enter(s,1u<<SUNSTONE_NET_CLIENTS))return 0;
    int ok=uxQueueMessagesWaiting(s->requests)==0;
    for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i)
        if(s->clients[i].pending||s->pending[i].active||uxQueueMessagesWaiting(s->clients[i].reply_queue)||
           atomic_load(&s->accept[i].state)!=SUNSTONE_ACCEPT_IDLE||
           (atomic_load(&s->dns[i].state)!=SUNSTONE_DNS_IDLE&&atomic_load(&s->dns[i].state)!=SUNSTONE_DNS_CANCELED))ok=0;
    for(unsigned i=0;i<SUNSTONE_NET_SOCKETS;++i)
        if(s->sockets[i].socket||s->sockets[i].handle||s->sockets[i].parent||atomic_load(&s->sockets[i].disposal_address))ok=0;
    if(ok){atomic_store(&s->offline,1);ok=aic8800_network_offline(&s->network);if(!ok)atomic_store(&s->offline,0);}
    client_gate_leave(s);return ok;
}
int sunstone_net_resume(struct sunstone_net *s)
{
    if(!s||!s->owned_poll||xTaskGetCurrentTaskHandle()!=s->config.bootstrap||
       !atomic_load(&s->offline)||!aic8800_network_address(&s->network,NULL))return 0;
    atomic_store_explicit(&s->offline,0,memory_order_release);
    for(unsigned i=0;i<SUNSTONE_NET_CLIENTS;++i)client_ready(s,i);
    return 1;
}
