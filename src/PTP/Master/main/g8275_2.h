/* ============================================================================
 *  g8275_2.h  --  ITU-T G.8275.2 (PTP telecom profile, partial timing
 *                 support) master port: PTP over UDP/IPv4 with unicast
 *                 message negotiation
 *
 *  Runs alongside the Layer-2 default-profile port in main.c and shares the
 *  same PHC, clock identity and servo state.
 *
 *  Protocol (IEEE 1588-2008 clause 16.1 / G.8275.2):
 *   - Clients send Signaling messages (UDP 320) with
 *     REQUEST_UNICAST_TRANSMISSION TLVs for Announce, Sync and Delay_Resp.
 *     We answer with GRANT_UNICAST_TRANSMISSION (duration 0 = denied).
 *     CANCEL_UNICAST_TRANSMISSION is acknowledged and ends the grant.
 *   - For each granted client we send unicast Announce (320), Sync (319) +
 *     Follow_Up (320) at the granted rates, and answer Delay_Req (319) with
 *     Delay_Resp (320). Two-step, unicastFlag set, domain
 *     CONFIG_PTP_G8275_2_DOMAIN (G.8275.2 default 44).
 *
 *  Hardware timestamps:
 *   - TX: frames are built here (Ethernet + IPv4 + UDP + PTP) and written
 *     through a second L2TAP fd that has no EtherType filter (L2TAP only
 *     enforces the EtherType for filters > 1500), with a TX-timestamp
 *     record, exactly like the Layer-2 Sync path.
 *   - RX: the EMAC is told to timestamp PTP over IPv4/UDP and, because its
 *     PTP classifier does not catch unicast UDP Delay_Req (verified on the
 *     P4), to timestamp all received frames (en_ts4all). Every received
 *     frame passes through
 *     esp_vfs_l2tap_eth_filter_frame() together with its timestamp; that
 *     function is wrapped at link time (-Wl,--wrap) to record the
 *     timestamp of incoming Delay_Req and to learn the next-hop MAC of each
 *     client. The frame then continues to lwIP unchanged, where UDP sockets
 *     on 319/320 receive the payload.
 *
 *  Included from main.c, so it uses main.c's statics.
 * ============================================================================ */
#ifndef G8275_2_H
#define G8275_2_H

#include "lwip/sockets.h"

#if CONFIG_PTP_G8275_2_ENABLE

#define G2_DOMAIN CONFIG_PTP_G8275_2_DOMAIN
#define G2_MAX_CLIENTS 8
#define G2_MAX_DURATION_S 300          /* grants are capped at this */
#define G2_MIN_LOG_ANNOUNCE (-3)        /* 8/s */
#define G2_MIN_LOG_SYNC (-4)            /* 16/s */
#define G2_MIN_LOG_DELAY (-4)           /* 16/s */
#define G2_MAX_LOG 6                    /* 1 per 64 s */
#define G2_PORT_EVENT 319
#define G2_PORT_GENERAL 320
#define G2_FLAG_UNICAST 0x0400          /* flagField octet 0 bit 2 */
#define G2_TASK_TICK_MS 10              /* = 1 tick at CONFIG_FREERTOS_HZ=100 */

#define PTP_MSG_SIGNALING 0x0C
#define TLV_REQUEST_UNICAST 0x0004
#define TLV_GRANT_UNICAST 0x0005
#define TLV_CANCEL_UNICAST 0x0006
#define TLV_ACK_CANCEL_UNICAST 0x0007

enum { G2_ANN = 0, G2_SYNC = 1, G2_DRESP = 2, G2_NGRANT = 3 };
static const uint8_t g2_grant_msgtype[G2_NGRANT] = {PTP_MSG_ANNOUNCE, PTP_MSG_SYNC, PTP_MSG_DELAY_RESP};
static const int8_t g2_grant_minlog[G2_NGRANT] = {G2_MIN_LOG_ANNOUNCE, G2_MIN_LOG_SYNC, G2_MIN_LOG_DELAY};

