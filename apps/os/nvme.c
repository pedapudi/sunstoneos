/* NVMe service (include/sunstone_nvme.h): one namespace of an NVMe drive behind the PCIe port, on the port's owner task
 * (apps/os/pcie.c, apps/os/pcie.h).
 *
 * An open brings the port up from reset, checks that function 0 is an NVMe controller (class 01 08 02), places its BAR0
 * in the port's memory window and starts the controller as NVMe Base 2.0 section 3.5.1 lays out: disable and wait for
 * CSTS.RDY to clear, set the admin queues, enable and wait for CSTS.RDY, identify the controller and the namespace, and
 * create one I/O queue pair. Every completion queue interrupts (the admin queue always does; the I/O queue is created
 * with IEN), the drive's INTx reaches the owner through the port (os_pcie_intx), and each command waits for its
 * completion entry with os_owner_wait. Only the controller's ready and shutdown status have no interrupt; those waits
 * check at doubling intervals (os_pcie_settled) within the bounds the controller reports.
 *
 * Sizes come from the controller and from the owner:
 *  - The owner runs one call at a time and a call runs one command at a time, so a queue never holds more than one
 *    command. A queue of two entries is the smallest the specification allows (one slot always stays empty) and holds
 *    that command; CAP.MQES (zero-based) must allow two.
 *  - A command moves at most MDTS (in units of the 4 KiB minimum page, CAP.MPSMIN = 0) pages, and at most what PRP1 and
 *    one PRP list page address (1 + 512 pages), because the service does not chain lists (NVMe Base 2.0e 4.1.1). That
 *    second limit applies only to a controller whose MDTS is 0 (no limit) or above 9. The data of a command passes
 *    through one bounce buffer of that size, so a call longer than that runs as several commands.
 *  - The memory (queues, identify page, PRP list, bounce buffer) is non-cacheable from the OS allocator, below 4 GiB.
 *    The port has no IOMMU and no inbound translation, so the drive's addresses are the CPU's physical addresses.
 * The memory goes back to the allocator only after the drive is in reset (PERST#), when it can no longer write it. */
#include "device-owner.h"
#include "owner-memory.h"
#include "cpu-return.h"
#include "sunstone_nvme.h"
#include "sunstone_pcie.h"
#include "pcie.h"
#include <string.h>

#define PAGE 4096u
#define CLASS_NVME UINT32_C(0x010802)  /* mass storage, non-volatile memory, NVM Express */
#define PCI_MEMORY 0x0002u
#define PCI_MASTER 0x0004u
#define CAP 0x00u                       /* controller registers in BAR0 (NVMe Base 3.1) */
#define VS 0x08u
#define CC 0x14u
#define CSTS 0x1cu
#define AQA 0x24u
#define ASQ 0x28u
#define ACQ 0x30u
#define CC_EN 1u
#define CC_SHN_NORMAL (1u<<14)
#define CC_QUEUE_ENTRIES ((4u<<20)|(6u<<16))   /* IOCQES 16 bytes, IOSQES 64 bytes */
#define CSTS_RDY 1u
#define CSTS_SHST (3u<<2)
#define CSTS_SHST_DONE (2u<<2)
#define ENTRIES 2u
#define CRTO 0x68u                      /* NVMe Base 2.0e 3.1.4.21, mandatory from revision 2.0 */
/* The owner budgets one full 8-bit CAP.TO interval per transition. CAP.TO and CRTO.CRWMT count half seconds. */
#define READY_UNIT_US UINT64_C(500000)
#define READY_MAX_UNITS UINT8_MAX
#define LIST_PAGES (1u+PAGE/8u)         /* PRP1 and the 512 entries of one PRP list page */
/* Command bounds. The NVMe Base Specification 2.0e gives the host no command timeout: it bounds only the ready
 * transitions (CAP.TO, CRTO) and recommends the shutdown wait (3.6). The OCP
 * Datacenter NVMe SSD Specification v2.5 section 4.7 bounds a command at queue depth 1, which is how this service runs
 * every command: an admin command 10 s (CTO-1), an I/O command 8 s (CTO-3). A drive built to it completes within
 * these; a client drive that is not may legitimately take longer, and is then treated as hung. */
