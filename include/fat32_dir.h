/* Directory listings of the FAT32 read-write service (fat32_rw.h). */
#ifndef FAT32_DIR_H
#define FAT32_DIR_H
#include "fat32_rw.h"

/* A listing's position, which fwr_opendir starts and fwr_readdir advances entry by entry. It holds no resource, so a listing
 * needs no close. Entries created or removed while a listing runs may or may not appear in it. */
struct fwr_dir {
    uint32_t first, cluster, sec, idx, walked;
    unsigned lfn_n, lfn_exp;
    uint8_t lfn_sum;
    struct fwr_slot lfn[20];
};
/* Starts a listing of the directory at path ("/" or "" for the root): FWR_OK, FWR_NOT_FOUND, or FWR_INVALID for a file. */
int fwr_opendir(struct fwr_volume *, struct fwr_dir *, const char *path);
/* The next entry other than "." and "..": 1 with its name (the long name when the entry has one, with each character above
 * 0x7f as '?' as name lookups treat it, else the short name), its size and whether it is a directory; 0 at the end; or a
 * negative status. */
int fwr_readdir(struct fwr_volume *, struct fwr_dir *, char name[FWR_NAME_MAX + 1], uint64_t *size, int *is_directory);
#endif
