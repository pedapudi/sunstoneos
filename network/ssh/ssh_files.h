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
    uint32_t identity_dir;              /* First cluster of the reserved /ssh directory, or 0. */
    uint8_t *login_keys;
    size_t login_keys_bytes;
};

/* volume is mounted and initialized (ss_fs_init_files); env outlives f. */
void ssh_files_init(struct ssh_files *f, struct ss_fs *volume, const struct ssh_env *env);
/* Load a provisioned OpenSSH Ed25519 key and check its public companion. On success protects /ssh
 * through the served file interface. Returns 0 or a negated errno. */
int ssh_files_identity(struct ssh_files *f, uint8_t seed[32]);
int ssh_files_login_keys(struct ssh_files *f, const uint8_t **keys, size_t *bytes);
void ssh_files_forget_keys(struct ssh_files *f);

#endif