#define ADMIN_US 10000000u
#define IO_US 8000000u
/* Shutdown: "It is recommended that the host wait a minimum of the RTD3 Entry Latency ... if the value reported in
 * RTD3 Entry Latency is 0h, then the host should wait for a minimum of one second" (NVMe Base 2.0e 3.6). */
#define SHUTDOWN_UNREPORTED_US 1000000u
/* The control pages: admin SQ and CQ, I/O SQ and CQ, identify, PRP list. */
enum { P_ASQ, P_ACQ, P_IOSQ, P_IOCQ, P_IDENTIFY, P_LIST, P_COUNT };
enum nvme_fault { N_NONE, N_PORT, N_CLASS, N_BAR, N_CAP, N_MEMORY, N_DISABLE, N_ENABLE, N_INTX, N_IDENTIFY, N_NAMESPACE,
    N_FORMAT, N_QUEUES, N_COMMAND, N_TIMEOUT, N_SHUTDOWN, N_RELEASE, N_PCI_COMMAND, N_COMPLETION };

struct queue { volatile uint32_t *sq, *cq; uint16_t tail, head; uint32_t phase; };
static struct {
    struct ss_nvme_info info;
    uintptr_t bar;
    uint32_t stride, shutdown_us, lba_shift;
    uint8_t *control, *data;
    struct queue q[2];
    uint16_t cid;
    unsigned open, hung, retained;
} drive;

static void nvme_note(unsigned step,uint32_t detail){if(!drive.info.fault){drive.info.fault=step;drive.info.fault_detail=detail;}}
static uint32_t rd(unsigned r){return os_pcie_port_up()?os_owner_rd(drive.bar+r):UINT32_MAX;}
static int wr(unsigned r,uint32_t v)
{
    if(!os_pcie_port_up())return 0;
    os_owner_wr(drive.bar+r,v);
    return 1;
}
static uint32_t physical(const void *p){return (uint32_t)(uintptr_t)p;}
static uint8_t *page(unsigned i){return drive.control+(size_t)i*PAGE;}
static int doorbell(unsigned index,uint16_t value)
{
    if(wr(0x1000u+index*drive.stride,value))return 1;
    drive.hung=1;nvme_note(N_PORT,0);return 0;
}
static int settled(unsigned r,uint32_t mask,uint32_t value,uint64_t us)
{return os_pcie_settled(drive.bar+r,mask,value,os_owner_now_us()+us);}

static int completed(void *context)
{
    const struct queue *q=context;
    return (q->cq[q->head*4u+3u]>>16&1u)==q->phase;
}
/* Submit one command on queue pair y and wait for its completion: 1 success; 0 failed (its status kept in
 * info.status), timed out or returned an unrelated completion. */
static int run(unsigned y,uint32_t command[16])
{
    struct queue *q=&drive.q[y];
    command[0]|=(uint32_t)drive.cid<<16;
    for(unsigned i=0;i<16;++i)q->sq[q->tail*16u+i]=command[i];
    q->tail=(uint16_t)((q->tail+1u)%ENTRIES);
    if(!doorbell(2u*y,q->tail))return 0;            /* the write's leading DSB orders the entry before the doorbell */
    if(!os_owner_wait(completed,q,os_owner_now_us()+(y?IO_US:ADMIN_US))){
        drive.hung=1;nvme_note(N_TIMEOUT,command[0]&0xffu);return 0;}
    /* The entry, then the data it completes. The drive writes both from the outer shareable domain, which an acquire fence
     * (DMB ISHLD) does not cover. */
#ifdef __aarch64__
    __asm__ volatile("dmb oshld" ::: "memory");
#endif
    const uint32_t dw3=q->cq[q->head*4u+3u];
    /* A completion for another submission queue or command leaves our DMA outstanding.
     * Stop as on timeout before reusing either the queue or the data buffer. */
    const uint32_t sqid=q->cq[q->head*4u+2u]>>16,cid=dw3&0xffffu;
    if(sqid!=y||cid!=drive.cid){
        drive.hung=1;nvme_note(N_COMPLETION,sqid<<16|cid);return 0;}
    ++drive.cid;
    q->head=(uint16_t)((q->head+1u)%ENTRIES);
    if(!q->head)q->phase^=1u;
    if(!doorbell(2u*y+1u,q->head))return 0;
    const uint32_t status=dw3>>17;
    if(status){drive.info.status=status;return 0;}
    return 1;
}
static int admin(uint8_t opcode,uint32_t nsid,const void *prp1,uint32_t cdw10,uint32_t cdw11)
{
    uint32_t c[16]={opcode,nsid};
    c[6]=prp1?physical(prp1):0;c[10]=cdw10;c[11]=cdw11;
    return run(0,c);
}

