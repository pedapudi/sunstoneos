/* Host test of the shell's `wifi save NAME` (apps/os/ssh-wifi-settings.c) against `wifi join` and `card init`.
 *
 * The shell runs as on the board, over a fake SSH run and a fake card. The credential receiver
 * (apps/os/wifi_credential.c) and the card format (apps/os/wifi-card-format.c) are the real ones, with the delivered
 * record's slot a host array. The fake storage worker's os_storage_wifi_save does what apps/os/storage.c replace_job
 * does: it encodes the delivered record with os_wifi_delivered_card_record and writes the bytes as the file.
 *
 * checks/wifi-shell-format.py supplies the runner's records (tools/wifi-credential.py board_record) for fixture
 * networks. Each case checks that the saved file equals what `wifi join` writes for the same SSID and secret and what
 * `card init` writes (the runner's record and a zero priority), that the command prints nothing, and that a session
 * without a delivered record is refused with one fixed line and no file. Nothing here prints a byte of a record. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile uint8_t slot[256];
#define SS_WIFI_CREDENTIAL_BASE (slot)
#include "../apps/os/wifi_credential.c"
#include "../apps/os/ssh-wifi-settings.c"

void forced_memzero(void *base, size_t size)
{
    volatile unsigned char *p = base;
    while (size--) *p++ = 0;
}

/* The SSH run: output collected, input from a string that then ends. */
static char output[512];
static size_t output_bytes;
static const char *input;
unsigned ss_ssh_state(const struct ss_ssh_run *run) { (void)run; return input && *input ? 0 : SS_SSH_INPUT_ENDED; }
size_t ss_ssh_write(struct ss_ssh_run *run, const void *data, size_t bytes)
{
    (void)run;
    if (bytes >= sizeof output - output_bytes) exit(3);
    memcpy(output + output_bytes, data, bytes);
    output_bytes += bytes;
    return bytes;
}
size_t ss_ssh_read(struct ss_ssh_run *run, void *data, size_t bytes)
{
    (void)run;
    if (!bytes || !input || !*input) return 0;
    *(char *)data = *input++;
    return 1;
}
int ss_ssh_wait(struct ss_ssh_run *run, unsigned events, uint64_t until) { (void)run; (void)events; (void)until; return 1; }
bool ss_ssh_terminal(const struct ss_ssh_run *run) { (void)run; return false; }
int ss_memory_acquire(uint64_t bytes, unsigned access, void **memory) { (void)bytes; (void)access; *memory = NULL; return -1; }
int ss_memory_release(void *memory) { (void)memory; return 0; }
/* The radio applies `wifi join`'s update at once. */
int sunstone_net_call_post(struct sunstone_net_call *call)
{
    call->result = 1;
    atomic_store_explicit(&call->state, SUNSTONE_NET_CALL_DONE, memory_order_release);
    return 1;
}

/* The card: one file at a time is enough, each kept with its path. */
static char file_path[64];
static uint8_t file[OS_WIFI_CARD_BYTES + 1];
static size_t file_bytes;
static unsigned writes;
long os_storage_settings_file_call(struct ssh_file_request *r)
{
    if (r->op == SSH_FILE_MKDIR) return -EEXIST;
    exit(4);
}
static int store(const char *path, const char *temp, const void *data, size_t bytes)
{
    if (strcmp(temp, "/sunstone/wifi/.new") || bytes > sizeof file || strlen(path) >= sizeof file_path) exit(5);
    snprintf(file_path, sizeof file_path, "%s", path);
    memcpy(file, data, bytes);
    file_bytes = bytes;
    ++writes;
    return 0;
}
int os_storage_file_replace(const char *path, const char *temp, const void *data, size_t bytes)
{
    return store(path, temp, data, bytes);
}
int os_storage_wifi_save(const char *path, const char *temp)
{
    uint8_t record[OS_WIFI_CARD_BYTES];
    int rc = os_wifi_delivered_card_record(record);
    if (!rc) rc = store(path, temp, record, sizeof record);
    forced_memzero(record, sizeof record);
    return rc;
}

