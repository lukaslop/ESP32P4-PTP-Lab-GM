/* ============================================================================
 *  ntp_server.h  --  Stratum-1 NTP (v1-v4) server on UDP port 123
 *
 *  Answers client-mode NTP requests with the PHC time. The PHC runs on TAI
 *  (PTP timescale); NTP carries UTC, so g_utc_offset is subtracted.
 *
 *  Synchronisation state follows the servo:
 *    LOCKED   -> LI 0, stratum 1, refid "GPS", small root dispersion
 *    HOLDOVER -> LI 0, stratum 1, refid "GPS", root dispersion grows with
 *                the time spent in holdover (15 us/s, a conservative
 *                free-running drift estimate)
 *    otherwise-> LI 3 (alarm, unsynchronised), stratum 16
 *
 *  Timestamps are taken in software right after recvfrom() / right before
 *  sendto(), i.e. they include lwIP socket latency (typically 10-100 us).
 *  That is far below what NTP over a LAN resolves, so no hardware
 *  timestamping is attempted. The task runs below every timing task.
 *
 *  Included from main.c (like web_server.h), so it uses main.c's statics.
 * ============================================================================ */
#ifndef NTP_SERVER_H
#define NTP_SERVER_H

#include "lwip/sockets.h"

#define NTP_PORT 123
#define NTP_TASK_PRIO 4
#define NTP_TASK_STACK 4096
#define NTP_UNIX_EPOCH_DELTA 2208988800ULL /* 1900-01-01 -> 1970-01-01 */
#define NTP_CLIENT_TRACK_MAX 16
#define NTP_CLIENT_TIMEOUT_MS (15 * 60 * 1000) /* "active" = seen within 15 min */

typedef struct
{
    uint32_t ip;          /* IPv4 network byte order (or a hash for IPv6), 0 = free slot */
    bool v6;              /* IPv6 client: address in a6 */
    uint8_t a6[16];
    int64_t last_seen_ms;
    uint32_t requests;
} ntp_client_t;

static ntp_client_t g_ntp_clients[NTP_CLIENT_TRACK_MAX];
static portMUX_TYPE g_ntp_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t g_ntp_requests = 0;     /* answered requests (lifetime) */
static volatile uint32_t g_ntp_unsync_replies = 0; /* answered while not synchronised */
static volatile uint32_t g_ntp_dropped = 0;      /* malformed / non-client packets */
static volatile bool g_ntp_running = false;
static int64_t g_ntp_holdover_since_ms = 0;      /* esp_timer ms when holdover began */

static void ntp_client_seen(uint32_t ip, bool v6, const uint8_t *a6)
{
    int64_t now = esp_timer_get_time() / 1000;
    portENTER_CRITICAL(&g_ntp_lock);
    int slot = -1, oldest = 0;
    for (int i = 0; i < NTP_CLIENT_TRACK_MAX; i++)
    {
        if (g_ntp_clients[i].ip == ip && g_ntp_clients[i].v6 == v6)
        {
            slot = i;
            break;
        }
        if (g_ntp_clients[i].last_seen_ms < g_ntp_clients[oldest].last_seen_ms)
            oldest = i;
    }
    if (slot < 0)
    {
        slot = oldest; /* free slots have last_seen_ms 0, so they win */
        g_ntp_clients[slot].ip = ip;
        g_ntp_clients[slot].v6 = v6;
        if (v6)
            memcpy(g_ntp_clients[slot].a6, a6, 16);
        g_ntp_clients[slot].requests = 0;
    }
    g_ntp_clients[slot].last_seen_ms = now;
    g_ntp_clients[slot].requests++;
    portEXIT_CRITICAL(&g_ntp_lock);
}

static int ntp_active_clients(void)
{
    int64_t now = esp_timer_get_time() / 1000;
    int n = 0;
    portENTER_CRITICAL(&g_ntp_lock);
    for (int i = 0; i < NTP_CLIENT_TRACK_MAX; i++)
        if (g_ntp_clients[i].ip != 0 && now - g_ntp_clients[i].last_seen_ms < NTP_CLIENT_TIMEOUT_MS)
            n++;
    portEXIT_CRITICAL(&g_ntp_lock);
    return n;
}

/* PHC (TAI) -> 64-bit NTP timestamp (UTC seconds since 1900 . 32-bit fraction) */
static void ntp_put_ts(uint8_t *dst, const struct timespec *tai)
{
    uint32_t sec = (uint32_t)((uint64_t)tai->tv_sec - (uint64_t)g_utc_offset + NTP_UNIX_EPOCH_DELTA);
    uint32_t frac = (uint32_t)(((uint64_t)tai->tv_nsec << 32) / 1000000000ULL);
    dst[0] = sec >> 24; dst[1] = sec >> 16; dst[2] = sec >> 8; dst[3] = sec;
    dst[4] = frac >> 24; dst[5] = frac >> 16; dst[6] = frac >> 8; dst[7] = frac;
}