typedef struct
{
    bool active;
    int8_t log;          /* logInterMessagePeriod */
    int64_t expire_ms;   /* esp_timer ms */
    int64_t next_ms;     /* next transmission (Announce/Sync) */
    uint16_t seq;
} g2_grant_t;

typedef struct
{
    uint32_t ip;               /* network order, 0 = free */
    uint8_t port_id[10];       /* client's sourcePortIdentity (wire format) */
    g2_grant_t g[G2_NGRANT];
    uint16_t sig_seq;
    int64_t first_ms, last_rx_ms;
    uint32_t sync_tx, ann_tx, dresp_tx, dreq_rx;
} g2_client_t;

static g2_client_t g2_clients[G2_MAX_CLIENTS];
static portMUX_TYPE g2_lock = portMUX_INITIALIZER_UNLOCKED;

/* counters */
static volatile uint32_t g2_signaling_rx = 0, g2_grants = 0, g2_denials = 0, g2_cancels = 0;
static volatile uint32_t g2_sync_tx = 0, g2_ann_tx = 0, g2_dresp_tx = 0, g2_dreq_rx = 0;
static volatile uint32_t g2_dreq_no_ts = 0, g2_tx_no_mac = 0, g2_tx_errors = 0;
static volatile bool g2_running = false;
static volatile uint32_t g2_rx_dreq_frames = 0, g2_rx_dreq_ts = 0; /* seen by the RX hook */

/* ── RX side: filled by the link-time wrapper (emac_rx task) ── */
#define G2_TS_RING 32
typedef struct
{
    uint32_t ip;
    uint16_t seq;
    uint32_t sec, nsec;
} g2_rxts_t;
static g2_rxts_t g2_rxts[G2_TS_RING];
static uint8_t g2_rxts_head = 0;

#define G2_MAC_TABLE 16
typedef struct
{
    uint32_t ip;
    uint8_t mac[6];
} g2_mac_t;
static g2_mac_t g2_macs[G2_MAC_TABLE];
static uint8_t g2_mac_next = 0;
static portMUX_TYPE g2_rx_lock = portMUX_INITIALIZER_UNLOCKED;

static void g2_rx_inspect(const uint8_t *f, size_t len, const eth_mac_time_t *ts)
{
    if (len < 14 + 20 + 8 + 34 || f[12] != 0x08 || f[13] != 0x00)
        return;
    const uint8_t *ip = f + 14;
    size_t ihl = (size_t)(ip[0] & 0x0F) * 4;
    if ((ip[0] >> 4) != 4 || ihl < 20 || ip[9] != 17 || (ip[6] & 0x1F) || ip[7])
        return; /* not IPv4/UDP, or fragmented */
    if (len < 14 + ihl + 8 + 34)
        return;
    const uint8_t *udp = ip + ihl;
    uint16_t dport = (uint16_t)(udp[2] << 8 | udp[3]);
    if (dport != G2_PORT_EVENT && dport != G2_PORT_GENERAL)
        return;
    const uint8_t *ptp = udp + 8;
    if (ptp[4] != G2_DOMAIN)
        return;
    uint32_t src_ip;
    memcpy(&src_ip, ip + 12, 4);

    portENTER_CRITICAL(&g2_rx_lock);
    /* learn next-hop MAC (the router's MAC for off-subnet clients) */
    int slot = -1;
    for (int i = 0; i < G2_MAC_TABLE; i++)
        if (g2_macs[i].ip == src_ip)
        {
            slot = i;
            break;
        }
    if (slot < 0)
    {
        slot = g2_mac_next;
        g2_mac_next = (g2_mac_next + 1) % G2_MAC_TABLE;
        g2_macs[slot].ip = src_ip;
    }
    memcpy(g2_macs[slot].mac, f + 6, 6);
    /* hardware RX timestamp of Delay_Req */
    if (dport == G2_PORT_EVENT && (ptp[0] & 0x0F) == PTP_MSG_DELAY_REQ)
        g2_rx_dreq_frames++;
    if (dport == G2_PORT_EVENT && (ptp[0] & 0x0F) == PTP_MSG_DELAY_REQ && ts &&
        (ts->seconds != 0 || ts->nanoseconds != 0))
    {
        g2_rx_dreq_ts++;
        g2_rxts_t *e = &g2_rxts[g2_rxts_head];
        g2_rxts_head = (g2_rxts_head + 1) % G2_TS_RING;
        e->ip = src_ip;
        e->seq = (uint16_t)(ptp[30] << 8 | ptp[31]);
        e->sec = ts->seconds;
        e->nsec = ts->nanoseconds;
    }
    portEXIT_CRITICAL(&g2_rx_lock);
}

