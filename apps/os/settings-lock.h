#ifndef SUNSTONE_OS_SETTINGS_LOCK_H
#define SUNSTONE_OS_SETTINGS_LOCK_H
/* One lock for changing a setting that the board keeps on the card and also in memory or on the network: the locale
 * (apps/os/os-locale.h) and the board name (os_ssh_hostname). The USB console's `setup` and the SSH settings task can
 * change the same setting at once. Each card write is atomic, but without the lock the in-memory copy, or the name the
 * network owner announces, follows the order the calls finished and not the order of the writes, and the two disagree
 * with the card until the next boot. The lock covers the write and what follows it, so the last write to the card is
 * the last to the copy. It is not recursive and a holder waits for the storage and network owners, never for another
 * setting, so a task holds it for one change. Tasks only; not the radio owner. */
void os_settings_lock(void);
void os_settings_unlock(void);
#endif
