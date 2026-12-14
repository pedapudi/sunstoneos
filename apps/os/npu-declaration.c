/* The check of an application's NPU declaration (struct ss_npu_config, include/sunstone_app.h) against what the image
 * links. It is its own unit so that a host check can build it with the image's definitions. The image's data it reads
 * (ss_npu_queue_edges) comes from the linked image. The image links no graph. */
#include "os.h"
#include "npu.h"
#include "npu_declaration.h"
#include "sunstone_crumb.h"
#include "sunstone_npu_queue.h"
#include "../board/application.h"
/* What the image uses of the NPU: one slot for the synchronous service, and under the ring the image's constant edges. */
static struct npu_image_needs image_needs(const struct ss_npu_config *n)
{
    return ss_npu_config_queued(n)?(struct npu_image_needs){0,0,ss_npu_queue_edges.count}:(struct npu_image_needs){1,0,0};
}
/* The tables this image holds (fixed when it is built). */
static struct npu_tables image_tables(void)
{
    /* No table has a limit of its own: slots, graphs, links and the ring's entries come from the reservation, which memory
     * bounds. */
    return (struct npu_tables){UINT32_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX};
}
struct npu_declaration os_npu_declaration_of(const struct ss_npu_config *n)
{
    return (struct npu_declaration){n->slots,n->in_flight,n->graphs,n->links,n->graph_bytes,n->tensor_bytes,n->sequences};
}
/* A refused declaration leaves its reason in the first-failure record, as the value of a record in group NPU. */
static enum npu_declaration_result refused_declaration(enum npu_declaration_result r)
{
    board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(NPU),(uint32_t)r,SUNSTONE_CRUMB_HERE());
    return r;
}
/* A declaration with nothing in it is refused (NPU_DECLARATION_MISSING): there is no default. */
enum npu_declaration_result os_npu_declaration_admitted(const struct ss_npu_config *n)
{
    const struct npu_declaration d=os_npu_declaration_of(n);
    const struct npu_image_needs need=image_needs(n);
    const struct npu_tables tables=image_tables();
    const enum npu_declaration_result r=npu_declaration_check(&d,&need,&tables);
    /* The synchronous service has one client task, so exactly one slot. */
    if(r==NPU_DECLARATION_OK&&!ss_npu_config_queued(n)&&d.slots!=1)return refused_declaration(NPU_DECLARATION_SLOTS);
    /* Joined sequences run on the ring alone. */
    if(r==NPU_DECLARATION_OK&&!ss_npu_config_queued(n)&&d.sequences)return refused_declaration(NPU_DECLARATION_SEQUENCES);
    return r==NPU_DECLARATION_OK?r:refused_declaration(r);
}