/* Link-time wrapper (see CMakeLists.txt: -Wl,--wrap=esp_vfs_l2tap_eth_filter_frame) */
esp_err_t __real_esp_vfs_l2tap_eth_filter_frame(l2tap_iodriver_handle h, void *buff, size_t *size, void *info);
esp_err_t __wrap_esp_vfs_l2tap_eth_filter_frame(l2tap_iodriver_handle h, void *buff, size_t *size, void *info)
{
    if (buff && size)
        g2_rx_inspect((const uint8_t *)buff, *size, (const eth_mac_time_t *)info);
    return __real_esp_vfs_l2tap_eth_filter_frame(h, buff, size, info);
}

static bool g2_lookup_rxts(uint32_t ip, uint16_t seq, struct timespec *out)
{
    bool found = false;
    portENTER_CRITICAL(&g2_rx_lock);
    for (int i = 0; i < G2_TS_RING; i++)
        if (g2_rxts[i].ip == ip && g2_rxts[i].seq == seq && (g2_rxts[i].sec || g2_rxts[i].nsec))
        {
            out->tv_sec = g2_rxts[i].sec;
            out->tv_nsec = g2_rxts[i].nsec;
            g2_rxts[i].ip = 0;
            found = true;
            break;
        }
    portEXIT_CRITICAL(&g2_rx_lock);
    return found;
}

static bool g2_lookup_mac(uint32_t ip, uint8_t mac[6])
{
    bool found = false;
    portENTER_CRITICAL(&g2_rx_lock);
    for (int i = 0; i < G2_MAC_TABLE; i++)
        if (g2_macs[i].ip == ip)
        {
            memcpy(mac, g2_macs[i].mac, 6);
            found = true;
            break;
        }
    portEXIT_CRITICAL(&g2_rx_lock);
    return found;
}

/* ── TX side ── */
static int g2_tx_fd = -1;
static uint16_t g2_ip_id = 0;

static uint32_t g2_our_ip(void)
{
    esp_netif_ip_info_t ii;
    if (g_eth_netif && esp_netif_get_ip_info(g_eth_netif, &ii) == ESP_OK)
        return ii.ip.addr;
    return 0;
}

/* Build Ethernet/IPv4/UDP around a PTP message and send it with a hardware
 * TX timestamp. Source port = destination port (319 event, 320 general). */
