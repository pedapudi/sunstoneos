/* SPDX-License-Identifier: Apache-2.0 */
/* The USB set-up command against a volume in memory: the files it writes, what it keeps, and whom it refuses. */
#include "FreeRTOS.h"
#include "task.h"
#include <stdio.h>
#include <stdlib.h>
/* The network answers at once here. */
#ifndef portMAX_DELAY
#define portMAX_DELAY UINT32_MAX
#endif
#undef ulTaskNotifyTake
#define ulTaskNotifyTake(clear, ticks) (abort(), 0u)
#include "../apps/os/console-setup.c"
#include "../apps/os/hostname.c"
#include "../apps/os/wifi-card-format.c"
#include <assert.h>
#include <stdlib.h>

struct ssh_cmd { int argc; const char *argv[6]; char out[200]; };
static struct { char path[80]; uint8_t data[KEYS_MAX]; size_t bytes; } files[4];
static int writes, usb = 1, joined = 1;
static char live_name[64];

int ssh_cmd_argc(const struct ssh_cmd *c) { return c->argc; }
const char *ssh_cmd_arg(const struct ssh_cmd *c, int i) { return i < c->argc ? c->argv[i] : NULL; }
struct ssh_server *ssh_cmd_server(const struct ssh_cmd *c) { (void)c; return NULL; }
size_t ssh_cmd_write(struct ssh_cmd *c, const void *d, size_t n) { assert(n < sizeof c->out); memcpy(c->out, d, n); c->out[n] = 0; return n; }
size_t ssh_cmd_write_err(struct ssh_cmd *c, const void *d, size_t n) { return ssh_cmd_write(c, d, n); }
int ssh_cmd_usage(struct ssh_cmd *c) { return ssh_cmd_write(c, "usage: setup\n", 13) ? 2 : -1; }
int os_console_server(const struct ssh_server *s) { (void)s; return usb; }
void *sunstone_net_memory(size_t n) { return malloc(n); }
void sunstone_net_memory_release(void *p) { free(p); }
int pbkdf2_sha1(const char *p, const uint8_t *s, size_t n, int i, uint8_t *b, size_t l)
{ (void)p; (void)s; (void)n; (void)i; (void)b; (void)l; abort(); } /* the host sends the derived key */
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return NULL; }

static int find(const char *path)
{
    for (int i = 0; i < 4; ++i) if (!strcmp(files[i].path, path)) return i;
    return -1;
}
long os_storage_settings_file_call(struct ssh_file_request *r)
{
    if (r->op == SSH_FILE_MKDIR) return !strcmp(r->path, "/sunstone") ? -EEXIST : 0;
    if (r->op == SSH_FILE_OPEN) return find(r->path) < 0 ? -ENOENT : find(r->path);
    if (r->op == SSH_FILE_CLOSE) return 0;
    assert(r->op == SSH_FILE_READ);
    const size_t n = files[r->fd].bytes < r->bytes ? files[r->fd].bytes : r->bytes;
    memcpy(r->data, files[r->fd].data, n);
    return (long)n;
}
int os_storage_file_replace(const char *path, const char *temp, const void *data, size_t bytes)
{
    assert(strcmp(path, temp) && bytes <= KEYS_MAX);
    int i = find(path);
    if (i < 0) i = find("");
    strcpy(files[i].path, path);
    memcpy(files[i].data, data, files[i].bytes = bytes);
    ++writes;
    return 0;
}
static int locked;
void os_settings_lock(void) { assert(!locked); locked = 1; }
void os_settings_unlock(void) { assert(locked); locked = 0; }
long os_storage_file_call(struct ssh_file_request *r)
{
    assert(locked && r->op == SSH_FILE_STAT && !strcmp(r->path, "/sunstone"));
    return 0;
}
int sunstone_net_call_lend(void) { return 0; }
void sunstone_net_call_lend_end(int lent) { assert(!lent); }
int sunstone_net_call_post(struct sunstone_net_call *c)
{
    if (c->op == SUNSTONE_NET_CALL_SSH_HOSTNAME) {
        assert(locked && find(SS_BOARD_NAME_PATH) >= 0);
        if (!joined) return 0;
        strcpy(c->hostname, c->name);
        strcpy(live_name, c->name);
    } else assert(c->op == SUNSTONE_NET_CALL_WIFI_UPDATE && !strcmp(c->wifi_update->name, "home"));
    c->result = joined;
    atomic_store(&c->state, SUNSTONE_NET_CALL_DONE);
    return 1;
}
static char live_locale[8];
int os_locale_set(const char *code)
{
    if (strcmp(code, "en_US") && strcmp(code, "de_DE")) return -EINVAL;   /* the parser's own answer is checked with it */
    strcpy(live_locale, code);
    return 0;
}
int os_locale_clear(void) { live_locale[0] = 0; return 0; }
int os_locale_region_listed(const char *text) { return !strcmp(text, "en_US"); }

