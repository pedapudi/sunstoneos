/* A device fault is a "no device", not an OS stop; faults are noted in the order they happened.
 *
 * Links the OS image's quiesce registry (apps/os/quiesce.c) and service table (apps/os/services.c) as they are, with the
 * G2D and video decoder as the two device owners: their descriptors as apps/os/g2d.c and apps/os/video_decode.c declare
 * them. The board's note (board_fail_note, apps/os/main.c) is the model's own: it lists what reaches the first-failure
 * record, and the board's stop (board_fail) aborts, as nothing here may call it. Each case is one process.
 *
 * Cases:
 * - no-device: a G2D fault outside a stop returns 2, notes the record once, and makes the G2D service refuse its open,
 *   while the video decoder keeps opening and running. The fault's stop result stays PENDING, so a later stop still
 *   steps the owner.
 * - reverse-order: the G2D faults first (number 1) and the video decoder after it (number 2), but the decoder reports
 *   first. Nothing is noted until the G2D's fault is recorded; then the G2D's note comes first.
 * - gap: a driver took number 1 and never reported. A fault numbered 2 waits; the supervisor's last pass (all) notes it.
 * - numbered-by-os: a fault reported without a driver number takes one when the OS records it: a later driver number
 *   does not take the first note from it.
 * - in-stop: during a stop the fault is held for the stop (1, result FAULT), nothing is noted, the service stays open.
 * - board-owner: an owner that is no device (the PMIC, USB0, the application) returns 0 outside a stop: its caller
 *   fails the board.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "quiesce.h"
#include "os-services.h"
#include "os.h"
#include "application.h"
#include "a733_fault_order.h"

/* The stop: none unless a case begins one (os_stop_resident is apps/os/cpu-return.c's). */
static int stop;
int os_stop_requested(void){return stop;}
int os_stop_resident(void){return stop;}

/* The board's first-failure record, as the notes reach it. */
static uint32_t noted_site[8];
static unsigned notes;
void board_fail_note(uint32_t site,uint32_t value,const void *caller)
{(void)value;(void)caller;assert(notes<8);noted_site[notes++]=site;}
void board_fail(void *context){(void)context;fprintf(stderr,"board_fail called\n");abort();}

/* What services.c reaches beyond the registry; the supervisor's paths are not run here. */
int os_application_finished(void){return 0;}
int os_application_stopped(void){return 0;}
int os_application_succeeded(void){return 0;}
unsigned os_gpu_queue_state(void){return 0;}
int os_npu_complete(void){return 0;}
const struct os_task_row os_task_rows[OS_TASKS];
int os_watchdog_policy(void *supervisor,int running){(void)supervisor;(void)running;return 1;}
int os_watchdog_reload(void *supervisor){(void)supervisor;return 1;}
const struct ss_application ss_application;

static enum os_quiesce_result step(struct os_quiesce *q){(void)q;return OS_QUIESCE_PENDING;}
/* As apps/os/g2d.c and apps/os/video_decode.c declare theirs, and the PMIC's (apps/os/cpu-return.c), which is no device. */
static struct os_quiesce g2d={.owner=OS_QUIESCE_G2D,.order=OS_QUIESCE_DEVICES,.step=step,
    .device=OS_QUIESCE_DEVICE(OS_SERVICE_G2D)};
static struct os_quiesce vdec={.owner=OS_QUIESCE_VIDEO_DECODE,.order=OS_QUIESCE_DEVICES,.step=step,
    .device=OS_QUIESCE_DEVICE(OS_SERVICE_VIDEO_DECODE)};
static struct os_quiesce pmic={.owner=OS_QUIESCE_PMIC_OWNER,.order=OS_QUIESCE_PMIC,.step=step};

#define G2D_SITE UINT32_C(0x80001941)
#define VDEC_SITE UINT32_C(0x80001961)

