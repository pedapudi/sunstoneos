/* The board's country and the regulatory table behind it (apps/os/country.h). */
#include "country.h"
#include "storage.h"
#include <errno.h>
#include <stdatomic.h>
#include <string.h>

#include "regdomain-table.h"

static char country[2];
static atomic_int country_set;

/* Two capital letters, or 00, the database's name for the world domain. */
static int capitals(const char *code)
{
    return (code[0] >= 'A' && code[0] <= 'Z' && code[1] >= 'A' && code[1] <= 'Z') || (code[0] == '0' && code[1] == '0');
}
static int find(const char code[2])
{
    for (size_t i = 0; i < sizeof os_regdomain_table / sizeof *os_regdomain_table; ++i)
        if (os_regdomain_table[i].code[0] == code[0] && os_regdomain_table[i].code[1] == code[1]) return (int)i;
    return -1;
}
int os_country_known(const char *code) { return code && capitals(code) && !code[2] && find(code) >= 0; }
int os_regdomain_initiating(const char code[2], unsigned frequency)
{
    const int row = capitals(code) ? find(code) : -1;
    if (row < 0) return 0;
    for (unsigned bit = 0; bit < sizeof os_regdomain_frequency / sizeof *os_regdomain_frequency; ++bit)
        if (os_regdomain_frequency[bit] == frequency) return (int)(os_regdomain_table[row].mask >> bit & 1u);
    return 0;
}

void os_country_load(const uint8_t *file, size_t bytes)
{
    char code[3] = {0};
    if (bytes >= 2) { code[0] = (char)file[0]; code[1] = (char)file[1]; }
    if (bytes < 2 || bytes > 3 || (bytes == 3 && file[2] != '\n') || !os_country_known(code)) return;
    memcpy(country, code, 2);
    atomic_store_explicit(&country_set, 1, memory_order_release);
}
int os_country_get(char code[2])
{
    if (!atomic_load_explicit(&country_set, memory_order_acquire)) return 0;
    memcpy(code, country, 2);
    return 1;
}

static int directory(void)
{
    const long rc = os_storage_settings_file_call(&(struct ssh_file_request){.op = SSH_FILE_MKDIR, .path = "/sunstone"});
    return rc == -EEXIST ? 0 : (int)rc;
}
int os_country_set(const char *code)
{
    if (!os_country_known(code)) return -EINVAL;
    /* The card is written only when the country changes: a file holds it already, from the startup pass or an earlier set. */
    if (atomic_load_explicit(&country_set, memory_order_acquire) && !memcmp(country, code, 2)) return 0;
    int rc = directory();
    if (!rc) {
        const char line[3] = {code[0], code[1], '\n'};
        rc = os_storage_file_replace(OS_COUNTRY_PATH, OS_COUNTRY_TEMP, line, sizeof line);
    }
    if (rc) return rc;
    memcpy(country, code, 2);
    atomic_store_explicit(&country_set, 1, memory_order_release);
    return 0;
}
int os_country_clear(void)
{
    const long rc = os_storage_settings_file_call(&(struct ssh_file_request){.op = SSH_FILE_REMOVE, .path = OS_COUNTRY_PATH});
    if (rc && rc != -ENOENT) return (int)rc;
    atomic_store_explicit(&country_set, 0, memory_order_release);
    return 0;
}