static int g2_send(uint32_t dst_ip, uint16_t port, const void *ptp, size_t ptp_len, struct timespec *tx_ts)
{
    if (g2_tx_fd < 0 || atomic_load(&g_emac_restarting))
        return -1;
    uint8_t mac[6];
    if (!g2_lookup_mac(dst_ip, mac))
    {
        g2_tx_no_mac++;
        return -1;
    }
    uint32_t src_ip = g2_our_ip();
    if (!src_ip)
        return -1;

    uint8_t frame[14 + 20 + 8 + 96];
    size_t ip_len = 20 + 8 + ptp_len;
    if (14 + ip_len > sizeof(frame))
        return -1;
    memcpy(frame, mac, 6);
    memcpy(frame + 6, g_src_mac, 6);
    frame[12] = 0x08;
    frame[13] = 0x00;
    uint8_t *ip = frame + 14;
    ip[0] = 0x45;
    ip[1] = 0xB8; /* DSCP EF (46): timing traffic */
    ip[2] = ip_len >> 8;
    ip[3] = ip_len & 0xFF;
    uint16_t id = g2_ip_id++;
    ip[4] = id >> 8;
    ip[5] = id & 0xFF;
    ip[6] = 0x40; /* DF */
    ip[7] = 0;
    ip[8] = 64;   /* TTL */
    ip[9] = 17;   /* UDP */
    ip[10] = ip[11] = 0;
    memcpy(ip + 12, &src_ip, 4);
    memcpy(ip + 16, &dst_ip, 4);
    uint32_t sum = 0;
    for (int i = 0; i < 20; i += 2)
        sum += (uint32_t)(ip[i] << 8 | ip[i + 1]);
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    sum = ~sum & 0xFFFF;
    ip[10] = sum >> 8;
    ip[11] = sum & 0xFF;
    uint8_t *udp = ip + 20;
    udp[0] = port >> 8;
    udp[1] = port & 0xFF;
    udp[2] = port >> 8;
    udp[3] = port & 0xFF;
    udp[4] = (8 + ptp_len) >> 8;
    udp[5] = (8 + ptp_len) & 0xFF;
    udp[6] = udp[7] = 0; /* no UDP checksum (allowed for IPv4) */
    memcpy(udp + 8, ptp, ptp_len);

    union
    {
        uint8_t buf[L2TAP_IREC_SPACE(sizeof(struct timespec))];
        l2tap_irec_hdr_t align;
    } irec_u;
    memset(&irec_u, 0, sizeof(irec_u));
    l2tap_irec_hdr_t *irec = (l2tap_irec_hdr_t *)irec_u.buf;
    irec->type = L2TAP_IREC_TIME_STAMP;
    irec->len = L2TAP_IREC_LEN(sizeof(struct timespec));
    l2tap_extended_buff_t ext = {
        .info_recs_len = sizeof(irec_u.buf),
        .info_recs_buff = irec_u.buf,
        .buff_len = 14 + ip_len,
        .buff = frame,
    };
    if (g_l2tap_tx_mtx)
        xSemaphoreTake(g_l2tap_tx_mtx, portMAX_DELAY);
    int ret = write(g2_tx_fd, &ext, 0);
    if (ret > 0 && tx_ts && irec->type == L2TAP_IREC_TIME_STAMP)
        memcpy(tx_ts, irec->data, sizeof(struct timespec));
    if (g_l2tap_tx_mtx)
        xSemaphoreGive(g_l2tap_tx_mtx);
    if (ret <= 0)
        g2_tx_errors++;
    return ret;
}

/* The TX fd has no EtherType filter, so it also receives IEEE 802.3
 * length-type (LLC) frames. Nobody wants them; drain so they don't pile up. */
static void g2_drain_tx_fd(void)
{
    if (g2_tx_fd < 0)
        return;
    uint8_t buf[256];
    union
    {
        uint8_t b[L2TAP_IREC_SPACE(sizeof(struct timespec))];
        l2tap_irec_hdr_t align;
    } irec_u;
    for (int i = 0; i < 8; i++)
    {
        memset(&irec_u, 0, sizeof(irec_u));
        l2tap_extended_buff_t ext = {
            .info_recs_len = sizeof(irec_u.b),
            .info_recs_buff = irec_u.b,
            .buff_len = sizeof(buf),
            .buff = buf,
        };
        if (read(g2_tx_fd, &ext, 0) <= 0)
            break;
    }
}

static void g2_header(ptp_header_t *h, uint8_t type, uint16_t len, uint16_t seq, uint16_t flags,
                      int8_t log, uint8_t control)
{
    build_ptp_header(h, type, len, seq, flags | G2_FLAG_UNICAST, log, control);
    h->domain_number = G2_DOMAIN;
}

