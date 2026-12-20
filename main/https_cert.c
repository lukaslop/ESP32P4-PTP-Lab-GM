/* ============================================================================
 *  https_cert.c  --  see https_cert.h
 * ============================================================================ */
#include "https_cert.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_log.h"
#include "nvs.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/ecc.h>
#include <wolfssl/wolfcrypt/random.h>
#include <wolfssl/wolfcrypt/asn_public.h>
#include <wolfssl/wolfcrypt/hash.h>

#if !defined(WOLFSSL_CERT_GEN) || !defined(WOLFSSL_ALT_NAMES) || !defined(WOLFSSL_DER_TO_PEM)
#error "wolfSSL needs WOLFSSL_CERT_GEN, WOLFSSL_ALT_NAMES and WOLFSSL_DER_TO_PEM (project CMakeLists.txt)"
#endif

static const char *TAG = "HTTPS";
static char *s_cert, *s_key;
static char s_fp[112];

static void fingerprint(const char *pem)
{
    byte der[1024];
    int len = wc_CertPemToDer((const byte *)pem, strlen(pem), der, sizeof(der), CERT_TYPE);
    byte h[32];
    if (len <= 0 || wc_Sha256Hash(der, len, h) != 0)
        return;
    size_t o = snprintf(s_fp, sizeof(s_fp), "SHA256 ");
    for (int i = 0; i < 32 && o + 4 < sizeof(s_fp); i++)
        o += snprintf(s_fp + o, sizeof(s_fp) - o, "%s%02X", i ? ":" : "", h[i]);
}

static bool load(void)
{
    nvs_handle_t h;
    if (nvs_open("https", NVS_READONLY, &h) != ESP_OK)
        return false;
    size_t lc = 0, lk = 0;
    bool ok = nvs_get_str(h, "crt", NULL, &lc) == ESP_OK && nvs_get_str(h, "key", NULL, &lk) == ESP_OK;
    if (ok)
    {
        s_cert = malloc(lc);
        s_key = malloc(lk);
        ok = s_cert && s_key && nvs_get_str(h, "crt", s_cert, &lc) == ESP_OK &&
             nvs_get_str(h, "key", s_key, &lk) == ESP_OK;
    }
    nvs_close(h);
    if (!ok)
    {
        free(s_cert);
        free(s_key);
        s_cert = s_key = NULL;
    }
    return ok;
}

/* DER UTCTime / GeneralizedTime element for the validity */
static int der_time(byte *out, time_t t, bool generalized)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    char s[48];
    if (generalized)
        snprintf(s, sizeof(s), "%04d%02d%02d%02d%02d%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                 tm.tm_min, tm.tm_sec);
    else
        snprintf(s, sizeof(s), "%02d%02d%02d%02d%02d%02dZ", tm.tm_year % 100, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                 tm.tm_min, tm.tm_sec);
    size_t l = strlen(s);
    out[0] = generalized ? 0x18 : 0x17;
    out[1] = (byte)l;
    memcpy(out + 2, s, l);
    return (int)l + 2;
}

static bool make(time_t now, const char *cn)
{
    WC_RNG rng;
    ecc_key key;
    Cert *cert = calloc(1, sizeof(Cert));
    byte *der = malloc(1024), *kder = malloc(256);
    char *pem_c = malloc(1500), *pem_k = malloc(400);
    bool ok = false;
    int dl = -1, kl = -1, pl;
    if (!cert || !der || !kder || !pem_c || !pem_k || wc_InitRng(&rng) != 0)
        goto out0;
    if (wc_ecc_init(&key) != 0 || wc_ecc_make_key(&rng, 32, &key) != 0)
        goto out1;
    wc_InitCert(cert);
    strncpy(cert->subject.commonName, cn, CTC_NAME_SIZE - 1);
    strncpy(cert->subject.org, "PTP grandmaster", CTC_NAME_SIZE - 1);
    cert->isCA = 0;
    cert->sigType = CTC_SHA256wECDSA;
    cert->beforeDateSz = der_time(cert->beforeDate, now - 86400, false);
    cert->afterDateSz = der_time(cert->afterDate, now + 20LL * 365 * 86400, true);
    /* self-signed: make the body, then sign it with the same ECC key */
    dl = wc_MakeCert(cert, der, 1024, NULL, &key, &rng);
    if (dl > 0)
        dl = wc_SignCert(cert->bodySz, cert->sigType, der, 1024, NULL, &key, &rng);
    kl = wc_EccKeyToDer(&key, kder, 256);
    if (dl <= 0 || kl <= 0)
    {
        ESP_LOGE(TAG, "certificate generation failed (%d/%d)", dl, kl);
        goto out2;
    }
    pl = wc_DerToPem(der, dl, (byte *)pem_c, 1499, CERT_TYPE);
    if (pl <= 0)
        goto out2;
    pem_c[pl] = '\0';
    pl = wc_DerToPem(kder, kl, (byte *)pem_k, 399, ECC_PRIVATEKEY_TYPE);
    if (pl <= 0)
        goto out2;
    pem_k[pl] = '\0';
    nvs_handle_t h;
    if (nvs_open("https", NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_set_str(h, "crt", pem_c);
        nvs_set_str(h, "key", pem_k);
        nvs_commit(h);
        nvs_close(h);
    }
    s_cert = strdup(pem_c);
    s_key = strdup(pem_k);
    ok = s_cert && s_key;
out2:
    wc_ecc_free(&key);
out1:
    wc_FreeRng(&rng);
out0:
    free(cert);
    free(der);
    free(kder);
    free(pem_c);
    free(pem_k);
    return ok;
}

bool https_cert_get(time_t utc_now, const char *cn, const char **cert_pem, const char **key_pem)
{
    if (!s_cert && !load())
    {
        if (utc_now < 1704067200) /* 2024-01-01: no valid time yet */
            return false;
        ESP_LOGW(TAG, "creating a self-signed certificate for %s", cn);
        if (!make(utc_now, cn))
            return false;
    }
    if (!s_fp[0])
        fingerprint(s_cert);
    *cert_pem = s_cert;
    *key_pem = s_key;
    return true;
}

const char *https_cert_fingerprint(void) { return s_fp; }

void https_cert_reset(void)
{
    nvs_handle_t h;
    if (nvs_open("https", NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW(TAG, "certificate removed, a new one is made at the next start");
}
