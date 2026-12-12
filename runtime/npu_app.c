#include "sunstone_app.h"
#include "sunstone_stack_callbacks.h"
#include "sunstone_npu_service.h"
#include <stdatomic.h>
#include <string.h>
/* A single admitted application owns this mailbox. The request buffers remain
 * application-owned but unavailable to it until completion. CLOSED takes requests as IDLE does: the owner starts the
 * NPU again for the next one (ss_npu_close). RETIRED, from CLOSED at ss_finish, takes none. */
enum { UNBOUND, IDLE, RUN, CLOSE, DONE, FAILED, CLOSED, RETIRED };
static int open_state(unsigned state){return state==IDLE||state==CLOSED;}
#define REGISTER_OPERATION 7u /* box.operation of a graph registration, which uses the RUN state */
#define INFO_OPERATION 8u     /* box.operation of a description the owner reads from its own plan, also in the RUN state */
static struct {
    atomic_uint state;
    struct ss_npu_backend backend;
    void (*notify)(void *);
    void *event_context;
    unsigned model,operation;
    const void *input;
    void *output;
    size_t input_bytes,output_bytes;
    uint64_t timeout;
    int result;
    struct ss_npu_fault_info fault;
    int fault_valid;
    void (*describe_fault)(struct ss_npu_fault_info *);
    int (*register_graph)(const void *,size_t,unsigned *);
    int (*register_refusal)(void);
    int refusal;
    unsigned registered; /* graphs added at run time; their models are checked by the OS, not here */
    /* The request was made while CLOSED and needs no open NPU (a registration or a description): it completes CLOSED. A run
     * reopens the NPU and completes IDLE. */
    unsigned keep_closed;
} box;
static unsigned after(void){return box.keep_closed?CLOSED:IDLE;}
static void notify_owner(void)
{if(box.notify)SS_STACK_CALL(npu_mailbox.notify, box.notify)(box.event_context);}
#ifndef SS_NPU_BEFORE_TRANSITION
#define SS_NPU_BEFORE_TRANSITION() ((void)0)
#endif
static int transition(unsigned expected,unsigned desired)
{
    SS_NPU_BEFORE_TRANSITION();
    return atomic_compare_exchange_strong_explicit(&box.state,&expected,desired,
        memory_order_acq_rel,memory_order_acquire);
}
/* A name holds its terminating zero. Written out rather than with memchr, which the OS runtime's string.h does not declare. */
static int terminated(const char *name,size_t bytes)
{for(size_t i=0;i<bytes;++i)if(!name[i])return 1;return 0;}
int ss_npu_service_bind(const struct ss_npu_backend *backend)
{
    if(!backend||!backend->run||!backend->close||atomic_load(&box.state)!=UNBOUND)return 0;
    /* Linked models are optional (the OS image links none); a backend without them describes every model through info. */
    if(backend->count&&!backend->models&&!backend->info)return 0;
    if(!backend->count&&!backend->info&&!box.register_graph)return 0;
    for(unsigned i=0;backend->models&&i<backend->count;++i) {
        const struct ss_npu_model *m=&backend->models[i];
        if(!m->name[0]||!terminated(m->name,sizeof(m->name))||!m->inputs||!m->outputs||
           !m->input_bytes||m->input_bytes>SS_NPU_MAX_TENSOR_BYTES||
           !m->output_bytes||m->output_bytes>SS_NPU_MAX_TENSOR_BYTES)return 0;
        for(unsigned j=0;j<i;++j)if(!strcmp(m->name,backend->models[j].name))return 0;
    }
    box.backend=*backend;atomic_store_explicit(&box.state,IDLE,memory_order_release);return 1;
}
unsigned ss_npu_model_count(void)
{
    unsigned state=atomic_load_explicit(&box.state,memory_order_acquire);
    return state==UNBOUND||state==FAILED||state==RETIRED?0:box.backend.count+box.registered;
}
int ss_npu_model_info(unsigned index,struct ss_npu_model *model)
{
    if(!model||index>=ss_npu_model_count())return -1;
    if(index<box.backend.count&&box.backend.models){*model=box.backend.models[index];return 1;}
    if(!box.backend.info)return -1;
    /* Every other model is described by the owner from its own plan, which is in memory the caller cannot read (the OS keeps
     * it EL1-private): the request goes through the mailbox, as a registration does, and the owner's step answers it. */
    unsigned state=atomic_load_explicit(&box.state,memory_order_acquire);
    if(open_state(state)){
        box.model=index;box.output=model;box.output_bytes=sizeof(*model);box.operation=INFO_OPERATION;
        box.keep_closed=state==CLOSED;
        if(!transition(state,RUN))return -1;
        notify_owner();return 0;
    }
    if(box.operation!=INFO_OPERATION||box.model!=index||box.output!=model||(state!=RUN&&state!=DONE))return -1;
    if(state!=DONE)return 0;
    int result=box.result;return transition(DONE,after())&&result==1?1:-1;
}
int ss_npu_model_find(const char *name,unsigned *index)
{
    if(!name||!index)return 0;
    unsigned count=ss_npu_model_count();
    for(unsigned i=0;box.backend.models&&i<count&&i<box.backend.count;++i)if(!strcmp(name,box.backend.models[i].name)){*index=i;return 1;}
    return 0;
}
int ss_npu_service_bind_fault(void (*describe)(struct ss_npu_fault_info *))
{
    if(!describe||box.describe_fault||atomic_load(&box.state)!=UNBOUND)return 0;
    box.describe_fault=describe;return 1;
}
int ss_npu_service_bind_event(void (*notify)(void *),void *context)
{
    if(!notify||box.notify||atomic_load(&box.state)!=UNBOUND)return 0;
    box.notify=notify;box.event_context=context;return 1;
}
void ss_npu_service_fail(void)
{
    if(atomic_exchange_explicit(&box.state,FAILED,memory_order_release)!=FAILED)
        notify_owner();
}
int ss_npu_run(unsigned model,const void *input,size_t input_bytes,
               void *output,size_t output_bytes,uint64_t timeout_us)
{
    unsigned state=atomic_load_explicit(&box.state,memory_order_acquire);
    if(state==UNBOUND||state==FAILED||state==RETIRED)return -1;
    if(!input||!output||!input_bytes||!output_bytes||input_bytes>SS_NPU_MAX_TENSOR_BYTES||
       output_bytes>SS_NPU_MAX_TENSOR_BYTES||!timeout_us)return -1;
    if(open_state(state)) {
        /* A graph registered at run time has no entry here: the OS compares its tensor sizes with the request. */
        /* A model the OS holds that this mailbox did not register (the backend's own decoded plan) is still a model: the owner,
         * which alone reads that plan, refuses an unknown index when it serves the request. */
        if(model>=box.backend.count+box.registered&&!box.backend.info)return -2;
        if(model<box.backend.count&&box.backend.models&&(input_bytes!=box.backend.models[model].input_bytes||
           output_bytes!=box.backend.models[model].output_bytes))return -2;
        box.model=model;box.input=input;box.input_bytes=input_bytes;
        box.output=output;box.output_bytes=output_bytes;box.timeout=timeout_us;box.operation=RUN;
        box.keep_closed=0;
        if(!transition(state,RUN))return -1;
        notify_owner();return 0;
    }
    if(box.operation!=RUN||box.model!=model||box.input!=input||box.input_bytes!=input_bytes||
       box.output!=output||box.output_bytes!=output_bytes||box.timeout!=timeout_us)return -1;
    if(state!=DONE)return 0;
    int result=box.result;return transition(DONE,after())?result:-1;
}
int ss_npu_last_fault(struct ss_npu_fault_info *out)
{
    unsigned state=atomic_load_explicit(&box.state,memory_order_acquire);
    if(!out||state!=IDLE||!box.fault_valid)return 0;
    *out=box.fault;box.fault_valid=0;return 1;
}
int ss_npu_service_bind_register(int (*function)(const void *,size_t,unsigned *))
{
    if(!function||box.register_graph||atomic_load(&box.state)!=UNBOUND)return 0;
    box.register_graph=function;return 1;
}
int ss_npu_service_bind_register_refusal(int (*reason)(void))
{
    if(!reason||box.register_refusal||atomic_load(&box.state)!=UNBOUND)return 0;
    box.register_refusal=reason;return 1;
}
int ss_npu_register_refusal(void){return box.refusal;}
int ss_npu_register_graph(const void *graph,size_t bytes,unsigned *index)
{
    unsigned state=atomic_load_explicit(&box.state,memory_order_acquire);
    if(state==UNBOUND||state==FAILED||state==RETIRED||!box.register_graph)return -1;
    if(open_state(state)){
        if(!graph||!bytes||!index)return -1;
        box.input=graph;box.input_bytes=bytes;box.output=index;box.output_bytes=sizeof(*index);box.operation=REGISTER_OPERATION;
        box.keep_closed=state==CLOSED;
        if(!transition(state,RUN))return -1;
        notify_owner();return 0;
    }
    if(box.operation!=REGISTER_OPERATION||box.input!=graph||box.input_bytes!=bytes||box.output!=index)return -1;
    if(state!=DONE)return 0;
    int result=box.result;return transition(DONE,after())?result:-1;
}
int ss_npu_close(void)
{
    unsigned state=atomic_load_explicit(&box.state,memory_order_acquire);
    if(state==CLOSED||state==RETIRED)return 1;
    if(state==UNBOUND||state==FAILED)return -1;
    if(state==IDLE){
        box.operation=CLOSE;if(!transition(IDLE,CLOSE))return -1;
        notify_owner();return 0;
    }
    if(box.operation!=CLOSE)return -1;
    if(state!=DONE)return 0;
    int result=box.result;
    return transition(DONE,result==1?CLOSED:FAILED)?result:-1;
}
int ss_npu_service_retire(void)
{
    if(!transition(CLOSED,RETIRED))return atomic_load_explicit(&box.state,memory_order_acquire)==RETIRED;
    notify_owner();return 1;
}
int ss_npu_service_retired(void)
{return atomic_load_explicit(&box.state,memory_order_acquire)==RETIRED;}
int ss_npu_service_step(void)
{
    unsigned state=atomic_load_explicit(&box.state,memory_order_acquire);
    if(state==FAILED)return -1;
    if(state!=RUN&&state!=CLOSE)return 0;
    int result;
    if(state==RUN&&box.operation==REGISTER_OPERATION){
        unsigned index=0;
        result=SS_STACK_CALL(npu_mailbox.register_graph, box.register_graph)(box.input,box.input_bytes,&index);
        box.refusal=result==1||!box.register_refusal?0:SS_STACK_CALL(npu_mailbox.register_refusal, box.register_refusal)();
        if(result==1){*(unsigned *)box.output=index;++box.registered;}
    } else if(state==RUN&&box.operation==INFO_OPERATION){
        memset(box.output,0,sizeof(struct ss_npu_model));
        result=SS_STACK_CALL(npu_mailbox.info, box.backend.info)(box.model,box.output)?1:0;
    } else result=state==RUN?SS_STACK_CALL(npu_mailbox.run, box.backend.run)(box.model,box.input,box.input_bytes,
        box.output,box.output_bytes,box.timeout):SS_STACK_CALL(npu_mailbox.close, box.backend.close)();
    if(result<0){ss_npu_service_fail();return -1;}
    /* Public completion distinguishes a rejected operation from pending. */
    box.result=result==1?1:result==2?-3:-2;
    if(result==2){memset(&box.fault,0,sizeof(box.fault));if(box.describe_fault)SS_STACK_CALL(npu_mailbox.describe_fault, box.describe_fault)(&box.fault);box.fault_valid=1;}
    unsigned expected=state;
    if(!atomic_compare_exchange_strong_explicit(&box.state,&expected,DONE,memory_order_release,memory_order_relaxed))return -1;
    return 1;
}
