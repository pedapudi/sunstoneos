#ifndef SUNSTONE_BOARD_NAME_H
#define SUNSTONE_BOARD_NAME_H

#include <stddef.h>
#include <stdint.h>

#define SS_BOARD_NAME_MAX 63u
#define SS_BOARD_NAME_PATH "/sunstone/name"
/* One label, an optional CRLF and one byte to detect oversized files. */
#define SS_BOARD_NAME_READ_BYTES (SS_BOARD_NAME_MAX + 3u)

int os_board_name_parse(char name[SS_BOARD_NAME_MAX + 1], const uint8_t *line, size_t bytes);
void os_board_name_default(char name[SS_BOARD_NAME_MAX + 1], const uint32_t sid[4]);
/* The board's name: the line of the name file when it holds a valid name, else the default for the radio chip's identity words
 * sid (NULL when they are unknown, then 0). The name that SSH and an application advertise. 1 or 0. */
int os_board_name_choose(char name[SS_BOARD_NAME_MAX + 1], const uint8_t *line, size_t bytes, const uint32_t *sid);

/* The SSH discovery name. NULL requested reads the effective label. A change commits to the mounted card and
 * restarts mDNS name probing. Returns 0 or a negative errno. ENETDOWN means discovery is unavailable,
 * even if a requested name was committed. */
int os_ssh_hostname(char name[SS_BOARD_NAME_MAX + 1], const char *requested);

#endif
