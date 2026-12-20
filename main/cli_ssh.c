/* ============================================================================
 *  cli_ssh.c  --  SSH server for the CLI (wolfSSH), see cli_ssh.h
 * ============================================================================ */
#include "cli_ssh.h"
#include "settings.h"

#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "lwip/sockets.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/ecc.h>
#include <wolfssl/wolfcrypt/random.h>
#include <wolfssl/wolfcrypt/sha256.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/asn_public.h>
#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssh/ssh.h>
#include <wolfssh/version.h>
#include "freertos/semphr.h"

/* Client key types for public key login (see CMakeLists.txt) */
#if !defined(HAVE_ED25519) || !defined(WOLFSSL_ED25519_STREAMING_VERIFY)
#error "wolfSSL without Ed25519 streaming verify: SSH Ed25519 client keys would not work"
#endif

static const char *TAG = "SSH";

#define SSH_PORT 22
#define SSH_MAX_SESSIONS 2
#define SSH_SESSION_STACK 24576 /* ML-KEM key exchange left only ~2 KB of 16 KB */
#define SSH_AUTH_TIMEOUT_S 60      /* to log in */
#define SSH_IDLE_TIMEOUT_S (15 * 60) /* interactive session without input */
#define SSH_MAX_AUTH_FAILS 3
#define SSH_LINE_MAX 384
#define SSH_HIST 8
#define SSH_MAX_KEYS 8
#define SSH_KEY_BLOB_MAX 192

static WOLFSSH_CTX *s_ctx;
static char s_fingerprint[64] = "-";
static atomic_int s_sessions;
static volatile int s_last_stack_free = -1; /* stack headroom of the last finished session, bytes */
static char s_peers[SSH_MAX_SESSIONS][48];
static portMUX_TYPE s_peer_lock = portMUX_INITIALIZER_UNLOCKED;

typedef struct
{
    int fd;
    int slot;
    WOLFSSH *ssh;
    cli_session_t cli;
    char peer[48];
    int auth_fails;
    char origin[56];
    /* line editor */
    char line[SSH_LINE_MAX];
    int len;
    char hist[SSH_HIST][SSH_LINE_MAX];
    int hist_n, hist_pos;
    int esc; /* 0 none, 1 ESC, 2 ESC [ */
    bool last_cr;
} ssh_sess_t;

/* ── Host key ───────────────────────────────────────────────────────────── */
static const char k_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void b64_nopad(const uint8_t *in, size_t len, char *out, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < len && o + 4 < n; i += 3) /* up to 4 chars + NUL */
    {
        uint32_t v = in[i] << 16 | (i + 1 < len ? in[i + 1] << 8 : 0) | (i + 2 < len ? in[i + 2] : 0);
        out[o++] = k_b64[(v >> 18) & 63];
        out[o++] = k_b64[(v >> 12) & 63];
        if (i + 1 < len)
            out[o++] = k_b64[(v >> 6) & 63];
        if (i + 2 < len)
            out[o++] = k_b64[v & 63];
    }
    out[o] = '\0';
}

static void put_str(uint8_t *b, size_t *o, const void *d, uint32_t n)
{
    b[(*o)++] = n >> 24;
    b[(*o)++] = n >> 16;
    b[(*o)++] = n >> 8;
    b[(*o)++] = n;
    memcpy(b + *o, d, n);
    *o += n;
}

/* SHA256 fingerprint of the ecdsa-sha2-nistp256 public key blob, like
 * ssh-keygen -l prints it. */
static void compute_fingerprint(const uint8_t *der, word32 der_len)
{
    ecc_key key;
    word32 idx = 0;
    uint8_t pub[72], blob[128], hash[32];
    word32 pub_len = sizeof(pub);
    if (wc_ecc_init(&key) != 0)
        return;
    if (wc_EccPrivateKeyDecode(der, &idx, &key, der_len) == 0 && wc_ecc_export_x963(&key, pub, &pub_len) == 0)
    {
        size_t o = 0;
        put_str(blob, &o, "ecdsa-sha2-nistp256", 19);
        put_str(blob, &o, "nistp256", 8);
        put_str(blob, &o, pub, pub_len);
        if (wc_Sha256Hash(blob, o, hash) == 0)
        {
            strcpy(s_fingerprint, "SHA256:");
            b64_nopad(hash, sizeof(hash), s_fingerprint + 7, sizeof(s_fingerprint) - 7);
        }
    }
    wc_ecc_free(&key);
}

