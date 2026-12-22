#ifndef SUNSTONE_OS_VOLUME_H
#define SUNSTONE_OS_VOLUME_H

#include "sunstone_file_request.h"
#include "sunstone_fs.h"

/* Only the storage worker accesses the mounted FAT volume and its directory cursors. */
struct os_volume {
    struct os_file_system fs;
    struct ss_fs *volume;
    void *(*alloc)(void *, size_t);
    void (*release)(void *, void *, size_t);
    struct os_volume_dir *dirs;
    unsigned next_dir;
    bool settings_access; /* The worker grants access only for settings jobs. */
    uint32_t config_dir, identity_dir, legacy_dir; /* Resolved /sunstone, /sunstone/ssh and /ssh. */
};

/* Resolve private directories before publishing the mount. Both callbacks receive NULL as their context. */
int os_volume_init(struct os_volume *f, struct ss_fs *volume, void *(*alloc)(void *, size_t),
                   void (*release)(void *, void *, size_t));
/* The first cluster of a directory other than the root, or leave cluster unchanged when path is absent. */
int os_volume_directory(struct os_volume *f, const char *path, uint32_t *cluster);
#endif
