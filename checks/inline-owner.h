/* Each service fixture dispatches calls in the caller. checks/device-owner.c
 * exercises the queue. The fixture checks registration and records faults. */
static unsigned owner_starts,readied,faults,fault_step;
static uint64_t last_extra;

int os_owner_start(struct os_owner *o)
{
    if(!o||!o->task||faults)return 0;
    ++owner_starts;
    return 1;
}
int os_owner_call_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra)
{
    last_extra=extra;
    return os_owner_call(o,op,arg);
}
int os_owner_open_for(struct os_owner *o,unsigned op,void *arg,uint64_t extra)
{
    if(!os_owner_start(o))return -1;
    const int r=os_owner_call_for(o,op,arg,extra);
    if(r==1)readied=1;
    return r;
}
int os_owner_open(struct os_owner *o,unsigned op,void *arg){return os_owner_open_for(o,op,arg,0);}

void os_owner_begin(struct os_owner *o){(void)o;}
struct os_owner_call *os_owner_next(struct os_owner *o){(void)o;abort();}
unsigned os_owner_call_op(const struct os_owner_call *c){(void)c;abort();}
void *os_owner_call_arg(const struct os_owner_call *c){(void)c;abort();}
void os_owner_finish(struct os_owner_call *c,int result){(void)c;(void)result;abort();}
void os_owner_closed(struct os_owner *o,int result){(void)o;(void)result;abort();}
