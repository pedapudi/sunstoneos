#ifndef SUNSTONE_OS_CONSOLE_H
#define SUNSTONE_OS_CONSOLE_H
/* The USB0 console (apps/os/console.c), in every image: the start list starts it (apps/os/os-services.h),
 * and the USB0 owner calls the rest. */
#include <stddef.h>
#include <stdint.h>
struct a733_pin_handoff;
int os_console_start(void);
int os_console_pins(struct a733_pin_handoff *pins);
/* 1 for the console's task: it runs at EL1, as the SSH service's task that runs the same commands does, since the
 * engine's memory (sunstone_net_memory) and the registry's owner memory are mapped for EL1 only. */
/* Starts LINE: 1 once started, 0 while the console ends the command before it (call again after the next wake),
 * -1 when the console is not running or the line has no bytes or too many. */
int os_console_begin(const char *line, size_t bytes);
/* Takes up to CAP bytes of output into OUT, *TAKEN of them: -1 while the command runs or output remains, else its exit
 * status, once, after which the console is idle. */
int os_console_output(uint8_t *out, size_t cap, size_t *taken);
/* The host asked for the running command's output; a command whose host stops asking ends (apps/os/console.c). */
void os_console_asked(void);
/* Ends the command, if any, and drops its output. */
void os_console_end(void);
struct ssh_server;
/* 1 for the console's own command server: a command learns its transport. */
int os_console_server(const struct ssh_server *server);
/* The setup command, for the console only (apps/os/console-setup.c). */
struct ssh_cmd;
int os_console_setup(struct ssh_cmd *cmd);
/* 1 while no command runs and no reply is held: the host has taken the last command's status. */
int os_console_idle(void);
#endif
