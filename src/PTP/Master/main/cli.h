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
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cli_session cli_session_t;
struct cli_session
{
    void (*write)(cli_session_t *s, const char *data, size_t len);
    /* Wait up to timeout_ms for one input byte: the byte (0..255), -1 on
     * timeout, -2 if the session is gone. NULL: no input while a command
     * runs (serial console). */
    int (*poll_input)(cli_session_t *s, int timeout_ms);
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

/* Copy every log line into a RAM ring buffer for 'log show' / 'log follow'
 * (output to the serial console is unchanged). Call first thing at boot. */
void cli_log_capture_start(void);
/* Read the log ring from *pos on (byte position since boot; 0 = oldest
 * still kept): up to n-1 bytes, NUL-terminated. *lost = bytes overwritten
 * before they could be read. Returns the byte count. */
size_t cli_log_read(uint32_t *pos, char *out, size_t n, uint32_t *lost);
uint32_t cli_log_head(void);
/* Temporary log level (until reboot); -1 = back to the setting log.level. */
bool cli_log_set_level(int level);
const char *cli_log_level_name(int level);

#ifdef __cplusplus
}
#endif

/* The SSH client's address of a session (ACL lockout check); NULL on the
 * serial console. ssp: storage for the result. */
struct sockaddr;
struct sockaddr_storage;
const struct sockaddr *cli_peer_sa(cli_session_t *s, struct sockaddr_storage *ssp);

#endif /* CLI_H */
