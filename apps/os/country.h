#ifndef SUNSTONE_OS_COUNTRY_H
#define SUNSTONE_OS_COUNTRY_H
#include <stddef.h>
#include <stdint.h>
/* The country the board is in, for its radio. Without one the station only listens: no channel may be assumed to allow
 * a device to initiate radiation (docs/radio-wifi.md). With one, the channels that country's regulatory rules let a
 * device initiate on (not radar channels) are probed for the configured networks, and a scan no longer waits out each
 * one's passive dwell.
 *
 * It is one file, /sunstone/country: two capital letters (ISO 3166-1 alpha-2, or 00 for the world domain) and a line end.
 * The storage service's startup pass hands it over, the radio reads it at its first scan of a boot, and the commands
 * `country XX` (SSH settings and the USB console) write it. A wrong country makes the board send probe requests on
 * channels where its real country forbids initiating, which is the device's offence and not the network's; an
 * unsupported one only costs the scan time. The tool of the table (tools/regdomain_table.py) says what the table is. */
#define OS_COUNTRY_PATH "/sunstone/country"
#define OS_COUNTRY_TEMP "/sunstone/.country.tmp"
/* 1 when the code is two capital letters that the regulatory table lists. */
int os_country_known(const char *code);
/* 1 when a device in that country may initiate radiation on the 20 MHz channel at that frequency (MHz); 0 when it may not,
 * the channel requires radar detection, or the country is unknown. */
int os_regdomain_initiating(const char code[2], unsigned frequency);
/* The startup pass hands over the file's bytes; one that does not parse is as if absent. */
void os_country_load(const uint8_t *file, size_t bytes);
/* 1 and the two letters when a country is set. */
int os_country_get(char code[2]);
/* Validate, keep and write the country; 0 or a negated errno (-EINVAL for a code the table does not list). It waits for
 * the storage service, so not on the radio owner. The radio reads the new country at its next first scan. */
int os_country_set(const char *code);
/* Remove the country: the station listens only again. 0 or a negated errno. */
int os_country_clear(void);
#endif