/* ── Signaling (unicast negotiation) ── */
static int g2_client_find(uint32_t ip, bool create)
{
    int free_slot = -1;
    for (int i = 0; i < G2_MAX_CLIENTS; i++)
    {
        if (g2_clients[i].ip == ip)
            return i;
        if (g2_clients[i].ip == 0 && free_slot < 0)
            free_slot = i;
    }
    if (create && free_slot >= 0)
    {
        memset(&g2_clients[free_slot], 0, sizeof(g2_clients[free_slot]));
        g2_clients[free_slot].ip = ip;
        g2_clients[free_slot].first_ms = esp_timer_get_time() / 1000;
        return free_slot;
    }
    return -1;
}

static int g2_grant_index(uint8_t msgtype)
{
    for (int i = 0; i < G2_NGRANT; i++)
        if (g2_grant_msgtype[i] == msgtype)
            return i;
    return -1;
}

static void g2_handle_signaling(uint32_t ip, const uint8_t *m, size_t len)
{
    if (len < 44 || (m[0] & 0x0F) != PTP_MSG_SIGNALING || m[4] != G2_DOMAIN)
        return;
    g2_signaling_rx++;
    int64_t now = esp_timer_get_time() / 1000;

    uint8_t resp[44 + 8 * 6];
    size_t rlen = 44;
    size_t off = 44;

    portENTER_CRITICAL(&g2_lock);
    int ci = g2_client_find(ip, true);
    portEXIT_CRITICAL(&g2_lock);

    while (off + 4 <= len && rlen + 10 <= sizeof(resp))
    {
        uint16_t tlv = (uint16_t)(m[off] << 8 | m[off + 1]);
        uint16_t tlen = (uint16_t)(m[off + 2] << 8 | m[off + 3]);
        const uint8_t *v = m + off + 4;
        if (off + 4 + tlen > len)
            break;
        if (tlv == TLV_REQUEST_UNICAST && tlen >= 6)
        {
            uint8_t mt = v[0] >> 4;
            int8_t lg = (int8_t)v[1];
            uint32_t dur = (uint32_t)v[2] << 24 | (uint32_t)v[3] << 16 | (uint32_t)v[4] << 8 | v[5];
            int gi = g2_grant_index(mt);
            bool ok = ci >= 0 && gi >= 0 && lg >= g2_grant_minlog[gi] && lg <= G2_MAX_LOG && dur > 0;
            if (ok && dur > G2_MAX_DURATION_S)
                dur = G2_MAX_DURATION_S;
            if (ok)
            {
                portENTER_CRITICAL(&g2_lock);
                g2_client_t *c = &g2_clients[ci];
                g2_grant_t *g = &c->g[gi];
                bool was = g->active;
                g->active = true;
                g->log = lg;
                g->expire_ms = now + (int64_t)dur * 1000;
                if (!was)
                    g->next_ms = now;
                memcpy(c->port_id, m + 20, 10);
                c->last_rx_ms = now;
                portEXIT_CRITICAL(&g2_lock);
                g2_grants++;
            }
            else
            {
                g2_denials++;
                dur = 0;
            }
            uint8_t *t = resp + rlen;
            t[0] = TLV_GRANT_UNICAST >> 8; t[1] = TLV_GRANT_UNICAST & 0xFF;
            t[2] = 0; t[3] = 8;
            t[4] = v[0] & 0xF0;
            t[5] = (uint8_t)lg;
            t[6] = dur >> 24; t[7] = dur >> 16; t[8] = dur >> 8; t[9] = dur;
            t[10] = 0;
            t[11] = ok ? 1 : 0; /* renewalInvited */
            rlen += 12;
        }
        else if (tlv == TLV_CANCEL_UNICAST && tlen >= 2)
        {
            int gi = g2_grant_index(v[0] >> 4);
            if (ci >= 0 && gi >= 0)
            {
                portENTER_CRITICAL(&g2_lock);
                g2_clients[ci].g[gi].active = false;
                portEXIT_CRITICAL(&g2_lock);
            }
            g2_cancels++;
            uint8_t *t = resp + rlen;
            t[0] = TLV_ACK_CANCEL_UNICAST >> 8; t[1] = TLV_ACK_CANCEL_UNICAST & 0xFF;
            t[2] = 0; t[3] = 2;
            t[4] = v[0] & 0xF0;
            t[5] = 0;
            rlen += 6;
        }
        off += 4 + tlen;
    }
    if (rlen == 44)
        return; /* nothing to answer */

    uint16_t seq = 0;
    if (ci >= 0)
    {
        portENTER_CRITICAL(&g2_lock);
        seq = g2_clients[ci].sig_seq++;
        portEXIT_CRITICAL(&g2_lock);
    }
    g2_header((ptp_header_t *)resp, PTP_MSG_SIGNALING, (uint16_t)rlen, seq, 0, 0x7F, 0x05);
    memcpy(resp + 34, m + 20, 10); /* targetPortIdentity = requester */
    g2_send(ip, G2_PORT_GENERAL, resp, rlen, NULL);
}

