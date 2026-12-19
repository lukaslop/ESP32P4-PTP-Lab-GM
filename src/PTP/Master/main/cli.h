/* ============================================================================
 *  cli.h  --  command line interface (serial console and SSH)
 *
 *  One command table for every transport. A session only provides an output
 *  function; commands print with cli_printf() and never touch stdout
 *  directly, so the same command runs on the serial console (no login) and
 *  over SSH (admin login, see cli_ssh.c).
 *
 *  Commands are registered in groups with cli_register(): the generic ones
 *  (help, config, log, exit) live in cli.c, the ones that need the timing
 *  core's state (status, gnss, ptp, net, reboot, ...) in cli_cmds.h, which
 *  is part of main.c's translation unit.
 * ============================================================================ */
#ifndef CLI_H
#define CLI_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cli_session cli_session_t;
struct cli_session
{
    void (*write)(cli_session_t *s, const char *data, size_t len);
    void *ctx;
    const char *origin; /* "serial" or "ssh <ip>" for logs */
    bool remote;        /* network session */
    bool exit;          /* set by "exit" */
};

typedef int (*cli_fn_t)(cli_session_t *s, int argc, char **argv);

typedef struct
{
    const char *name;
    /* One line per form of the command: "<arguments>\t<description>", lines
     * separated by \n. The first line is the command without arguments (or
     * its main form) and doubles as the short description. Shown by help. */
    const char *usage;
    cli_fn_t fn;
} cli_cmd_t;

void cli_register(const cli_cmd_t *cmds, size_t n);
void cli_printf(cli_session_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void cli_puts(cli_session_t *s, const char *str);

/* Parse (quotes and backslash escapes like a shell) and run one line.
 * Modifies line. */
void cli_exec(cli_session_t *s, char *line);

/* Banner shown at the start of an interactive session. */
void cli_banner(cli_session_t *s);

/* Serial console REPL on the console UART (no login). */
void cli_serial_start(void);

/* Log level from the setting log.level (call at boot and on change). */
void cli_apply_log_level(void);

#ifdef __cplusplus
}
#endif

#endif /* CLI_H */