#define CHECK(cond, text) do { if (!(cond)) { puts("FAIL " text); return 1; } } while (0)
static int command(const char *const *argv, int argc, const char *stdin_text)
{
    output_bytes = 0;
    input = stdin_text;
    int status = shell_wifi(NULL, argc, argv, UINT64_MAX);
    output[output_bytes] = 0;
    return status;
}
static void read_file(const char *path, void *out, size_t n)
{
    FILE *f = fopen(path, "rb");
    if (!f || fread(out, 1, n, f) != n) { puts("FAIL unreadable fixture"); exit(2); }
    fclose(f);
}
static void deliver(const uint8_t *record) { for (unsigned i = 0; i < 256; ++i) slot[i] = record[i]; }
static const char refusal[] = "No delivered Wi-Fi network to save.\n";
static const char *const save_bench[] = {"wifi", "save", "bench"};

/* One network: the runner's record with the password and without it. The saved file must equal `wifi join`'s for the
 * passphrase and for the 64-digit PSK, and the card init file: the record and a zero priority. */
static int network(const char *records, const char *ssid, const char *password, const char *psk_hex)
{
    uint8_t delivered[2][256], card[OS_WIFI_CARD_BYTES] = {0}, joined[OS_WIFI_CARD_BYTES];
    read_file(records, delivered, sizeof delivered);
    for (unsigned form = 0; form < 2; ++form) {
        const char *join[] = {"wifi", "join", "other", ssid};
        char line[80];
        snprintf(line, sizeof line, "%s\n", form ? psk_hex : password);
        writes = 0;
        CHECK(command(join, 4, line) == 0 && writes == 1 && file_bytes == OS_WIFI_CARD_BYTES, "join");
        CHECK(!strcmp(file_path, "/sunstone/wifi/other"), "join path");
        memcpy(joined, file, sizeof joined);
        deliver(delivered[form]);
        writes = 0;
        CHECK(command(save_bench, 3, NULL) == 0, "save status");
        CHECK(output_bytes == 0, "save printed");
        CHECK(writes == 1 && file_bytes == OS_WIFI_CARD_BYTES && !strcmp(file_path, "/sunstone/wifi/bench"), "save file");
        CHECK(!memcmp(file, joined, sizeof joined), "save differs from join");
        memcpy(card, delivered[form], 256);
        CHECK(!memcmp(file, card, sizeof card), "save differs from card init");
        /* The slot still holds the runner's record: saving reads it and leaves it. */
        CHECK(!memcmp((const uint8_t *)(uintptr_t)slot, delivered[form], 256), "slot changed");
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 9) return 2;
    /* No delivered record: refused with the one line, no file. */
    writes = 0;
    CHECK(command(save_bench, 3, NULL) == 1 && output_bytes == sizeof refusal - 1 && !memcmp(output, refusal, output_bytes) &&
          !writes, "empty slot");
    /* A malformed upload: the generic failure, no file. */
    slot[0] = 'X';
    CHECK(command(save_bench, 3, NULL) == 1 && !writes && output_bytes &&
          !strcmp(output, "Wi-Fi settings operation failed.\n"), "malformed");
    if (network(argv[1], argv[2], argv[3], argv[4]) || network(argv[5], argv[6], argv[7], argv[8])) return 1;
    /* A card network installed over the delivered one (wifi join of the same network, or the card's selection): the
     * slot is valid but no longer the runner's, so save refuses. */
    uint8_t other[256];
    memcpy(other, (const uint8_t *)(uintptr_t)slot, sizeof other);
    os_wifi_record_install(other);
    writes = 0;
    CHECK(command(save_bench, 3, NULL) == 1 && !writes && !strcmp(output, refusal), "installed");
    /* And after the session's wipe. */
    os_wifi_credential_wipe();
    CHECK(command(save_bench, 3, NULL) == 1 && !writes && !strcmp(output, refusal), "wiped");
    /* The usage line names save. */
    const char *const bare[] = {"wifi", "save"};
    CHECK(command(bare, 2, NULL) == 2 && strstr(output, "save NAME"), "usage");
    puts("PASS");
    return 0;
}