static int hostkey_get(uint8_t *der, size_t cap)
{
    nvs_handle_t h;
    size_t len = cap;
    if (nvs_open("ssh", NVS_READWRITE, &h) != ESP_OK)
        return -1;
    if (nvs_get_blob(h, "hostkey", der, &len) == ESP_OK && len > 0)
    {
        nvs_close(h);
        return (int)len;
    }
    /* First start: generate an ECDSA P-256 host key. */
    ESP_LOGW(TAG, "generating SSH host key");
    WC_RNG rng;
    ecc_key key;
    int n = -1;
    if (wc_InitRng(&rng) == 0)
    {
        if (wc_ecc_init(&key) == 0)
        {
            if (wc_ecc_make_key(&rng, 32, &key) == 0)
                n = wc_EccKeyToDer(&key, der, cap);
            wc_ecc_free(&key);
        }
        wc_FreeRng(&rng);
    }
    if (n > 0 && (nvs_set_blob(h, "hostkey", der, n) != ESP_OK || nvs_commit(h) != ESP_OK))
        ESP_LOGE(TAG, "could not store the host key: it changes at every boot");
    nvs_close(h);
    return n;
}

/* ── Authorized public keys ─────────────────────────────────────────────── *
 * authorized_keys lines ("type base64 [comment]", no options), kept in NVS
 * ssh/authkeys as text. Ed25519 and ECDSA P-256/384/521; this wolfSSH build
 * has no RSA. */
typedef struct
{
    char type[24];
    uint8_t blob[SSH_KEY_BLOB_MAX];
    uint16_t blob_len;
    char comment[48];
    char fp[52]; /* SHA256:... */
} ssh_key_t;

static ssh_key_t s_keys[SSH_MAX_KEYS];
static int s_nkeys;
static SemaphoreHandle_t s_key_mtx;

static const char *const k_key_types[] = {"ssh-ed25519", "ecdsa-sha2-nistp256", "ecdsa-sha2-nistp384",
                                          "ecdsa-sha2-nistp521"};

static void blob_fingerprint(const uint8_t *blob, size_t len, char *out, size_t n)
{
    uint8_t hash[32];
    snprintf(out, n, "SHA256:?");
    if (wc_Sha256Hash(blob, len, hash) == 0 && n > 8)
    {
        strcpy(out, "SHA256:");
        b64_nopad(hash, sizeof(hash), out + 7, n - 7);
    }
}

static bool parse_key_line(const char *line, ssh_key_t *k, char *err, size_t errlen)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", line);
    char *save = NULL;
    char *type = strtok_r(buf, " \t\r\n", &save);
    char *b64 = strtok_r(NULL, " \t\r\n", &save);
    char *comment = strtok_r(NULL, "\r\n", &save);
    if (!type || !b64)
    {
        snprintf(err, errlen, "expected \"<type> <base64> [comment]\" (one line of authorized_keys / id_*.pub)");
        return false;
    }
    if (!strncmp(type, "ssh-rsa", 7) || !strncmp(type, "rsa-", 4))
    {
        snprintf(err, errlen, "RSA keys are not supported here; use an Ed25519 or ECDSA key (ssh-keygen -t ed25519)");
        return false;
    }
    bool known = false;
    for (size_t i = 0; i < sizeof(k_key_types) / sizeof(k_key_types[0]); i++)
        known |= !strcmp(type, k_key_types[i]);
    if (!known)
    {
        snprintf(err, errlen, "unsupported key type '%s' (ssh-ed25519, ecdsa-sha2-nistp256/384/521)", type);
        return false;
    }
    memset(k, 0, sizeof(*k));
    word32 bl = sizeof(k->blob);
    if (Base64_Decode((const byte *)b64, strlen(b64), k->blob, &bl) != 0 || bl < 4)
    {
        snprintf(err, errlen, "key data is not valid base64");
        return false;
    }
    /* the blob starts with its own type name, which must match */
    uint32_t tl = (uint32_t)k->blob[0] << 24 | k->blob[1] << 16 | k->blob[2] << 8 | k->blob[3];
    if (tl != strlen(type) || 4 + tl > bl || memcmp(k->blob + 4, type, tl))
    {
        snprintf(err, errlen, "key data does not match its type '%s'", type);
        return false;
    }
    k->blob_len = bl;
    snprintf(k->type, sizeof(k->type), "%s", type);
    if (comment)
    {
        while (*comment == ' ' || *comment == '\t')
            comment++;
        size_t o = 0;
        for (const char *c = comment; *c && o < sizeof(k->comment) - 1; c++)
            if (*c >= 0x20 && *c < 0x7f && *c != '"' && *c != '\\')
                k->comment[o++] = *c;
        while (o > 0 && (k->comment[o - 1] == ' ' || k->comment[o - 1] == '\t'))
            k->comment[--o] = '\0';
    }
    blob_fingerprint(k->blob, k->blob_len, k->fp, sizeof(k->fp));
    return true;
}