static void ntp_put_u32(uint8_t *dst, uint32_t v)
{
    dst[0] = v >> 24; dst[1] = v >> 16; dst[2] = v >> 8; dst[3] = v;
}

static void ntp_server_task(void *arg)
{
    /* dual-stack: IPv4 clients arrive as ::ffff:a.b.c.d */
    int sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0)
    {
        ESP_LOGE("NTP", "socket() failed: errno %d", errno);
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in6 addr = {
        .sin6_family = AF_INET6,
        .sin6_port = htons(NTP_PORT),
        .sin6_addr = IN6ADDR_ANY_INIT,
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        ESP_LOGE("NTP", "bind(:%d) failed: errno %d", NTP_PORT, errno);
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    g_ntp_running = true;
    ESP_LOGI("NTP", "NTP server listening on UDP port %d", NTP_PORT);

    uint8_t pkt[68]; /* 48-byte header + room for an (ignored) MAC/extension */
    while (1)
    {
        struct sockaddr_storage src;
        socklen_t slen = sizeof(src);
        int n = recvfrom(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&src, &slen);
        struct timespec rx;
        emac_get_time(&rx);
        if (n < 48)
        {
            if (n >= 0)
                g_ntp_dropped++;
            continue;
        }
        uint8_t vn = (pkt[0] >> 3) & 0x7;
        uint8_t mode = pkt[0] & 0x7;
        if (mode != 3 || vn < 1 || vn > 4) /* only answer client requests */
        {
            g_ntp_dropped++;
            continue;
        }

        led_state_t st = atomic_load(&s_led_state);
        bool synced = (st == LED_STATE_LOCKED || st == LED_STATE_HOLDOVER) && g_phc_ready;
        int64_t now_ms = esp_timer_get_time() / 1000;
        if (st == LED_STATE_HOLDOVER)
        {
            if (g_ntp_holdover_since_ms == 0)
                g_ntp_holdover_since_ms = now_ms;
        }
        else
        {
            g_ntp_holdover_since_ms = 0;
        }

        uint8_t client_poll = pkt[2];
        uint8_t client_xmt[8];
        memcpy(client_xmt, &pkt[40], 8);

        memset(pkt, 0, 48);
        pkt[0] = (uint8_t)(((synced ? 0 : 3) << 6) | (vn << 3) | 4); /* LI | VN | mode 4 (server) */
        pkt[1] = synced ? 1 : 16;                                       /* stratum */
        pkt[2] = client_poll;
        pkt[3] = (uint8_t)(int8_t)-16;                                  /* precision ~15 us */
        /* root delay: 0 (we are the reference). root dispersion in 1/65536 s */
        uint32_t disp = 0x00000010; /* ~0.25 ms: software timestamp + PPS slack */
        if (st == LED_STATE_HOLDOVER && g_ntp_holdover_since_ms != 0)
        {
            uint64_t ho_s = (uint64_t)(now_ms - g_ntp_holdover_since_ms) / 1000;
            disp += (uint32_t)((ho_s * 15 * 65536) / 1000000); /* +15 us per second */
        }
        ntp_put_u32(&pkt[8], disp);
        if (synced)
            memcpy(&pkt[12], "GPS", 4);
        else
            memcpy(&pkt[12], "INIT", 4);
        /* reference timestamp: last full second (PPS edge the PHC is steered to) */
        struct timespec ref = {.tv_sec = rx.tv_sec, .tv_nsec = 0};
        if (synced)
            ntp_put_ts(&pkt[16], &ref);
        memcpy(&pkt[24], client_xmt, 8); /* origin = client's transmit timestamp */
        ntp_put_ts(&pkt[32], &rx);       /* receive */
        struct timespec tx;
        emac_get_time(&tx);
        ntp_put_ts(&pkt[40], &tx); /* transmit */

        if (sendto(sock, pkt, 48, 0, (struct sockaddr *)&src, slen) == 48)
        {
            g_ntp_requests++;
            if (!synced)
                g_ntp_unsync_replies++;
            if (src.ss_family == AF_INET)
                ntp_client_seen(((struct sockaddr_in *)&src)->sin_addr.s_addr, false, NULL);
            else
            {
                const uint8_t *a = ((struct sockaddr_in6 *)&src)->sin6_addr.s6_addr;
                static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
                if (!memcmp(a, mapped, 12))
                    ntp_client_seen(*(const uint32_t *)(a + 12), false, NULL);
                else
                {
                    uint32_t h = 2166136261u; /* FNV-1a as slot key */
                    for (int i = 0; i < 16; i++)
                        h = (h ^ a[i]) * 16777619u;
                    ntp_client_seen(h | 1, true, a);
                }
            }
        }
    }
}

static void ntp_server_start(void)
{
    task_create_tracked(ntp_server_task, "ntp", NTP_TASK_STACK, NULL, NTP_TASK_PRIO, NULL);
}

#endif /* NTP_SERVER_H */
