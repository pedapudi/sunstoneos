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
    bool settings_access; /* The mounted volume worker sets this only for settings jobs. */
    uint32_t config_dir, identity_dir, legacy_dir; /* Resolved /sunstone, /sunstone/ssh and /ssh. */
    uint8_t *login_keys;
    size_t login_keys_bytes;
};

/* volume is mounted and initialized (ss_fs_init_files); env outlives f. */
void ssh_files_init(struct ssh_files *f, struct ss_fs *volume, const struct ssh_env *env);
/* Identify both private directories before exposing the mounted volume to any SSH client. */
int ssh_files_find_identity(struct ssh_files *f);
/* The first cluster of a directory other than the root, or leave cluster unchanged when path is absent. */
int ssh_files_directory(struct ssh_files *f, const char *path, uint32_t *cluster);
/* Read the card seed into seed, or, if absent and writable, publish seed: the caller fills it from the seeded
 * generator first. Runs on the storage worker (apps/os/storage.c os_storage_exclusive).
 * Cards with only the original /ssh directory use their provisioned OpenSSH pair. */
int ssh_files_identity(struct ssh_files *f, uint8_t seed[32], bool writable);
int ssh_files_login_keys(struct ssh_files *f, const uint8_t **keys, size_t *bytes);
void ssh_files_forget_keys(struct ssh_files *f);

#endif