static void keys_save(void) /* s_key_mtx held */
{
    size_t cap = SSH_MAX_KEYS * 360 + 1, o = 0;
    char *txt = malloc(cap);
    if (!txt)
        return;
    txt[0] = '\0';
    for (int i = 0; i < s_nkeys; i++)
    {
        char b64[300];
        word32 bl = sizeof(b64);
        if (Base64_Encode_NoNl(s_keys[i].blob, s_keys[i].blob_len, (byte *)b64, &bl) != 0)
            continue;
        b64[bl] = '\0';
        o += snprintf(txt + o, cap - o, "%s %s %s\n", s_keys[i].type, b64, s_keys[i].comment);
    }
    nvs_handle_t h;
    if (nvs_open("ssh", NVS_READWRITE, &h) == ESP_OK)
    {
        if (s_nkeys)
            nvs_set_str(h, "authkeys", txt);
        else
            nvs_erase_key(h, "authkeys");
        nvs_commit(h);
        nvs_close(h);
    }
    free(txt);
}

static void keys_load(void)
{
    if (!s_key_mtx)
        s_key_mtx = xSemaphoreCreateMutex();
    nvs_handle_t h;
    size_t len = 0;
    if (nvs_open("ssh", NVS_READONLY, &h) != ESP_OK)
        return;
    if (nvs_get_str(h, "authkeys", NULL, &len) == ESP_OK && len > 1)
    {
        char *txt = malloc(len);
        if (txt && nvs_get_str(h, "authkeys", txt, &len) == ESP_OK)
        {
            char *save = NULL, err[128];
            for (char *l = strtok_r(txt, "\n", &save); l && s_nkeys < SSH_MAX_KEYS; l = strtok_r(NULL, "\n", &save))
                if (parse_key_line(l, &s_keys[s_nkeys], err, sizeof(err)))
                    s_nkeys++;
                else
                    ESP_LOGE(TAG, "stored key ignored: %s", err);
        }
        free(txt);
    }
    nvs_close(h);
}

int cli_ssh_key_count(void)
{
    return s_nkeys;
}

esp_err_t cli_ssh_key_add(const char *line, char *err, size_t errlen)
{
    ssh_key_t k;
    if (!parse_key_line(line, &k, err, errlen))
        return ESP_ERR_INVALID_ARG;
    esp_err_t r = ESP_OK;
    xSemaphoreTake(s_key_mtx, portMAX_DELAY);
    for (int i = 0; i < s_nkeys; i++)
        if (s_keys[i].blob_len == k.blob_len && !memcmp(s_keys[i].blob, k.blob, k.blob_len))
        {
            snprintf(err, errlen, "this key is already authorized (#%d)", i + 1);
            r = ESP_ERR_INVALID_STATE;
        }
    if (r == ESP_OK && s_nkeys >= SSH_MAX_KEYS)
    {
        snprintf(err, errlen, "at most %d keys", SSH_MAX_KEYS);
        r = ESP_ERR_NO_MEM;
    }
    if (r == ESP_OK)
    {
        s_keys[s_nkeys++] = k;
        keys_save();
        ESP_LOGW(TAG, "authorized key added: %s %s %s", k.type, k.fp, k.comment);
    }
    xSemaphoreGive(s_key_mtx);
    return r;
}

esp_err_t cli_ssh_key_del(int idx, char *err, size_t errlen) /* 1-based */
{
    esp_err_t r = ESP_OK;
    xSemaphoreTake(s_key_mtx, portMAX_DELAY);
    if (idx < 1 || idx > s_nkeys)
    {
        snprintf(err, errlen, "no key #%d", idx);
        r = ESP_ERR_NOT_FOUND;
    }
    else if (s_nkeys == 1 && !CFG_I(SSH_PWAUTH))
    {
        snprintf(err, errlen, "this is the last key and password login is off (ssh.password_auth): "
                              "turn password login on first");
        r = ESP_ERR_INVALID_STATE;
    }
    else
    {
        ESP_LOGW(TAG, "authorized key removed: %s %s", s_keys[idx - 1].fp, s_keys[idx - 1].comment);
        memmove(&s_keys[idx - 1], &s_keys[idx], (s_nkeys - idx) * sizeof(ssh_key_t));
        s_nkeys--;
        keys_save();
    }
    xSemaphoreGive(s_key_mtx);
    return r;
}

static bool key_authorized(const uint8_t *blob, size_t len)
{
    bool ok = false;
    xSemaphoreTake(s_key_mtx, portMAX_DELAY);
    for (int i = 0; i < s_nkeys && !ok; i++)
        ok = s_keys[i].blob_len == len && !memcmp(s_keys[i].blob, blob, len);
    xSemaphoreGive(s_key_mtx);
    return ok;
}

