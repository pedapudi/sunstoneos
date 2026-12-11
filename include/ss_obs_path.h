#ifndef SUNSTONE_SS_OBS_PATH_H
#define SUNSTONE_SS_OBS_PATH_H
#include <stdint.h>
/* The caller reserves the decimal width of its input and a terminating NUL.
 * Return the terminator so a publisher can append the next path component. */
static inline char *os_obs_append_u64(char *out, uint64_t number)
{
    char reverse[sizeof("18446744073709551615")-1];
    char *end=reverse;
    do {
        *end++=(char)('0'+number%10);
        number/=10;
    } while (number);
    while (end!=reverse) *out++=*--end;
    *out='\0';
    return out;
}
#endif
