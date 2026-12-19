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
#include <wolfssh/ssh.h>

static const char *TAG = "SSH";

#define SSH_PORT 22
#define SSH_MAX_SESSIONS 2
#define SSH_SESSION_STACK 16384
#define SSH_AUTH_TIMEOUT_S 60      /* to log in */
#define SSH_IDLE_TIMEOUT_S (15 * 60) /* interactive session without input */
#define SSH_MAX_AUTH_FAILS 3
#define SSH_LINE_MAX 384
#define SSH_HIST 8

static WOLFSSH_CTX *s_ctx;
static char s_fingerprint[64] = "-";
static atomic_int s_sessions;
static char s_peers[SSH_MAX_SESSIONS][20];
static portMUX_TYPE s_peer_lock = portMUX_INITIALIZER_UNLOCKED;

typedef struct
{
    int fd;
    int slot;
    WOLFSSH *ssh;
    cli_session_t cli;
    char peer[20];
    int auth_fails;
    char origin[32];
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
    for (size_t i = 0; i < len && o + 5 < n; i += 3)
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

/* ── Authentication ─────────────────────────────────────────────────────── */
static int ssh_userauth(byte type, WS_UserAuthData *d, void *ctx)
{
    ssh_sess_t *s = ctx;
    if (!s || type != WOLFSSH_USERAUTH_PASSWORD)
        return WOLFSSH_USERAUTH_FAILURE; /* only passwords: the client falls back */
    if (settings_auth_check_userpass((const char *)d->username, d->usernameSz,
                                     (const char *)d->sf.password.password, d->sf.password.passwordSz))
    {
        ESP_LOGW(TAG, "%s: login as %.*s", s->peer, (int)d->usernameSz, (const char *)d->username);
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

static void session_task(void *arg)
{
    ssh_sess_t *s = arg;
    s->cli = (cli_session_t){.write = ssh_write, .ctx = s, .origin = s->origin, .remote = true};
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
        wolfSSH_stream_exit(s->ssh, 0);
        goto out;
    }
    if (type != WOLFSSH_SESSION_SHELL && type != WOLFSSH_SESSION_TERMINAL)
    {
        cli_puts(&s->cli, "only shell and exec sessions are supported\n");
        wolfSSH_stream_exit(s->ssh, 1);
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
    wolfSSH_stream_exit(s->ssh, 0);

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
    ESP_LOGI(TAG, "%s: session closed (stack left %u)", s->peer, (unsigned)uxTaskGetStackHighWaterMark(NULL));
    free(s);
    atomic_fetch_sub(&s_sessions, 1);
    vTaskDelete(NULL);
}

static void listen_task(void *arg)
{
    int lfd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(SSH_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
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
        struct sockaddr_in peer;
        socklen_t pl = sizeof(peer);
        int fd = accept(lfd, (struct sockaddr *)&peer, &pl);
        if (fd < 0)
        {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        char ip[20];
        inet_ntoa_r(peer.sin_addr, ip, sizeof(ip));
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
    if (!s_ctx)
    {
        cli_printf(s, "SSH is %s\n", CFG_I(SSH_EN) ? "not running (see log)" : "disabled (config set ssh.enable true)");
        return 0;
    }
    cli_printf(s, "port %d, host key ECDSA P-256 %s\n", SSH_PORT, s_fingerprint);
    char peers[SSH_MAX_SESSIONS][20];
    portENTER_CRITICAL(&s_peer_lock);
    memcpy(peers, s_peers, sizeof(peers));
    portEXIT_CRITICAL(&s_peer_lock);
    int n = 0;
    for (int i = 0; i < SSH_MAX_SESSIONS; i++)
        if (peers[i][0])
            cli_printf(s, "session    %s\n", peers[i]), n++;
    if (!n)
        cli_printf(s, "no sessions\n");
    return 0;
}