static void json_str(char *out, size_t n, size_t *o, const char *str)
{
    *o += snprintf(out + *o, *o < n ? n - *o : 0, "\"");
    for (const char *c = str; *c; c++)
        if (*c >= 0x20 && *c != '"' && *c != '\\')
            *o += snprintf(out + *o, *o < n ? n - *o : 0, "%c", *c);
    *o += snprintf(out + *o, *o < n ? n - *o : 0, "\"");
}

size_t cli_ssh_json(char *out, size_t n)
{
    char user[64];
    settings_auth_user(user, sizeof(user));
    size_t o = 0;
    o += snprintf(out + o, n - o, "{\"enabled\":%s,\"running\":%s,\"port\":%d,\"host_key\":",
                  CFG_I(SSH_EN) ? "true" : "false", s_ctx ? "true" : "false", SSH_PORT);
    json_str(out, n, &o, s_fingerprint);
    o += snprintf(out + o, o < n ? n - o : 0, ",\"password_auth\":%s,\"user\":", CFG_I(SSH_PWAUTH) ? "true" : "false");
    json_str(out, n, &o, user);
    o += snprintf(out + o, o < n ? n - o : 0, ",\"max_keys\":%d,\"keys\":[", SSH_MAX_KEYS);
    xSemaphoreTake(s_key_mtx, portMAX_DELAY);
    for (int i = 0; i < s_nkeys; i++)
    {
        o += snprintf(out + o, o < n ? n - o : 0, "%s{\"type\":\"%s\",\"fingerprint\":\"%s\",\"comment\":", i ? "," : "",
                      s_keys[i].type, s_keys[i].fp);
        json_str(out, n, &o, s_keys[i].comment);
        o += snprintf(out + o, o < n ? n - o : 0, "}");
    }
    xSemaphoreGive(s_key_mtx);
    o += snprintf(out + o, o < n ? n - o : 0, "]}");
    return o;
}

size_t cli_ssh_keys_text(char *out, size_t n)
{
    size_t o = 0;
    out[0] = '\0';
    xSemaphoreTake(s_key_mtx, portMAX_DELAY);
    for (int i = 0; i < s_nkeys; i++)
    {
        char b64[300];
        word32 bl = sizeof(b64);
        if (Base64_Encode_NoNl(s_keys[i].blob, s_keys[i].blob_len, (byte *)b64, &bl) != 0)
            continue;
        b64[bl] = '\0';
        o += snprintf(out + o, o < n ? n - o : 0, "%s %s%s%s\n", s_keys[i].type, b64, s_keys[i].comment[0] ? " " : "",
                      s_keys[i].comment);
    }
    xSemaphoreGive(s_key_mtx);
    return o;
}

int cli_ssh_keys_import(const char *text, char *err, size_t errlen)
{
    int added = 0;
    const char *p = text;
    while (p && *p)
    {
        const char *nl = strchr(p, '\n');
        size_t l = nl ? (size_t)(nl - p) : strlen(p);
        char line[512];
        if (l >= sizeof(line))
            l = sizeof(line) - 1;
        memcpy(line, p, l);
        line[l] = '\0';
        p = nl ? nl + 1 : NULL;
        if (!line[strspn(line, " \t\r")])
            continue;
        esp_err_t e = cli_ssh_key_add(line, err, errlen);
        if (e == ESP_OK)
            added++;
        else if (e != ESP_ERR_INVALID_STATE) /* "already authorized" is fine */
            return -1;
    }
    return added;
}

/* settings_export_json() with the keys appended as one more member */
size_t cli_export_json(char *out, size_t n)
{
    size_t len = settings_export_json(out, n);
    if (len >= n)
        return len;
    char *keys = malloc(SSH_MAX_KEYS * 360 + 1);
    if (!keys)
        return len;
    cli_ssh_keys_text(keys, SSH_MAX_KEYS * 360 + 1);
    if (keys[0])
    {
        /* drop the closing "}\n" (or "\n}\n"), append, close again */
        char *close = strrchr(out, '}');
        if (close)
        {
            while (close > out && (close[-1] == '\n' || close[-1] == ' '))
                close--;
            size_t o = close - out;
            bool empty = (o > 0 && out[o - 1] == '{');
            o += snprintf(out + o, n - o, "%s\n  \"ssh.authorized_keys\": \"", empty ? "" : ",");
            for (const char *c = keys; *c && o + 4 < n; c++)
            {
                if (*c == '\n')
                {
                    if (c[1])
                        out[o++] = '\\', out[o++] = 'n';
                }
                else if (*c == '"' || *c == '\\')
                    out[o++] = '\\', out[o++] = *c;
                else
                    out[o++] = *c;
            }
            o += snprintf(out + o, n - o, "\"\n}\n");
            len = o;
        }
    }
    free(keys);
    return len;
}

