/* ssh-shell: the application of the SSH server's board stages (docs/designs/ssh.md 11). It starts the SSH service
 * with the session's first input as authorized_keys, then waits, as radio-scan does, until the radio station has
 * finished its serve stage (apps/board/radio.h BOARD_RADIO_STAGE_SERVE) or failed, and finishes with the radio's
 * summary. A host logs in over the board's Wi-Fi while the serve stage keeps the network up; it learns the board's
 * address from the service's announce to ANNOUNCE_PORT (tools/ssh_board.py).
 * It requires the radio device, which grants it the OS radio station. */
#include "sunstone_app.h"
#include "sunstone_ssh.h"

#define ANNOUNCE_PORT 41731u

void ssh_shell_main(const struct ss_grant *grant);
void ssh_shell_init(void);

struct ssh_shell_result {
    uint32_t stage, failed, done, serving;
};
_Static_assert(sizeof(struct ssh_shell_result) == 16, "ssh-shell result size is the --result-bytes of its session");

void ssh_shell_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}
void ssh_shell_main(const struct ss_grant *grant)
{
    if (!grant || !grant->finish_by_us || grant->region_count < 1) ss_fail(2);
    const struct ss_ssh ssh = {.authorized_keys = grant->regions[0].base,
                               .authorized_keys_bytes = grant->regions[0].bytes,
                               .announce = ANNOUNCE_PORT};
    const uint32_t serving = (uint32_t)ss_ssh_serve(&ssh);
    const uint64_t until = grant->finish_by_us;
    struct ss_radio_status status;
    for (;;) {
        if (ss_live() < 0) ss_fail(1);
        ss_progress();
        ss_radio_status(&status);
        if (ss_counter_ticks() / 24 >= until) ss_fail(2);
        if (status.done) break;
        ss_wait_until(until);
    }
    const struct ssh_shell_result result = {status.stage, status.failed, status.done, serving};
    ss_finish(&result, sizeof(result));
}
