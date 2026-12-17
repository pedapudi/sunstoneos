/* CPU command extents must be admitted before any input read or output write. */
#include "a733_g2d.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int previous_commands(void *, size_t, const struct a733_g2d_operation *);

#define REQUIRE(c) do { if (!(c)) { \
    fprintf(stderr, "line %u: %s\n", __LINE__, #c); return 1; \
} } while (0)

static struct a733_g2d_operation operation(void)
{
    return (struct a733_g2d_operation){.width=64, .height=48, .stride=272,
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
            if (op==A733_G2D_FILL) { s.sx=s.sy=0; s.color=0x125678ab; }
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
    puts("PASS command admission refuses aliases and wrapping CPU spans before access");
    return 0;
}
