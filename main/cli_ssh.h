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
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the listener (no-op when ssh.enable is off). Call once networking
 * is initialised. */
void cli_ssh_start(void);

/* "ssh" command: host key, login methods, sessions, key management. */
int cmd_ssh(cli_session_t *s, int argc, char **argv);

/* Authorized public keys (also used by the web settings page). */
int cli_ssh_key_count(void);
esp_err_t cli_ssh_key_add(const char *line, char *err, size_t errlen);
esp_err_t cli_ssh_key_del(int idx, char *err, size_t errlen); /* 1-based */
/* {"enabled","running","port","host_key","password_auth","user","keys":[...]} */
size_t cli_ssh_json(char *out, size_t n);
/* Settings export/import: the authorized keys as authorized_keys text (one
 * key per line). Import only adds keys that aren't there yet; returns the
 * number added or -1 (err filled). */
size_t cli_ssh_keys_text(char *out, size_t n);
int cli_ssh_keys_import(const char *text, char *err, size_t errlen);
/* Export JSON of settings_export_json() plus "ssh.authorized_keys". */
size_t cli_export_json(char *out, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* CLI_SSH_H */