static void open_both(void)
{
    assert(os_quiesce_register(&g2d)&&os_quiesce_register(&vdec)&&os_quiesce_register(&pmic));
    assert(os_service_open(OS_SERVICE_G2D)==0&&os_service_open(OS_SERVICE_VIDEO_DECODE)==0);
    os_service_ready(OS_SERVICE_G2D);os_service_ready(OS_SERVICE_VIDEO_DECODE);
    assert(os_service_open(OS_SERVICE_G2D)==1&&os_service_open(OS_SERVICE_VIDEO_DECODE)==1);
}

int main(int argc,char **argv)
{
    assert(argc==2);
    const char *name=argv[1];
    open_both();
    if(!strcmp(name,"no-device")){
        uint32_t order=0;
        assert(os_quiesce_fault_at(&g2d,a733_fault_order_take(&order),G2D_SITE,1,NULL)==2);
        assert(notes==1&&noted_site[0]==G2D_SITE);
        assert(os_service_open(OS_SERVICE_G2D)==-1&&!os_service_running(OS_SERVICE_G2D));
        assert(os_service_open(OS_SERVICE_VIDEO_DECODE)==1&&os_service_running(OS_SERVICE_VIDEO_DECODE));
        assert(os_quiesce_result(&g2d)==OS_QUIESCE_PENDING&&os_quiesce_result(&vdec)==OS_QUIESCE_PENDING);
        /* The supervisor's passes and its last one note nothing twice. */
        os_quiesce_note_recorded(board_fail_note,0);os_quiesce_note_recorded(board_fail_note,1);
        assert(notes==1);
    }else if(!strcmp(name,"reverse-order")){
        uint32_t g2d_order=0,vdec_order=0;
        (void)a733_fault_order_take(&g2d_order);
        (void)a733_fault_order_take(&vdec_order);
        assert(g2d_order<vdec_order);
        assert(os_quiesce_fault_at(&vdec,vdec_order,VDEC_SITE,2,NULL)==2&&notes==0);
        assert(os_quiesce_fault_at(&g2d,g2d_order,G2D_SITE,1,NULL)==2);
        assert(notes==2&&noted_site[0]==G2D_SITE&&noted_site[1]==VDEC_SITE);
        assert(os_service_open(OS_SERVICE_G2D)==-1&&os_service_open(OS_SERVICE_VIDEO_DECODE)==-1);
    }else if(!strcmp(name,"gap")){
        uint32_t lost=0,vdec_order=0;
        (void)a733_fault_order_take(&lost);
        (void)a733_fault_order_take(&vdec_order);
        assert(os_quiesce_fault_at(&vdec,vdec_order,VDEC_SITE,2,NULL)==2&&notes==0);
        os_quiesce_note_recorded(board_fail_note,0);assert(notes==0);
        os_quiesce_note_recorded(board_fail_note,1);assert(notes==1&&noted_site[0]==VDEC_SITE);
    }else if(!strcmp(name,"numbered-by-os")){
        assert(os_quiesce_fault(&g2d,G2D_SITE,1,NULL)==2&&notes==1);
        uint32_t later=0;
        assert(os_quiesce_fault_at(&vdec,a733_fault_order_take(&later),VDEC_SITE,2,NULL)==2);
        assert(g2d.fault_order<vdec.fault_order&&notes==2&&noted_site[0]==G2D_SITE&&noted_site[1]==VDEC_SITE);
    }else if(!strcmp(name,"in-stop")){
        stop=1;
        assert(os_quiesce_fault(&g2d,G2D_SITE,1,NULL)==1&&os_quiesce_result(&g2d)==OS_QUIESCE_FAULT);
        assert(notes==0&&os_service_open(OS_SERVICE_G2D)==1);
    }else if(!strcmp(name,"board-owner")){
        assert(os_quiesce_fault(&pmic,UINT32_C(0x6001),1,NULL)==0&&notes==0);
        assert(os_quiesce_result(&pmic)==OS_QUIESCE_PENDING&&!os_quiesce_recorded(&pmic));
    }else{
        fprintf(stderr,"unknown case %s\n",name);
        return 2;
    }
    printf("PASS %s: %u notes\n",name,notes);
    return 0;
}