/* Shut the controller down if it runs, stop its bus mastering and interrupt, put the port in reset and then give the
 * memory back. 1 stopped. */
int os_nvme_stop(void)
{
    if(drive.retained)return 0;
    if(!drive.bar&&!drive.control&&!drive.data&&!drive.open)return 1;
    int ok=1;
    if(drive.open&&!drive.hung){
        /* Delete the I/O submission queue, then its completion queue (NVMe Base 3.5.3). */
        if(!admin(0x00,0,NULL,1,0)||!admin(0x04,0,NULL,1,0))ok=0;
    }
    const uint32_t status=drive.bar?rd(CSTS):0;
    if(status!=UINT32_MAX&&(status&CSTS_RDY)){
        wr(CC,(rd(CC)&~(3u<<14))|CC_SHN_NORMAL);
        if(!settled(CSTS,CSTS_SHST,CSTS_SHST_DONE,drive.shutdown_us)){nvme_note(N_SHUTDOWN,rd(CSTS));ok=0;}
    }
    /* Port close disables INTx and checks the result before asserting reset. */
    os_pcie_command(0);
    if(drive.bar&&(status==UINT32_MAX||!os_pcie_port_up())){nvme_note(N_PORT,0);ok=0;}
    drive.open=0;drive.hung=0;drive.bar=0;
    /* A failed port close can leave DMA active. Keep both allocations until reboot
     * even if the failure occurred after reset during lease release. */
    if(os_pcie_port_close()!=1){
        drive.retained=1;
        nvme_note(N_PORT,1);
        return 0;
    }
    /* The drive is in reset: it can no longer write this memory. */
    if(drive.data){if(os_owner_private_memory_release(drive.data))drive.data=NULL;else{nvme_note(N_RELEASE,1);ok=0;}}
    if(drive.control){if(os_owner_private_memory_release(drive.control))drive.control=NULL;else{nvme_note(N_RELEASE,0);ok=0;}}
    return ok;
}
/* PCIe opens already queued at fault time still run this check on the owner. */
int os_nvme_running(void){return drive.open||drive.retained;}

/* Class or BAR refusal can precede acquisition of any NVMe resources. Close the port in that case too. */
static int fail(unsigned step,uint32_t detail){nvme_note(step,detail);(void)os_nvme_stop();(void)os_pcie_port_close();return -1;}
/* Only the low half of the PCI command/status dword is the command. Compare the full
 * command so that a missing device (all ones) cannot appear to grant bus mastering. */
