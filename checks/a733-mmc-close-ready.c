/* The states that the platform closes from (close_ready in drivers/storage/a733_mmc_platform.c), and the sectors of one write piece. */
#include "../drivers/storage/a733_mmc_platform.c"
#include "fat32_rw.h"
#include <assert.h>
#include <stdio.h>

static uint8_t source[512];
int main(void)
{
    assert(fwr_write_piece_sectors(8160, 64, 2040, 8192) == 32);
    assert(fwr_write_piece_sectors(8192, 32, 2040, 8192) == 32);
    assert(fwr_write_piece_sectors(8184, 64, 256, 8192) == 8);
    assert(fwr_write_piece_sectors(120, 64, 2040, 0) == 8);
    static struct a733_mmc_platform p;
    /* Close from a finished operation: a collected read, or a bounded write the card confirmed; not an unconfirmed write, a borrowed buffer or an error. */
    p.core.state = SUNXI_MMC_READY;
    assert(!close_ready(&p));                                                  /* nothing finished */
    p.core.result.received = 512; assert(close_ready(&p));                     /* a read */
    p.core.result.received = 0; p.core.result.write_started = 1; assert(!close_ready(&p));          /* a write that was not confirmed */
    p.core.result.confirmed_blocks = 3; p.core.result.submitted = 256 * 512u; assert(!close_ready(&p));   /* a write confirmed in part */
    p.core.result.confirmed_blocks = 256; assert(close_ready(&p));             /* a write the card confirmed */
    p.core.result.error = SUNXI_MMC_TIMEOUT; assert(!close_ready(&p));
    p.core.result.error = SUNXI_MMC_OK; p.core.borrowed = source; assert(!close_ready(&p));
    p.core.borrowed = NULL; p.core.state = SUNXI_MMC_WRITING; assert(!close_ready(&p));
    puts("PASS: the platform closes only after a collected read or a write that the card confirmed");
    return 0;
}