/* ── Output ─────────────────────────────────────────────────────────────── */
static void ssh_write(cli_session_t *cs, const char *data, size_t len)
{
    ssh_sess_t *s = cs->ctx;
    int tries = 0;
    while (len > 0 && tries < 200)
    {
        int r = wolfSSH_stream_send(s->ssh, (byte *)data, len);
        if (r > 0)
        {
            data += r;
            len -= r;
            tries = 0;
            continue;
        }
        int e = wolfSSH_get_error(s->ssh);
        if (e == WS_WINDOW_FULL || e == WS_WANT_WRITE || e == WS_WANT_READ || e == WS_REKEYING ||
            r == WS_WINDOW_FULL)
        {
            /* let the peer's window adjust come in */
            wolfSSH_worker(s->ssh, NULL);
            vTaskDelay(pdMS_TO_TICKS(10));
            tries++;
            continue;
        }
        break; /* connection gone */
    }
}

/* Input while a command runs (log follow): one byte, -1 timeout, -2 gone */
static int ssh_poll_input(cli_session_t *cs, int timeout_ms)
{
    ssh_sess_t *s = cs->ctx;
    struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
    setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t b;
    int r = wolfSSH_stream_read(s->ssh, &b, 1);
    struct timeval one = {.tv_sec = 1, .tv_usec = 0}; /* the shell loop's timeout */
    setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &one, sizeof(one));
    if (r > 0)
        return b;
    int e = wolfSSH_get_error(s->ssh);
    if (r == WS_WANT_READ || e == WS_WANT_READ || e == WS_REKEYING || e == WS_CHAN_RXD || r == 0)
        return -1;
    return -2;
}

/* ── Authentication ─────────────────────────────────────────────────────── */
static bool user_ok(const WS_UserAuthData *d)
{
    char user[64];
    settings_auth_user(user, sizeof(user));
    return user[0] && d->usernameSz == strlen(user) && !memcmp(d->username, user, d->usernameSz);
}

/* Offered login methods: public keys always, passwords per ssh.password_auth */
static int ssh_auth_types(WOLFSSH *ssh, void *ctx)
{
    return WOLFSSH_USERAUTH_PUBLICKEY | (CFG_I(SSH_PWAUTH) ? WOLFSSH_USERAUTH_PASSWORD : 0);
}

static int ssh_userauth(byte type, WS_UserAuthData *d, void *ctx)
{
    ssh_sess_t *s = ctx;
    if (!s)
        return WOLFSSH_USERAUTH_FAILURE;
    if (type == WOLFSSH_USERAUTH_PUBLICKEY)
    {
        /* Called once to ask whether the key is acceptable and once more with
         * the signature; wolfSSH verifies the signature after we accept. */
        if (!user_ok(d) || !key_authorized(d->sf.publicKey.publicKey, d->sf.publicKey.publicKeySz))
            return WOLFSSH_USERAUTH_INVALID_PUBLICKEY;
        if (d->sf.publicKey.hasSignature)
        {
            char fp[52];
            blob_fingerprint(d->sf.publicKey.publicKey, d->sf.publicKey.publicKeySz, fp, sizeof(fp));
            ESP_LOGW(TAG, "%s: login as %.*s with key %s", s->peer, (int)d->usernameSz, (const char *)d->username, fp);
            settings_net_confirm();
        }
        return WOLFSSH_USERAUTH_SUCCESS;
    }
    if (type != WOLFSSH_USERAUTH_PASSWORD || !CFG_I(SSH_PWAUTH))
        return WOLFSSH_USERAUTH_FAILURE;
    if (settings_auth_check_userpass((const char *)d->username, d->usernameSz,
                                     (const char *)d->sf.password.password, d->sf.password.passwordSz))
    {
        ESP_LOGW(TAG, "%s: login as %.*s with password", s->peer, (int)d->usernameSz, (const char *)d->username);
        settings_net_confirm(); /* someone reached us: keep new network settings */
        return WOLFSSH_USERAUTH_SUCCESS;
    }
    s->auth_fails++;
    ESP_LOGW(TAG, "%s: failed login as %.*s (%d)", s->peer, (int)d->usernameSz, (const char *)d->username,
             s->auth_fails);
    vTaskDelay(pdMS_TO_TICKS(1000 * s->auth_fails)); /* slow down guessing */
    return s->auth_fails >= SSH_MAX_AUTH_FAILS ? WOLFSSH_USERAUTH_REJECTED : WOLFSSH_USERAUTH_INVALID_PASSWORD;
}

/* ── Line editor ────────────────────────────────────────────────────────── */
static void prompt(ssh_sess_t *s)
{
    cli_puts(&s->cli, "ptp> ");
}

