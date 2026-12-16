/* apps/os/display-power.c os_display_map: the display's IOMMU mappings of the application's extents. An application shows
 * from more extents than there are entries, releases one and acquires a larger one at the same address, and the frame on
 * screen keeps its mapping throughout. */
#include "../apps/os/display-power.c"
#include <assert.h>
#include <stdio.h>
static struct {uint64_t base,bytes;uint32_t iova;int live;} at[64];
static unsigned regions,released;
static uint32_t on_screen;
static uint8_t page[COMMAND_BYTES];
static struct a733_iommu_owner model;
const struct a733_iommu_owner *os_iommu_owner(void){return &model;}
void *os_owner_memory(uint64_t bytes,uint64_t align,unsigned type){(void)align;(void)type;assert(bytes==sizeof page);return page;}
int os_iommu_iova(uint64_t bytes,uint64_t align,uint64_t *iova,struct os_iommu_iova *r,uint16_t masters,uint64_t guard)
{
    (void)align;(void)guard;assert(regions<64);
    *iova=UINT64_C(0x10000000)+regions*UINT64_C(0x1000000);
    at[regions].bytes=bytes;at[regions].iova=(uint32_t)*iova;
    memset(r,0,sizeof *r);r->masters=masters;r->iova=*iova;++regions;return 1;
}
static void span(const struct a733_iommu_span *s)
{for(unsigned i=0;i<regions;++i)if(at[i].iova==(uint32_t)s->iova){assert(at[i].bytes==s->bytes);at[i].base=s->physical;at[i].live=1;}}
int os_iommu_attach(uint16_t masters,const struct a733_iommu_span *s,unsigned n)
{model.attached|=masters;while(n--)span(s++);return 1;}
int os_iommu_map(const struct a733_iommu_span *s,unsigned n,uint16_t masters){(void)masters;while(n--)span(s++);return 1;}
int os_iommu_release(struct os_iommu_iova *r)
{
    for(unsigned i=0;i<regions;++i)if(at[i].iova==(uint32_t)r->iova){
        assert(at[i].live&&at[i].iova!=on_screen);at[i].live=0;++released;memset(r,0,sizeof *r);return 1;}
    return 0;
}
int os_iommu_detach(uint16_t masters){model.attached&=~masters;return 1;}
static void show(uint64_t base,uint64_t bytes)
{
    uint32_t iova,cmd;
    assert(os_display_map(base,bytes,&iova,&cmd)==1);
    unsigned covered=0;
    for(unsigned i=0;i<regions;++i)covered+=at[i].live&&at[i].iova==iova&&at[i].base==base&&at[i].bytes>=bytes;
    assert(covered==1);on_screen=iova;
}
int main(void)
{
    const uint64_t M=UINT64_C(0x200000),A=UINT64_C(0x80000000);
    show(A,2*M);show(A,2*M);assert(regions==2);                     /* the extent and the command page, once */
    show(A,4*M);                                                   /* released and acquired again at the address, larger */
    for(unsigned i=0;i<12;++i)show(A+(i+1)*UINT64_C(0x1000000),4*M);
    for(unsigned i=0;i<8;++i)show(A+(i&1)*UINT64_C(0x1000000),4*M);  /* two frames in turn map once */
    assert(regions==1+2+12+2&&released==regions-1-MAPS);
    puts("PASS the display shows from any number of extents, and each with its own size");
    return 0;
}
