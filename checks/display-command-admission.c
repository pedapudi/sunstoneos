/* CPU command extents must be admitted before any input read or output write. */
#include "a733_g2d.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int previous_commands(void *, size_t, const struct a733_g2d_operation *);

/* Only the small baseline comparisons use the original 4 MiB spacing. */
#ifdef CHECK_BASELINE
int a733_g2d_commands(void *, size_t, const struct a733_g2d_operation *);
#else
static int a733_g2d_commands(void *p, size_t n, const struct a733_g2d_operation *s)
{
    return a733_g2d_commands_at(p,n,s,A733_G2D_SOURCE_IOVA,A733_G2D_OUTPUT_IOVA,A733_G2D_RCQ_IOVA);
}
#endif

#define REQUIRE(c) do { if (!(c)) { \
    fprintf(stderr, "line %u: %s\n", __LINE__, #c); return 1; \
} } while (0)

static struct a733_g2d_operation operation(void)
{
    return (struct a733_g2d_operation){.width=64, .height=48, .stride=272,
        .source_width=64, .source_height=48, .source_stride=272,
        .op=A733_G2D_BLIT, .dx=11, .dy=5, .w=28, .h=20, .sx=3, .sy=9};
}

static int overlap(void)
{
    _Alignas(32) uint8_t arena[8192], saved[sizeof(arena)];
    uint8_t *commands=arena+1024;
    /* Operation contained in the output, and overlapping either edge of it. */
    const unsigned at[]={1024, 1056, 1024-(unsigned)sizeof(struct a733_g2d_operation)+4, 5116};
    for (unsigned i=0; i<sizeof(at)/sizeof(*at); ++i) {
        memset(arena, 0xa5, sizeof(arena));
        struct a733_g2d_operation *s=(void *)(arena+at[i]);
        *s=operation();
        memcpy(saved, arena, sizeof(arena));
        REQUIRE(!a733_g2d_commands(commands, 4096, s));
        REQUIRE(!memcmp(arena, saved, sizeof(arena)));
    }
    return 0;
}

static int g2d_valid(void)
{
    _Alignas(32) uint8_t actual[4096], previous[4096];
    struct a733_g2d_operation s=operation(), saved;
    unsigned cases=0;
    for (unsigned op=A733_G2D_FILL; op<=A733_G2D_SRCOVER_IMAGE; ++op) {
        for (unsigned in=0; in<8; ++in) for (unsigned out=0; out<8; ++out) {
            if (op!=A733_G2D_BLIT && op!=A733_G2D_SCALE && (in || out)) continue;
            s=operation(); s.op=op; s.format=in; s.output_format=out;
            if (op==A733_G2D_FILL) { s.source_width=s.source_height=s.source_stride=s.sx=s.sy=0; s.color=0x125678ab; }
            if (op==A733_G2D_SRCOVER_SOLID) s.color=0xff4488cc;
            if (op==A733_G2D_SCALE) { s.sw=33; s.sh=27; }
            if (op==A733_G2D_SRCOVER_IMAGE) { s.bx=17; s.by=13; s.alpha=157; }
            saved=s;
            REQUIRE(a733_g2d_geometry_valid(&s));
            REQUIRE(previous_commands(previous, sizeof(previous), &s));
            REQUIRE(a733_g2d_commands(actual, sizeof(actual), &s));
            REQUIRE(!memcmp(actual, previous, sizeof(actual)));
            REQUIRE(!memcmp(&s, &saved, sizeof(s)));
            ++cases;
        }
    }
    /* Adjacent operation and command extents are legal in either order. */
    _Alignas(32) uint8_t arena[8192];
    for (unsigned after=0; after<2; ++after) {
        uint8_t *commands=arena+1024;
        struct a733_g2d_operation *adjacent=(void *)(after ? commands+4096 : commands-sizeof(s));
        *adjacent=operation(); saved=*adjacent;
        REQUIRE(a733_g2d_commands(commands, 4096, adjacent));
        REQUIRE(!memcmp(adjacent, &saved, sizeof(saved)));
    }
    printf("PASS %u unchanged G2D operation/format pages and adjacent operations\n", cases);
    return 0;
}