static void g2_handle_delay_req(uint32_t ip, const uint8_t *m, size_t len)
{
    if (len < 44 || (m[0] & 0x0F) != PTP_MSG_DELAY_REQ || m[4] != G2_DOMAIN)
        return;
    g2_dreq_rx++;
    int64_t now = esp_timer_get_time() / 1000;
    int8_t lg = 0;
    portENTER_CRITICAL(&g2_lock);
    int ci = g2_client_find(ip, false);
    bool granted = ci >= 0 && g2_clients[ci].g[G2_DRESP].active && g2_clients[ci].g[G2_DRESP].expire_ms > now;
    if (granted)
    {
        lg = g2_clients[ci].g[G2_DRESP].log;
        g2_clients[ci].dreq_rx++;
        g2_clients[ci].last_rx_ms = now;
    }
    portEXIT_CRITICAL(&g2_lock);
    if (!granted)
        return;

    uint16_t seq = (uint16_t)(m[30] << 8 | m[31]);
    struct timespec rx;
    if (!g2_lookup_rxts(ip, seq, &rx))
    {
        g2_dreq_no_ts++;
        return;
    }
    ptp_delay_resp_msg_t resp;
    g2_header(&resp.hdr, PTP_MSG_DELAY_RESP, sizeof(resp), seq, 0, lg, 0x03);
    memcpy(&resp.hdr.correction_field, m + 8, 8); /* echo correctionField */
    encode_ptp_timestamp(&resp.receive_timestamp, &rx);
    memcpy(&resp.requesting_port_id, m + 20, 10);
    if (g2_send(ip, G2_PORT_GENERAL, &resp, sizeof(resp), NULL) > 0)
    {
        g2_dresp_tx++;
        portENTER_CRITICAL(&g2_lock);
        if (g2_clients[ci].ip == ip)
            g2_clients[ci].dresp_tx++;
        portEXIT_CRITICAL(&g2_lock);
    }
}

/* ── periodic Announce / Sync ── */
static void g2_send_announce(uint32_t ip, uint16_t seq, int8_t lg)
{
    ptp_announce_msg_t ann = {0};
    uint8_t cc = advertised_clock_class();
    uint16_t flags = 0;
    if (cc != 248)
    {
        flags |= PTP_FLAG_UTC_OFFSET_VALID | PTP_FLAG_PTP_TIMESCALE;
        if (cc == 6)
            flags |= PTP_FLAG_TIME_TRACEABLE | PTP_FLAG_FREQ_TRACEABLE;
    }
    g2_header(&ann.hdr, PTP_MSG_ANNOUNCE, sizeof(ann), seq, flags, lg, 0x05);
    struct timespec now;
    emac_get_time(&now);
    encode_ptp_timestamp(&ann.origin_timestamp, &now);
    ann.current_utc_offset = htons(g_utc_offset);
    ann.grandmaster_priority1 = 128; /* G.8275.2: fixed */
    ann.grandmaster_clock_class = cc;
    ann.grandmaster_clock_accuracy = (cc == 6) ? 0x21 : (cc == 7) ? 0x23 : 0xFE;
    ann.grandmaster_clock_variance = htons(0xFFFF);
    ann.grandmaster_priority2 = atomic_load(&g_priority2);
    memcpy(ann.grandmaster_identity, g_clock_id, 8);
    ann.steps_removed = 0;
    ann.time_source = (cc == 6) ? 0x20 : 0xA0;
    if (g2_send(ip, G2_PORT_GENERAL, &ann, sizeof(ann), NULL) > 0)
        g2_ann_tx++;
}