static void replace_line(ssh_sess_t *s, const char *with)
{
    while (s->len > 0)
    {
        cli_puts(&s->cli, "\b \b");
        s->len--;
    }
    s->len = strlen(with);
    memcpy(s->line, with, s->len);
    s->cli.write(&s->cli, s->line, s->len);
}

static void run_line(ssh_sess_t *s)
{
    s->line[s->len] = '\0';
    cli_puts(&s->cli, "\n");
    if (s->len > 0)
    {
        if (!s->hist_n || strcmp(s->hist[(s->hist_n - 1) % SSH_HIST], s->line))
        {
            strcpy(s->hist[s->hist_n % SSH_HIST], s->line);
            s->hist_n++;
        }
        char tmp[SSH_LINE_MAX];
        strcpy(tmp, s->line);
        cli_exec(&s->cli, tmp);
    }
    s->len = 0;
    s->hist_pos = s->hist_n;
    if (!s->cli.exit)
        prompt(s);
}

static void feed(ssh_sess_t *s, uint8_t c)
{
    if (s->esc == 1)
    {
        s->esc = (c == '[' || c == 'O') ? 2 : 0;
        return;
    }
    if (s->esc == 2)
    {
        if (c >= 0x40 && c <= 0x7e) /* final byte */
        {
            s->esc = 0;
            int oldest = s->hist_n > SSH_HIST ? s->hist_n - SSH_HIST : 0;
            if (c == 'A' && s->hist_pos > oldest)
                replace_line(s, s->hist[--s->hist_pos % SSH_HIST]);
            else if (c == 'B' && s->hist_pos < s->hist_n)
            {
                s->hist_pos++;
                replace_line(s, s->hist_pos < s->hist_n ? s->hist[s->hist_pos % SSH_HIST] : "");
            }
        }
        return;
    }
    bool was_cr = s->last_cr;
    s->last_cr = (c == '\r');
    switch (c)
    {
    case 0x1b:
        s->esc = 1;
        break;
    case '\r':
        run_line(s);
        break;
    case '\n':
        if (!was_cr)
            run_line(s);
        break;
    case 0x7f:
    case 0x08:
        if (s->len > 0)
        {
            s->len--;
            cli_puts(&s->cli, "\b \b");
        }
        break;
    case 0x03: /* ^C */
        cli_puts(&s->cli, "^C\n");
        s->len = 0;
        prompt(s);
        break;
    case 0x04: /* ^D */
        if (s->len == 0)
            s->cli.exit = true;
        break;
    case 0x15: /* ^U */
        replace_line(s, "");
        break;
    default:
        if (c >= 0x20 && c < 0x7f && s->len < SSH_LINE_MAX - 1)
        {
            s->line[s->len++] = c;
            s->cli.write(&s->cli, (const char *)&c, 1);
        }
        break;
    }
}