#ifndef CHECK_BASELINE
/* Decode the V0 and write-back commands. Each modeled row must cover
 * exactly its requested pixels, excluding the neighboring pixels and padding. */
static int padded(void)
{
    _Alignas(32) uint32_t page[1024];
    const uint32_t source=0x10000014, output=0x1200001c, rcq=0x14000000;
    struct a733_g2d_operation s={.width=1920,.height=1080,.stride=7744,
        .dx=1851,.dy=1060,.w=17,.h=9,.op=A733_G2D_FILL,.color=0xffaa1122};
    const uint32_t *v=page+128/4, *wb=page+832/4;
    for (unsigned op=A733_G2D_FILL; op<=A733_G2D_BLIT; ++op) {
        if (op==A733_G2D_BLIT) {
            s.op=op; s.color=0; s.source_width=2560; s.source_height=1440;
            s.source_stride=10368; s.sx=2543; s.sy=1431;
        }
        REQUIRE(a733_g2d_commands_at(page,sizeof(page),&s,source,output,rcq));
        REQUIRE(wb[1]==(8u<<16|16) && v[1]==wb[1]);
        REQUIRE(!!(v[0]&16)==(op==A733_G2D_FILL) && v[9]==s.color);
        for (unsigned row=0; row<9; ++row) {
            REQUIRE(wb[5]+row*wb[2]==output+(1060+row)*7744+1851*4);
            if (op==A733_G2D_BLIT)
                REQUIRE(v[6]+row*v[3]==source+(1431+row)*10368+2543*4);
        }
    }
    REQUIRE(!a733_g2d_commands_at(page,sizeof(page),&s,0xfff00000,output,rcq));
    REQUIRE(!a733_g2d_commands_at(page,sizeof(page),&s,source,0xfff00000,rcq));
    ++s.sx; REQUIRE(!a733_g2d_geometry_valid(&s)); --s.sx;
    s.source_stride=10236; REQUIRE(!a733_g2d_geometry_valid(&s));
    s.source_stride=10368; s.dx=s.dy=s.sx=s.sy=0;
    s.w=1920; s.h=1080; REQUIRE(a733_g2d_geometry_valid(&s));
    s.width=s.w=2049; s.stride=8200; REQUIRE(!a733_g2d_geometry_valid(&s));
    puts("PASS padded 1080p fill and independent 1440p source row extents");
    return 0;
}
#endif

static int wrapping(void)
{
    _Alignas(32) uint8_t commands[4096], saved[4096];
    struct a733_g2d_operation s=operation();
    void *wrapped_page=(void *)(UINTPTR_MAX-(uintptr_t)31);
    const struct a733_g2d_operation *wrapped_operation=(const void *)(UINTPTR_MAX-(uintptr_t)31);
    memset(commands, 0xa5, sizeof(commands)); memcpy(saved, commands, sizeof(saved));
    REQUIRE(!a733_g2d_commands(wrapped_page, 4096, &s));
    REQUIRE(!a733_g2d_commands(commands, 4096, wrapped_operation));
    REQUIRE(!memcmp(commands, saved, sizeof(commands)));
    REQUIRE(!a733_g2d_commands(NULL, 4096, &s));
    REQUIRE(!a733_g2d_commands(commands, 4096, NULL));
    REQUIRE(!a733_g2d_commands(commands, 4095, &s));
    REQUIRE(!a733_g2d_commands(commands+1, 4096, &s));
    REQUIRE(!memcmp(commands, saved, sizeof(commands)));
    return 0;
}

int main(int argc, char **argv)
{
    if (argc==2 && !strcmp(argv[1], "overlap")) return overlap();
    if (overlap() || wrapping() || g2d_valid()) return 1;
#ifndef CHECK_BASELINE
    if (padded()) return 1;
#endif
    puts("PASS command admission refuses aliases and wrapping CPU spans before access");
    return 0;
}
