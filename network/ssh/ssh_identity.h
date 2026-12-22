#ifndef SUNSTONE_NETWORK_SSH_IDENTITY_H
#define SUNSTONE_NETWORK_SSH_IDENTITY_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct os_volume;
/* Read the card seed into seed, or, if absent and writable, publish seed: the caller fills it from the seeded
 * generator first. Runs on the storage worker (apps/os/storage.c os_storage_exclusive).
 * Cards with only the original /ssh directory use their provisioned OpenSSH pair. */
int ssh_files_identity(struct os_volume *f, uint8_t seed[32], bool writable);
/* The caller releases the returned buffer with the volume's allocator after checking this login. */
int ssh_files_login_keys(struct os_volume *f, uint8_t **keys, size_t *bytes);
#endif
