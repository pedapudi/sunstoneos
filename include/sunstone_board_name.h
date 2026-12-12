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

#endif
