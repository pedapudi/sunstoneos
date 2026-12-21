#ifndef SUNSTONE_OS_LOCALE_H
#define SUNSTONE_OS_LOCALE_H
#include <stddef.h>
#include <stdint.h>
/* The board's locale, in the POSIX form ll_CC: a language of two or three lowercase letters, an underscore and a territory
 * of two capital letters (en_US, de_DE, ast_ES), or the language alone (en). Hyphenated tags (en-US) and any other case
 * are refused: one setting has one spelling.
 *
 * Today the territory is the only part anything reads: it selects the Wi-Fi regulatory region. Without a territory, or
 * with one the regulatory table does not list, the station only listens: no channel may be assumed to allow a device
 * to initiate radiation (docs/radio-wifi.md). With one, the channels that territory's rules let a device initiate on (not
 * radar channels) are probed for the configured networks, and a scan no longer waits out each one's passive dwell. The
 * language is stored and shown, and nothing reads it yet.
 *
 * The territory therefore selects the radio rules and must be where the board is, not only a language preference: a
 * wrong one makes the board send probe requests on channels where its real territory forbids initiating, which is the
 * device's offence and not the network's.
 *
 * It is one file, /sunstone/locale: the locale and a line end. The storage service's startup pass hands it over, the radio
 * reads it at its first scan of a boot, and the commands `locale` (SSH settings) and `setup locale` (the USB console)
 * write it. The tool of the table (tools/regdomain_table.py) says what the table is. */
#define OS_LOCALE_PATH "/sunstone/locale"
#define OS_LOCALE_TEMP "/sunstone/.locale.tmp"
#define OS_LOCALE_MAX 6   /* eng_US */
/* 1 when the text is a locale in the form above. */
int os_locale_valid(const char *locale);
/* 1 when the locale's territory is one the regulatory table lists, so that the radio may initiate somewhere. */
int os_locale_region_listed(const char *locale);
/* 1 when a device in that territory (two capital letters) may initiate radiation on the 20 MHz channel at that frequency
 * (MHz); 0 when it may not, the channel requires radar detection, or the territory is unknown. */
int os_regdomain_initiating(const char code[2], unsigned frequency);
/* The startup pass hands over the file's bytes; one that does not parse is as if absent. */
void os_locale_load(const uint8_t *file, size_t bytes);
/* 1 and the locale text when one is set. */
int os_locale_get(char locale[OS_LOCALE_MAX + 1]);
/* 1 and the two territory letters when a locale with a territory is set. */
int os_locale_territory(char code[2]);
/* Validate, keep and write the locale; 0 or a negated errno (-EINVAL for text that is not a locale). It waits for the
 * storage service, so not on the radio owner. The radio reads the new territory at its next first scan. */
int os_locale_set(const char *locale);
/* Remove the locale: the station listens only again. 0 or a negated errno. */
int os_locale_clear(void);
#endif