static int set_command(uint16_t command)
{
    os_pcie_command(command);
    const uint16_t actual=(uint16_t)os_pcie_config_read(0x04);
    if(actual==command)return 1;
    drive.bar=0;  /* Decode is uncertain. Cleanup must not read CSTS through this BAR. */
    if(!drive.control)os_pcie_command(0);  /* Otherwise os_nvme_stop clears it before returning the queues. */
    return fail(N_PCI_COMMAND,actual);
}
static int start(uint32_t nsid)
{
    uint32_t bytes=0;
    if(os_pcie_config_read(0x08)>>8!=CLASS_NVME)return fail(N_CLASS,os_pcie_config_read(0x08));
    if(!os_pcie_bar(0,&drive.bar,&bytes))return fail(N_BAR,0);
    if(set_command(PCI_MEMORY)!=1)return -1;
    const uint64_t cap=rd(CAP)|(uint64_t)rd(CAP+4)<<32;
    const uint32_t mqes=(uint32_t)(cap&0xffffu),to=(uint32_t)(cap>>24&0xffu);
    drive.stride=4u<<(cap>>32&15u);
    /* Two entries, the NVM command set, 4 KiB pages, and doorbells for queues 0 and 1 inside the BAR. */
    if(mqes<ENTRIES-1u||!(cap>>37&1u)||(cap>>48&15u)||bytes<0x1000u+4u*drive.stride)return fail(N_CAP,(uint32_t)cap);
    /* CAP.TO (500 ms units) bounds CSTS.RDY both ways. From revision 2.0, CRTO.CRWMT bounds the enable with CC.CRIME
     * clear and may exceed CAP.TO, which saturates at FFh (NVMe Base 2.0e Figure 38 TO, Figure 64). */
    const uint64_t disable_us=to*READY_UNIT_US;
    drive.info.version=rd(VS);
    const uint32_t crwmt=drive.info.version>=0x00020000u?rd(CRTO)&0xffffu:0u;
    if(crwmt>READY_MAX_UNITS)return fail(N_CAP,crwmt);
    const uint64_t enable_us=(crwmt>to?crwmt:to)*READY_UNIT_US;
    drive.control=os_owner_memory_below(P_COUNT*PAGE,PAGE,OS_MEMORY_DEVICE,UINT64_C(1)<<32);
    if(!drive.control)return fail(N_MEMORY,0);
    for(unsigned y=0;y<2;++y){
        drive.q[y]=(struct queue){(volatile uint32_t *)page(y?P_IOSQ:P_ASQ),(volatile uint32_t *)page(y?P_IOCQ:P_ACQ),0,0,1};}

    /* NVMe Base 3.5.1: disabled first, whatever state the drive came out of reset in. */
    wr(CC,0);
    if(!settled(CSTS,CSTS_RDY,0,disable_us))return fail(N_DISABLE,rd(CSTS));
    wr(AQA,(ENTRIES-1u)<<16|(ENTRIES-1u));
    wr(ASQ,physical(page(P_ASQ)));wr(ASQ+4,0);
    wr(ACQ,physical(page(P_ACQ)));wr(ACQ+4,0);
    /* The first DMA the controller needs is access to the admin queues. */
    if(set_command(PCI_MEMORY|PCI_MASTER)!=1)return -1;
    wr(CC,CC_QUEUE_ENTRIES|CC_EN);
    if(!settled(CSTS,CSTS_RDY,CSTS_RDY,enable_us))return fail(N_ENABLE,rd(CSTS));
    if(!os_pcie_intx(1))return fail(N_INTX,0);

    /* Identify Controller (CNS 1): vendor, serial, model, firmware, MDTS, RTD3E, the number of namespaces. */
    const uint8_t *id=page(P_IDENTIFY);
    if(!admin(0x06,0,id,1,0))return fail(N_IDENTIFY,1);
    uint32_t rtd3e,nn;
    memcpy(&drive.info.vendor,id,2);memcpy(drive.info.serial,id+4,20);memcpy(drive.info.model,id+24,40);
    memcpy(drive.info.firmware,id+64,8);memcpy(&rtd3e,id+88,4);memcpy(&nn,id+516,4);
    const unsigned mdts=id[77];
    drive.shutdown_us=rtd3e?rtd3e:SHUTDOWN_UNREPORTED_US;
    if(!nsid||nsid>nn)return fail(N_NAMESPACE,nn);

    /* Identify Namespace (CNS 0): size and the format in use (NVM Command Set 4.1.5.1). */
    if(!admin(0x06,nsid,id,0,0))return fail(N_IDENTIFY,0);
    uint64_t nsze;uint32_t lbaf;
    memcpy(&nsze,id,8);
    const unsigned flbas=id[26],format=(flbas&15u)|(flbas>>5&3u)<<4;
    memcpy(&lbaf,id+128+4*format,4);
    if(!nsze)return fail(N_NAMESPACE,nsid);
    drive.lba_shift=lbaf>>16&0xffu;
    /* A format the namespace lists, without metadata, with blocks of 512 bytes or more that fit the bounce buffer. */
    const uint32_t pages=mdts&&mdts<10&&(1u<<mdts)<LIST_PAGES?1u<<mdts:LIST_PAGES;
    if(format>id[25]||(lbaf&0xffffu)||drive.lba_shift<9||drive.lba_shift>31)return fail(N_FORMAT,lbaf);
    const uint64_t blocks=((uint64_t)pages*PAGE)>>drive.lba_shift;
    if(!blocks)return fail(N_FORMAT,lbaf);
    drive.info.blocks=nsze;drive.info.block_bytes=1u<<drive.lba_shift;drive.info.namespace_id=nsid;
    drive.info.max_blocks=(uint32_t)(blocks<65536u?blocks:65536u);   /* NLB is 16 bits, zero-based */
    drive.info.queue_entries=ENTRIES;

    drive.data=os_owner_memory_below((uint64_t)pages*PAGE,PAGE,OS_MEMORY_DEVICE,UINT64_C(1)<<32);
    if(!drive.data)return fail(N_MEMORY,pages);
    uint64_t *list=(uint64_t *)page(P_LIST);
    for(uint32_t i=1;i<pages;++i)list[i-1]=physical(drive.data+(size_t)i*PAGE);

    /* One I/O queue pair (Number of Queues, zero-based), its completion queue interrupting, then its submission queue. */
    if(!admin(0x09,0,NULL,0x07,0)||
       !admin(0x05,0,page(P_IOCQ),(ENTRIES-1u)<<16|1u,3u)||
       !admin(0x01,0,page(P_IOSQ),(ENTRIES-1u)<<16|1u,1u<<16|1u))return fail(N_QUEUES,drive.info.status);
    drive.open=1;
    return 1;
}
static int nvme_open_op(uint32_t nsid)
{
    if(!os_nvme_stop())return -1;
    drive.info=(struct ss_nvme_info){0};drive.cid=0;
    drive.shutdown_us=SHUTDOWN_UNREPORTED_US;   /* until this drive reports its own */
    const int port=os_pcie_port_open();
    if(port<=0){if(port<0)nvme_note(N_PORT,0);return port;}
    return start(nsid);
}