static bool g2_send_sync(uint32_t ip, uint16_t seq, int8_t lg)
{
    ptp_sync_msg_t sync = {0};
    g2_header(&sync.hdr, PTP_MSG_SYNC, sizeof(sync), seq, PTP_FLAG_TWO_STEP, lg, 0x00);
    struct timespec t1 = {0};
    if (g2_send(ip, G2_PORT_EVENT, &sync, sizeof(sync), &t1) <= 0)
        return false;
    if (t1.tv_sec == 0 && t1.tv_nsec == 0)
    {
        atomic_fetch_add(&g_ptp_txts_fallback, 1);
        emac_get_time(&t1);
    }
    ptp_sync_msg_t fu = {0};
    g2_header(&fu.hdr, PTP_MSG_FOLLOW_UP, sizeof(fu), seq, 0, lg, 0x02);
    encode_ptp_timestamp(&fu.origin_timestamp, &t1);
    g2_send(ip, G2_PORT_GENERAL, &fu, sizeof(fu), NULL);
    g2_sync_tx++;
    return true;
}

static int64_t g2_interval_ms(int8_t lg)
{
    return lg >= 0 ? 1000LL << lg : 1000LL >> (-lg);
}

static void g2_tx_task(void *arg)
{
    TickType_t wake = xTaskGetTickCount();
    TickType_t period = pdMS_TO_TICKS(G2_TASK_TICK_MS);
    if (period == 0)
        period = 1; /* xTaskDelayUntil asserts on a zero period */
    while (1)
    {
        vTaskDelayUntil(&wake, period);
        g2_drain_tx_fd();
        if (!atomic_load(&g_link_up) || !atomic_load(&g_phc_ready))
            continue;
        int64_t now = esp_timer_get_time() / 1000;
        for (int i = 0; i < G2_MAX_CLIENTS; i++)
        {
            uint32_t ip;
            bool do_ann = false, do_sync = false;
            uint16_t ann_seq = 0, sync_seq = 0;
            int8_t ann_log = 0, sync_log = 0;
            portENTER_CRITICAL(&g2_lock);
            g2_client_t *c = &g2_clients[i];
            ip = c->ip;
            if (ip)
            {
                bool any = false;
                for (int g = 0; g < G2_NGRANT; g++)
                {
                    if (c->g[g].active && c->g[g].expire_ms <= now)
                        c->g[g].active = false;
                    any |= c->g[g].active;
                }
                if (!any && now - c->last_rx_ms > 60000)
                {
                    c->ip = 0; /* forget idle client */
                    ip = 0;
                }
            }
            if (ip)
            {
                g2_grant_t *a = &c->g[G2_ANN], *s = &c->g[G2_SYNC];
                if (a->active && now >= a->next_ms)
                {
                    do_ann = true;
                    ann_seq = a->seq++;
                    ann_log = a->log;
                    a->next_ms += g2_interval_ms(a->log);
                    if (a->next_ms < now)
                        a->next_ms = now + g2_interval_ms(a->log);
                }
                if (s->active && now >= s->next_ms && g_ever_locked)
                {
                    do_sync = true;
                    sync_seq = s->seq++;
                    sync_log = s->log;
                    s->next_ms += g2_interval_ms(s->log);
                    if (s->next_ms < now)
                        s->next_ms = now + g2_interval_ms(s->log);
                }
            }
            portEXIT_CRITICAL(&g2_lock);
            if (do_ann)
            {
                g2_send_announce(ip, ann_seq, ann_log);
                portENTER_CRITICAL(&g2_lock);
                if (g2_clients[i].ip == ip) g2_clients[i].ann_tx++;
                portEXIT_CRITICAL(&g2_lock);
            }
            if (do_sync && g2_send_sync(ip, sync_seq, sync_log))
            {
                portENTER_CRITICAL(&g2_lock);
                if (g2_clients[i].ip == ip) g2_clients[i].sync_tx++;
                portEXIT_CRITICAL(&g2_lock);
            }
        }
    }
}

