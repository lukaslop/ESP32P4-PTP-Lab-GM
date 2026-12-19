/* ============================================================================
 *  https_cert.h  --  self-signed TLS certificate for the HTTPS web UI
 *
 *  ECDSA P-256 key and certificate, made with wolfCrypt on first use and kept
 *  in NVS ("https"). The system clock doesn't run on real time, so the
 *  validity starts at the GNSS time passed in (one day back) and runs for
 *  20 years; without valid time no certificate can be made yet.
 * ============================================================================ */
#ifndef HTTPS_CERT_H
#define HTTPS_CERT_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

/* Load the stored certificate, or make one (needs utc_now > 2024). PEM,
 * NUL-terminated; the buffers stay valid. false: not available (yet). */
bool https_cert_get(time_t utc_now, const char *common_name, const char **cert_pem, const char **key_pem);
/* "SHA256 AB:CD:..." of the certificate (DER), "" before it exists. */
const char *https_cert_fingerprint(void);
/* Forget it: a new one is made at the next start (e.g. after renaming). */
void https_cert_reset(void);

#endif /* HTTPS_CERT_H */
