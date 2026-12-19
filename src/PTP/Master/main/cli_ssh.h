/* ============================================================================
 *  cli_ssh.h  --  SSH access to the CLI (wolfSSH, port 22)
 *
 *  Login: the admin credential of the web settings / OTA (settings.h,
 *  password only, user name as configured, default "admin"). Host key: ECDSA
 *  P-256, generated on first start and kept in NVS. Interactive shell and
 *  single commands ("ssh admin@unit status") both work.
 *
 *  wolfSSH/wolfSSL are GPLv3 (or commercially licensed): firmware binaries
 *  that contain them are distributed under the GPL.
 * ============================================================================ */
#ifndef CLI_SSH_H
#define CLI_SSH_H

#include "cli.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the listener (no-op when ssh.enable is off). Call once networking
 * is initialised. */
void cli_ssh_start(void);

/* "ssh" command: host key fingerprint, active sessions. */
int cmd_ssh(cli_session_t *s, int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif /* CLI_SSH_H */