struct request {
    uint64_t generation, lba;
    uint32_t blocks, write;
    uint8_t *data;
    uint32_t done, nsid;
};
static int io_op(struct request *a)
{
    if(!drive.open||!a->blocks||a->lba>=drive.info.blocks||a->blocks>drive.info.blocks-a->lba)return -1;
    while(a->done<a->blocks){
        const uint32_t left=a->blocks-a->done,n=left<drive.info.max_blocks?left:drive.info.max_blocks;
        const size_t bytes=(size_t)n<<drive.lba_shift,at=(size_t)a->done<<drive.lba_shift;
        const uint64_t lba=a->lba+a->done;
        if(a->write)memcpy(drive.data,a->data+at,bytes);
        /* PRP1 the first page, PRP2 the second page or the list of the rest (NVMe Base 4.3.1). */
        uint32_t c[16]={a->write?0x01u:0x02u,drive.info.namespace_id};
        c[6]=physical(drive.data);
        c[8]=bytes<=PAGE?0:bytes<=2u*PAGE?physical(drive.data+PAGE):physical(page(P_LIST));
        c[10]=(uint32_t)lba;c[11]=(uint32_t)(lba>>32);c[12]=n-1u;
        if(!run(1,c)){nvme_note(N_COMMAND,c[0]&0xffu);if(drive.hung)(void)os_nvme_stop();return -1;}
        if(!a->write)memcpy(a->data+at,drive.data,bytes);
        a->done+=n;
    }
    return 1;
}
/* Commit the drive's volatile write cache (NVMe Base 7.1, Flush). */
static int flush_op(void)
{
    if(!drive.open)return -1;
    uint32_t c[16]={0x00u,drive.info.namespace_id};
    if(run(1,c))return 1;
    nvme_note(N_COMMAND,0);
    if(drive.hung)(void)os_nvme_stop();
    return -1;
}
/* Publish the command limit and shutdown time together. A call queued behind a
 * reopen must never use its old budget or buffer on the replacement namespace,
 * even if the new drive reports identical geometry. Only the owner publishes. */
static struct nvme_session { uint64_t generation; uint32_t max_blocks, shutdown_us; } active;

static uint64_t close_us(struct nvme_session s)
{
    return s.max_blocks?2ull*ADMIN_US+s.shutdown_us:0;
}
static uint64_t extra_us(unsigned call,struct nvme_session s,uint32_t blocks)
{
    if(call==OS_NVME_OPEN){
        /* Reopen stops the previous drive. Two ready transitions and five admin
         * commands can precede a failed start. Its RTD3E is unknown until Identify. */
        return close_us(s)+2u*READY_MAX_UNITS*READY_UNIT_US+5u*ADMIN_US+UINT32_MAX;
    }
    if(call==OS_NVME_CLOSE)return close_us(s);
    /* Even a hung command can wait for shutdown. At most UINT32_MAX commands
     * run, each with IO_US of its own. Widen before rounding and multiplying. */
    const uint64_t commands=call==OS_NVME_FLUSH?1:s.max_blocks?((uint64_t)blocks+s.max_blocks-1)/s.max_blocks:0;
    return commands*IO_US+s.shutdown_us;
}

