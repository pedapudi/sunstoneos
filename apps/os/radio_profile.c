/* The radio profile the OS image runs with, built from the file /sunstone/firmware/radio-profile.bin when the radio
 * service is first opened (apps/os/radio.c). The file is the 1,872-byte scan profile in its upload form (version 8,
 * tools/radio_scan_prepare.py profile_bytes): the module's facts (pins, rails, card, the radio's identity, transport
 * and regulatory channel plan), the stage the station runs to and the network's bounds. Everything that names this board
 * or this boot is written here, from include/a733_board.h and the boot record, whatever the file holds there: the
 * handoff identity, the wiring's identity, the bus fabric and the owner tokens. The file's own copies are not
 * compared with them.
 *
 * Times. The OS runs until it is stopped, so the radio's lifetime, the station's startup deadline and the client's
 * deadline have no end (OS_NO_DEADLINE_US): a station without a network retries (apps/board/radio.c recover_poll).
 * The firmware bootstrap keeps its bound from the moment the radio is built: 120 s, the bound the resident radio
 * has run with for the upload at four bits and 25 MHz. It is a configured bound, not a board measurement; a module
 * that misses it fails the radio, not the board. */
#include "os.h"
#include "../board/application.h"
#include <string.h>
#define OS_RADIO_BOOTSTRAP_US 120000000u
/* The radio's owner tokens in the clock, rail and pin providers, distinct from the board's (include/a733_board.h) and
 * from each other: the platform's and the firmware session's (the values tools/radio_scan_prepare.py always wrote). */
#define OS_RADIO_PLATFORM_OWNER UINT64_C(0x5241444f5053)
#define OS_RADIO_SESSION_OWNER UINT64_C(0x5241444f5353)
int os_radio_profile_runtime(struct board_radio_profile *out,const struct board_radio_profile *raw,uint64_t now_us)
{
    /* What the radio code cannot run without: the layout it reads, and a stage and network fields that agree. */
    if(!out||!raw||out==raw||raw->magic!=BOARD_RADIO_PROFILE_MAGIC||
       raw->version!=BOARD_RADIO_PROFILE_SCAN_SUPERVISED_VERSION||raw->bytes!=sizeof(*raw)||
       !board_radio_profile_network_valid(raw)||now_us>OS_NO_DEADLINE_US-OS_RADIO_BOOTSTRAP_US)return 0;
    static const uint32_t fabric[3]=A733_BOARD_FABRIC,fabric_hz[3]=A733_BOARD_FABRIC_HZ;
    const struct os_boot *boot=os_boot();
    *out=*raw;out->version=BOARD_RADIO_PROFILE_SCAN_VERSION;
    out->platform.owner=OS_RADIO_PLATFORM_OWNER;out->session_owner=OS_RADIO_SESSION_OWNER;
    out->platform.handoff=out->ce.handoff=boot->generation;
    out->platform.topology.identity=A733_BOARD_TOPOLOGY;
    memcpy(out->platform.fabric,fabric,sizeof(fabric));memcpy(out->platform.fabric_hz,fabric_hz,sizeof(fabric_hz));
    memcpy(out->ce.fabric,fabric,sizeof(fabric));memcpy(out->ce.fabric_hz,fabric_hz,sizeof(fabric_hz));
    /* The record words only have to be nonzero: they name this radio's entropy and platform records to the network
     * and the supplicant. A file without them takes this boot's generation. */
    if(!out->platform_authority)out->platform_authority=boot->generation;
    unsigned evidence=0;
    for(unsigned i=0;i<sizeof(out->platform_evidence);++i)evidence|=out->platform_evidence[i];
    if(!evidence)memcpy(out->platform_evidence,&boot->generation,sizeof(boot->generation));
    out->platform.deadline_us=out->ce.deadline_us=out->bootstrap_deadline_us=now_us+OS_RADIO_BOOTSTRAP_US;
    out->platform.lifetime_deadline_us=out->client_deadline_us=out->startup_deadline_us=OS_NO_DEADLINE_US;
    return 1;
}
