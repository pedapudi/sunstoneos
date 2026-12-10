/* The SSH engine's file interface (struct ssh_fs, ssh.h) over the SDK's file service (include/sunstone_fs.h), so that
 * SFTP and the shell's file commands serve a mounted FAT32 volume (docs/designs/ssh.md 8). The OS's SSH service and
 * the host check (checks/ssh-linux.c --card) use it alike. Every call runs in the caller's task and may wait for the
 * card. */
#ifndef SUNSTONE_NETWORK_SSH_FILES_H
#define SUNSTONE_NETWORK_SSH_FILES_H

#include "ssh.h"
#include "sunstone_fs.h"

struct ssh_files_dir;
struct ssh_files {
    struct ssh_fs fs;                   /* for struct ssh_config fs */
    struct ss_fs *volume;
    const struct ssh_env *env;          /* its alloc and release hold each listing's position */
    struct ssh_files_dir *dirs;
    unsigned next_dir;
};

/* volume is mounted and initialized (ss_fs_init_files); env outlives f. */
void ssh_files_init(struct ssh_files *f, struct ss_fs *volume, const struct ssh_env *env);

#endif