/* The supervisor asks for a stop before sampling this bound. Under the same
 * lock the owner either sees that request or publishes its in-flight work.
 * Keep the first bound through cleanup, even if the call finishes meanwhile. */
static uint64_t running_us;
static enum os_quiesce_result (*owner_step)(struct os_quiesce *);
static enum os_quiesce_result stop_step(struct os_quiesce *q)
{
    if(!q->bound_us){
        taskENTER_CRITICAL();
        q->bound_us=OS_FAILURE_RETURN_US+(running_us?running_us:close_us(active));
        taskEXIT_CRITICAL();
    }
    return owner_step(q);
}
void os_nvme_register_stop(void)
{
    owner_step=os_pcie_owner.quiesce.step;
    os_pcie_owner.quiesce.step=stop_step;
}

int os_nvme_dispatch(unsigned call,void *arg)
{
    struct request *a=arg;
    if(!a||a->generation!=active.generation||call<OS_NVME_OPEN||call>OS_NVME_CLOSE)return -1;
    /* On success a stop may still have to delete both queues and shut down.
     * extra_us already includes the shutdown on failure. */
    const uint64_t budget=extra_us(call,active,a->blocks)+os_pcie_owner.bound_us+
        (call==OS_NVME_CLOSE?0:2u*ADMIN_US);
    taskENTER_CRITICAL();
    if(os_quiesce_requested(&os_pcie_owner.quiesce)){taskEXIT_CRITICAL();return -1;}
    running_us=budget;
    taskEXIT_CRITICAL();
    int result;
    switch(call){
    case OS_NVME_OPEN:result=nvme_open_op(a->nsid);break;
    case OS_NVME_IO:result=io_op(a);break;
    case OS_NVME_FLUSH:result=flush_op();break;
    case OS_NVME_CLOSE:result=os_nvme_stop()&&os_pcie_port_close()==1?1:-1;break;
    default:return -1;
    }
    taskENTER_CRITICAL();
    running_us=0;
    if(call==OS_NVME_OPEN||(!drive.open&&active.max_blocks))
        active=(struct nvme_session){active.generation+1,drive.open?drive.info.max_blocks:0,drive.open?drive.shutdown_us:0};
    taskEXIT_CRITICAL();
    return result;
}
static int submit(unsigned call,struct request *a)
{
    taskENTER_CRITICAL();
    const struct nvme_session s=active;
    taskEXIT_CRITICAL();
    a->generation=s.generation;
    const uint64_t extra=extra_us(call,s,a->blocks);
    if(call==OS_NVME_OPEN)return os_owner_open_for(&os_pcie_owner,call,a,extra);
    return os_owner_call_for(&os_pcie_owner,call,a,extra);
}
int ss_nvme_open(uint32_t namespace_id)
{
    return submit(OS_NVME_OPEN,&(struct request){.nsid=namespace_id});
}
int ss_nvme_info(struct ss_nvme_info *info)
{
    if(!info)return -1;
    *info=drive.info;
    return 1;
}
static int nvme_io(uint64_t lba,uint32_t blocks,uint8_t *data,uint32_t write,uint32_t *completed_blocks)
{
    if(!completed_blocks)return -1;
    struct request a={.lba=lba,.blocks=blocks,.write=write,.data=data};
    const int result=data?submit(OS_NVME_IO,&a):-1;
    *completed_blocks=a.done;
    return result;
}
int ss_nvme_read(uint64_t lba,uint32_t blocks,void *data,uint32_t *completed_blocks)
{
    return nvme_io(lba,blocks,data,0,completed_blocks);
}
int ss_nvme_write(uint64_t lba,uint32_t blocks,const void *data,uint32_t *completed_blocks)
{
    return nvme_io(lba,blocks,(uint8_t *)(uintptr_t)data,1,completed_blocks);
}
int ss_nvme_flush(void)
{
    return submit(OS_NVME_FLUSH,&(struct request){0});
}
int ss_nvme_close(void)
{
    return submit(OS_NVME_CLOSE,&(struct request){0});
}