/* ── Session ────────────────────────────────────────────────────────────── */
static void set_rcvtimeo(int fd, int sec)
{
    struct timeval tv = {.tv_sec = sec, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

/* Send exit status + channel close, then give the client up to ~2 s to close
 * the connection itself, so it sees a clean end instead of "connection
 * closed by remote host". */
static void session_finish(ssh_sess_t *s, int status)
{
    wolfSSH_stream_exit(s->ssh, status);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
    setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    for (int i = 0; i < 10; i++)
    {
        int r = wolfSSH_worker(s->ssh, NULL);
        int e = wolfSSH_get_error(s->ssh);
        if (r == WS_SOCKET_ERROR_E || e == WS_SOCKET_ERROR_E || e == WS_EOF || e == WS_CHANNEL_CLOSED ||
            r == WS_EOF)
            break;
    }
}

static void session_task(void *arg)
{
    ssh_sess_t *s = arg;
    s->cli = (cli_session_t){
        .write = ssh_write, .poll_input = ssh_poll_input, .ctx = s, .origin = s->origin, .remote = true};
    snprintf(s->origin, sizeof(s->origin), "ssh %s", s->peer);

    s->ssh = wolfSSH_new(s_ctx);
    if (!s->ssh)
        goto out;
    wolfSSH_SetUserAuthCtx(s->ssh, s);
    wolfSSH_set_fd(s->ssh, s->fd);

    /* Key exchange and login, bounded in time */
    set_rcvtimeo(s->fd, SSH_AUTH_TIMEOUT_S);
    int r = wolfSSH_accept(s->ssh);
    if (r != WS_SUCCESS)
    {
        int e = wolfSSH_get_error(s->ssh);
        if (e != WS_USER_AUTH_E && e != WS_SOCKET_ERROR_E && e != WS_EOF)
            ESP_LOGW(TAG, "%s: handshake failed: %s", s->peer, wolfSSH_ErrorToName(e));
        goto out;
    }

    WS_SessionType type = wolfSSH_GetSessionType(s->ssh);
    if (type == WOLFSSH_SESSION_EXEC)
    {
        /* ssh admin@unit <command> */
        const char *cmd = wolfSSH_GetSessionCommand(s->ssh);
        char line[SSH_LINE_MAX];
        snprintf(line, sizeof(line), "%s", cmd ? cmd : "");
        cli_exec(&s->cli, line);
        session_finish(s, 0);
        goto out;
    }
    if (type != WOLFSSH_SESSION_SHELL && type != WOLFSSH_SESSION_TERMINAL)
    {
        cli_puts(&s->cli, "only shell and exec sessions are supported\n");
        session_finish(s, 1);
        goto out;
    }

    cli_banner(&s->cli);
    s->hist_pos = 0;
    prompt(s);
    set_rcvtimeo(s->fd, 1);
    int64_t last_input = esp_timer_get_time();
    uint8_t buf[64];
    while (!s->cli.exit)
    {
        int n = wolfSSH_stream_read(s->ssh, buf, sizeof(buf));
        if (n > 0)
        {
            last_input = esp_timer_get_time();
            for (int i = 0; i < n && !s->cli.exit; i++)
                feed(s, buf[i]);
            continue;
        }
        int e = wolfSSH_get_error(s->ssh);
        if (n == WS_WANT_READ || e == WS_WANT_READ || e == WS_REKEYING || e == WS_CHAN_RXD || n == 0)
        {
            if (esp_timer_get_time() - last_input > (int64_t)SSH_IDLE_TIMEOUT_S * 1000000)
            {
                cli_puts(&s->cli, "\nidle timeout\n");
                break;
            }
            continue;
        }
        break; /* EOF, closed channel, socket error */
    }
    session_finish(s, 0);

out:
    if (s->ssh)
    {
        wolfSSH_shutdown(s->ssh);
        wolfSSH_free(s->ssh);
    }
    close(s->fd);
    portENTER_CRITICAL(&s_peer_lock);
    s_peers[s->slot][0] = '\0';
    portEXIT_CRITICAL(&s_peer_lock);
    s_last_stack_free = (int)uxTaskGetStackHighWaterMark(NULL);
    ESP_LOGI(TAG, "%s: session closed (stack left %d of %d)", s->peer, s_last_stack_free, SSH_SESSION_STACK);
    free(s);
    atomic_fetch_sub(&s_sessions, 1);
    vTaskDelete(NULL);
}

static void listen_task(void *arg)
{
    int lfd = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP); /* dual-stack */
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_port = htons(SSH_PORT), .sin6_addr = IN6ADDR_ANY_INIT};
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(lfd, 2) != 0)
    {
        ESP_LOGE(TAG, "cannot listen on port %d (errno %d)", SSH_PORT, errno);
        if (lfd >= 0)
            close(lfd);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "SSH CLI on port %d, host key %s", SSH_PORT, s_fingerprint);
    for (;;)
    {
        struct sockaddr_storage peer;
        socklen_t pl = sizeof(peer);
        int fd = accept(lfd, (struct sockaddr *)&peer, &pl);
        if (fd < 0)
        {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        char ip[48] = "?";
        if (peer.ss_family == AF_INET)
            inet_ntop(AF_INET, &((struct sockaddr_in *)&peer)->sin_addr, ip, sizeof(ip));
        else
        {
            const uint8_t *a6 = ((struct sockaddr_in6 *)&peer)->sin6_addr.s6_addr;
            static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
            if (!memcmp(a6, mapped, 12))
                inet_ntop(AF_INET, a6 + 12, ip, sizeof(ip));
            else
                inet_ntop(AF_INET6, a6, ip, sizeof(ip));
        }
        if (atomic_load(&s_sessions) >= SSH_MAX_SESSIONS)
        {
            ESP_LOGW(TAG, "%s: refused, %d sessions already open", ip, SSH_MAX_SESSIONS);
            close(fd);
            continue;
        }
        ssh_sess_t *s = calloc(1, sizeof(*s));
        if (!s)
        {
            close(fd);
            continue;
        }
        s->fd = fd;
        snprintf(s->peer, sizeof(s->peer), "%s", ip);
        portENTER_CRITICAL(&s_peer_lock);
        for (int i = 0; i < SSH_MAX_SESSIONS; i++)
            if (!s_peers[i][0])
            {
                s->slot = i;
                strcpy(s_peers[i], ip);
                break;
            }
        portEXIT_CRITICAL(&s_peer_lock);
        atomic_fetch_add(&s_sessions, 1);
        if (xTaskCreate(session_task, "ssh_sess", SSH_SESSION_STACK, s, 3, NULL) != pdPASS)
        {
            ESP_LOGE(TAG, "no memory for a session");
            portENTER_CRITICAL(&s_peer_lock);
            s_peers[s->slot][0] = '\0';
            portEXIT_CRITICAL(&s_peer_lock);
            atomic_fetch_sub(&s_sessions, 1);
            close(fd);
            free(s);
        }
    }
}