static int g2_open_udp(uint16_t port)
{
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0)
        return -1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0)
    {
        close(s);
        return -1;
    }
    return s;
}

static void g2_rx_task(void *arg)
{
    int s_ev = g2_open_udp(G2_PORT_EVENT);
    int s_gen = g2_open_udp(G2_PORT_GENERAL);
    if (s_ev < 0 || s_gen < 0)
    {
        ESP_LOGE("G8275.2", "cannot bind UDP 319/320 (errno %d)", errno);
        vTaskDelete(NULL);
        return;
    }
    g2_running = true;
    ESP_LOGI("G8275.2", "G.8275.2 master on UDP 319/320, domain %d", G2_DOMAIN);
    uint8_t buf[256];
    while (1)
    {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(s_ev, &rf);
        FD_SET(s_gen, &rf);
        int mx = s_ev > s_gen ? s_ev : s_gen;
        if (select(mx + 1, &rf, NULL, NULL, NULL) <= 0)
            continue;
        for (int k = 0; k < 2; k++)
        {
            int s = k ? s_gen : s_ev;
            if (!FD_ISSET(s, &rf))
                continue;
            struct sockaddr_in src;
            socklen_t sl = sizeof(src);
            int n = recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&src, &sl);
            if (n <= 0)
                continue;
            if (s == s_ev)
                g2_handle_delay_req(src.sin_addr.s_addr, buf, (size_t)n);
            else
                g2_handle_signaling(src.sin_addr.s_addr, buf, (size_t)n);
        }
    }
}

/* Call after the PHC is enabled (and again after every PHC re-enable). */
static void g2_enable_udp_timestamping(void)
{
    EMAC_PTP.timestamp_ctrl.en_proc_ptp_ipv4_udp = 1;
    EMAC_PTP.timestamp_ctrl.en_ts4all = 1;
}

static void g8275_2_start(void)
{
    g2_tx_fd = open("/dev/net/tap", O_RDWR | O_NONBLOCK);
    bool ts_en = true;
    if (g2_tx_fd < 0 || ioctl(g2_tx_fd, L2TAP_S_DEVICE_DRV_HNDL, g_eth_hndl) < 0 ||
        ioctl(g2_tx_fd, L2TAP_S_TIMESTAMP_EN, &ts_en) < 0)
    {
        ESP_LOGE("G8275.2", "L2TAP TX fd setup failed: %s", strerror(errno));
        if (g2_tx_fd >= 0)
            close(g2_tx_fd);
        g2_tx_fd = -1;
        return;
    }
    g2_enable_udp_timestamping();
    task_create_tracked(g2_rx_task, "g2_rx", 4096, NULL, 6, NULL);
    task_create_tracked(g2_tx_task, "g2_tx", 4096, NULL, 5, NULL);
}

static int g2_active_clients(void)
{
    int n = 0;
    int64_t now = esp_timer_get_time() / 1000;
    portENTER_CRITICAL(&g2_lock);
    for (int i = 0; i < G2_MAX_CLIENTS; i++)
        if (g2_clients[i].ip)
            for (int g = 0; g < G2_NGRANT; g++)
                if (g2_clients[i].g[g].active && g2_clients[i].g[g].expire_ms > now)
                {
                    n++;
                    break;
                }
    portEXIT_CRITICAL(&g2_lock);
    return n;
}

#else /* !CONFIG_PTP_G8275_2_ENABLE */
static inline void g8275_2_start(void) {}
static inline void g2_enable_udp_timestamping(void) {}
#endif

#endif /* G8275_2_H */