static int run(const char *a, const char *b, const char *c, const char *d, const char *out)
{
    struct ssh_cmd cmd = {.argv = {"setup", a, b, c, d}};
    while (cmd.argc < 5 && cmd.argv[cmd.argc]) ++cmd.argc;
    const int status = os_console_setup(&cmd);
    assert(strstr(cmd.out, out));
    return status;
}

int main(void)
{
    static const char pmk[] = "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e";
    static const char one[] = KEY_START "1111111111111111111111111111111111111111111";
    static const char two[] = KEY_START "2222222222222222222222222222222222222222222";

    usb = 0;                       /* over SSH */
    assert(run("name", "board", NULL, NULL, "only over the USB cable") && !writes);
    usb = 1;
    assert(!run("wifi", "home", "Home network", pmk, "saved\n"));
    const int network = find("/sunstone/wifi/home");
    assert(files[network].bytes == OS_WIFI_CARD_BYTES && !memcmp(files[network].data + 32, "Home network", 13) &&
           files[network].data[64] == 0xf4 && files[network].data[95] == 0x2e);
    joined = 0;
    assert(!run("wifi", "home", "Home network", pmk, "when the network starts"));
    assert(run("wifi", "../x", "Home network", pmk, "usage") && run("wifi", "home", "Home", "short", "usage"));

    /* A key joins the ones that are there, once, also after a last line with no end. */
    strcpy(files[find("")].path, KEYS_PATH);
    const int keys = find(KEYS_PATH);
    files[keys].bytes = strlen(strcpy((char *)files[keys].data, "ssh-ed25519 OLD me"));
    assert(!run("key", KEY_TYPE, one, NULL, "saved\n") && !run("key", KEY_TYPE, two, NULL, "saved\n"));
    writes = 0;
    assert(!run("key", KEY_TYPE, one, NULL, "saved\n") && !writes);
    char expected[400];
    snprintf(expected, sizeof expected, "ssh-ed25519 OLD me\nssh-ed25519 %s\nssh-ed25519 %s\n", one, two);
    assert(files[keys].bytes == strlen(expected) && !memcmp(files[keys].data, expected, strlen(expected)));
    assert(run("key", "ssh-rsa", one, NULL, "usage") && run("key", KEY_TYPE, "short", NULL, "usage"));
    files[keys].bytes = KEYS_MAX;
    assert(run("key", KEY_TYPE, KEY_START "3333333333333333333333333333333333333333333", NULL, "could not be written"));

    assert(!run("name", "lab", NULL, NULL, "when the network starts") && !*live_name && !locked);
    const int name = find(SS_BOARD_NAME_PATH);
    assert(files[name].bytes == 4 && !memcmp(files[name].data, "lab\n", 4));
    joined = 1;
    assert(!run("name", "kitchen", NULL, NULL, "saved\n") && !strcmp(live_name, "kitchen"));
    /* The locale: a valid one is kept, a refused one gets the usage line, none removes it, and SSH is refused. */
    assert(!run("locale", "en_US", NULL, NULL, "its territory sets the Wi-Fi rules, so it must be where the board is") && !strcmp(live_locale, "en_US"));
    assert(run("locale", "en-US", NULL, NULL, "usage") && !strcmp(live_locale, "en_US"));
    assert(!run("locale", "none", NULL, NULL, "names no listed territory, so Wi-Fi stays listen-only") && !live_locale[0]);
    usb = 0;
    assert(run("locale", "de_DE", NULL, NULL, "only over the USB cable") && !live_locale[0]);
    usb = 1;
    puts("PASS USB set-up: network, login key and name are saved; a key is added once; SSH is refused");
    return 0;
}