void cli_ssh_start(void)
{
    keys_load(); /* also with SSH off: keys stay manageable */
    if (!CFG_I(SSH_EN))
    {
        ESP_LOGI(TAG, "SSH CLI disabled (ssh.enable)");
        return;
    }
    if (wolfSSH_Init() != WS_SUCCESS)
    {
        ESP_LOGE(TAG, "wolfSSH init failed");
        return;
    }
    s_ctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_SERVER, NULL);
    if (!s_ctx)
        return;
    wolfSSH_SetUserAuth(s_ctx, ssh_userauth);
    wolfSSH_SetUserAuthTypes(s_ctx, ssh_auth_types);

    uint8_t *der = malloc(256);
    int n = der ? hostkey_get(der, 256) : -1;
    if (n <= 0 || wolfSSH_CTX_UsePrivateKey_buffer(s_ctx, der, n, WOLFSSH_FORMAT_ASN1) < 0)
    {
        ESP_LOGE(TAG, "no usable host key, SSH disabled");
        free(der);
        wolfSSH_CTX_free(s_ctx);
        s_ctx = NULL;
        return;
    }
    compute_fingerprint(der, n);
    free(der);
    xTaskCreate(listen_task, "ssh_listen", 4096, NULL, 3, NULL);
}

int cmd_ssh(cli_session_t *s, int argc, char **argv)
{
    char err[160];
    const char *sub = argc > 1 ? argv[1] : "";
    if (!strcmp(sub, "keys"))
    {
        xSemaphoreTake(s_key_mtx, portMAX_DELAY);
        for (int i = 0; i < s_nkeys; i++)
            cli_printf(s, "%d  %-20s %s  %s\n", i + 1, s_keys[i].type, s_keys[i].fp, s_keys[i].comment);
        int n = s_nkeys;
        xSemaphoreGive(s_key_mtx);
        if (!n)
            cli_printf(s, "no authorized keys (ssh key add <line of id_ed25519.pub>)\n");
        return 0;
    }
    if (!strcmp(sub, "key") && argc >= 4 && !strcmp(argv[2], "add"))
    {
        /* the line was split at spaces: join it again */
        char line[512] = "";
        for (int a = 3; a < argc; a++)
        {
            strncat(line, argv[a], sizeof(line) - strlen(line) - 2);
            strcat(line, " ");
        }
        if (cli_ssh_key_add(line, err, sizeof(err)) != ESP_OK)
        {
            cli_printf(s, "not added: %s\n", err);
            return 1;
        }
        cli_printf(s, "key added (%d of %d)\n", s_nkeys, SSH_MAX_KEYS);
        return 0;
    }
    if (!strcmp(sub, "key") && argc == 4 && (!strcmp(argv[2], "del") || !strcmp(argv[2], "delete")))
    {
        if (cli_ssh_key_del(atoi(argv[3]), err, sizeof(err)) != ESP_OK)
        {
            cli_printf(s, "not removed: %s\n", err);
            return 1;
        }
        cli_printf(s, "key removed\n");
        return 0;
    }
    if (*sub)
    {
        cli_printf(s, "unknown subcommand, see 'help ssh'\n");
        return 1;
    }

    char user[64];
    settings_auth_user(user, sizeof(user));
    if (!s_ctx)
        cli_printf(s, "SSH is %s\n", CFG_I(SSH_EN) ? "not running (see log)" : "disabled (config set ssh.enable true)");
    else
        cli_printf(s, "port %d, host key ECDSA P-256 %s\n", SSH_PORT, s_fingerprint);
    cli_printf(s, "login      user %s, public key%s, %d authorized key(s)\n", user[0] ? user : "-",
               CFG_I(SSH_PWAUTH) ? " or password" : " only", s_nkeys);
    cli_printf(s, "wolfSSH    %s, stack headroom of the last session: %d of %d bytes\n", LIBWOLFSSH_VERSION_STRING,
               s_last_stack_free, SSH_SESSION_STACK);
    char peers[SSH_MAX_SESSIONS][48];
    portENTER_CRITICAL(&s_peer_lock);
    memcpy(peers, s_peers, sizeof(peers));
    portEXIT_CRITICAL(&s_peer_lock);
    for (int i = 0; i < SSH_MAX_SESSIONS; i++)
        if (peers[i][0])
            cli_printf(s, "session    %s\n", peers[i]);
    return 0;
}
