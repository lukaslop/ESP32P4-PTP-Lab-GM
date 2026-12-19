/* ============================================================================
 *  g8275_1.h  --  ITU-T G.8275.1 master port (Layer-2 multicast)
 *
 *  A second PTP "port" on the same Ethernet interface, next to the
 *  default-profile port (domain 0) in main.c:
 *    - domain CONFIG_PTP_G8275_1_DOMAIN (24..43, default 24)
 *    - destination 01-80-C2-00-00-0E (non-forwardable, default) or
 *      01-1B-19-00-00-00 (forwardable), see Kconfig
 *    - Sync + Follow_Up 16/s (two-step), Announce 8/s
 *    - E2E: every Delay_Req in our domain is answered with a Delay_Resp
 *      (logMessageInterval -4 = the 16/s minimum Delay_Req interval)
 *    - master-only: we are a GNSS grandmaster (T-GM); Announces from other
 *      clocks in this domain are ignored, there is no BMCA on this port
 *
 *  Announce dataset per G.8275.1 for a T-GM: priority1 128, priority2 128,
 *  clockClass 6 (locked) / 7 (holdover) / 248 (never locked), clockAccuracy
 *  0x21 (100 ns) when locked, offsetScaledLogVariance 0x4E5D when locked,
 *  timeSource GNSS.
 *
 *  RX: ptp_rx_task (main.c) reads every 0x88F7 frame from the shared L2TAP fd
 *  and hands frames in our domain to g1_rx(). TX uses l2tap_send_ptp_to(),
 *  which returns the hardware TX timestamp of each frame synchronously.
 *
 *  Included from main.c right before app_main (like g8275_2.h).
 * ============================================================================ */
#ifndef G8275_1_H
#define G8275_1_H


#define G1_DOMAIN ((int)CFG_I(PTP_G1_DOMAIN)) /* setting ptp.g8275_1_domain */
#define G1_LOG_SYNC (-4)      /* 16/s */
#define G1_LOG_ANNOUNCE (-3)  /* 8/s */
#define G1_LOG_DELAY_REQ (-4) /* 16/s, advertised in Delay_Resp */
#define G1_SYNC_US 62500
#define G1_ANNOUNCE_US 125000
#define G1_PEER_MAX 8
#define G1_PEER_TIMEOUT_MS 30000

/* setting ptp.g8275_1_mac: forwardable / non-forwardable */
static const uint8_t g1_mac_fwd[6] = {0x01, 0x1B, 0x19, 0x00, 0x00, 0x00};
static const uint8_t g1_mac_nonfwd[6] = {0x01, 0x80, 0xC2, 0x00, 0x00, 0x0E};
#define G1_MCAST_MAC (CFG_I(PTP_G1_MAC) ? g1_mac_fwd : g1_mac_nonfwd)

typedef struct
{
    struct timespec rx_hw_ts;
    ptp_port_id_t req_port_id;
    uint16_t req_seq;
    int64_t req_correction; /* raw on-wire value, echoed verbatim */
    uint8_t src_mac[6];
} g1_dreq_job_t;

typedef struct
{
    uint8_t clock_id[8];
    uint16_t port;
    uint8_t mac[6];
    int64_t last_ms;
    uint32_t dreq;
} g1_peer_t;

static QueueHandle_t g1_q = NULL;
static g1_peer_t g1_peers[G1_PEER_MAX];
static portMUX_TYPE g1_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool g1_running = false;
static uint16_t g1_sync_seq = 0, g1_ann_seq = 0;
static _Atomic uint32_t g1_sync_tx = 0, g1_ann_tx = 0, g1_dreq_rx = 0, g1_dresp_tx = 0;
static _Atomic uint32_t g1_dreq_no_ts = 0, g1_dreq_drops = 0, g1_txts_fallback = 0;
static _Atomic uint32_t g1_foreign_announce = 0, g1_tx_errors = 0;

static void g1_header(ptp_header_t *h, uint8_t msg_type, uint16_t len, uint16_t seq,
                      uint16_t flags, int8_t log, uint8_t control)
{
    memset(h, 0, sizeof(*h));
    h->msg_type_transport = msg_type & 0x0F;
    h->version_ptp = 0x02;
    h->msg_length = htons(len);
    h->domain_number = G1_DOMAIN;
    h->flags = htons(flags);
    memcpy(h->source_port_id.clock_identity, g_clock_id, 8);
    h->source_port_id.port_number = htons(1);
    h->sequence_id = htons(seq);
    h->control = control;
    h->log_msg_interval = log;
}

/* Called from ptp_rx_task for every PTPv2 frame in G1_DOMAIN. No I/O here. */
static void g1_rx(const uint8_t *eth_frame, size_t eth_len, const struct timespec *hw_ts)
{
    if (!g1_running || eth_len < 14 + sizeof(ptp_header_t))
        return;
    const uint8_t *ptp = eth_frame + 14;
    uint8_t msg_type = ptp[0] & 0x0F;
    if (msg_type == PTP_MSG_ANNOUNCE)
    {
        atomic_fetch_add(&g1_foreign_announce, 1);
        return;
    }
    if (msg_type != PTP_MSG_DELAY_REQ || eth_len < 14 + sizeof(ptp_delay_req_msg_t))
        return;
    atomic_fetch_add(&g1_dreq_rx, 1);
    if (hw_ts->tv_sec == 0 && hw_ts->tv_nsec == 0)
    {
        atomic_fetch_add(&g1_dreq_no_ts, 1); /* never answer with a bogus timestamp */
        return;
    }
    const ptp_delay_req_msg_t *req = (const ptp_delay_req_msg_t *)ptp;
    g1_dreq_job_t job;
    job.rx_hw_ts = *hw_ts;
    job.req_port_id = req->hdr.source_port_id;
    job.req_seq = ntohs(req->hdr.sequence_id);
    job.req_correction = req->hdr.correction_field;
    memcpy(job.src_mac, eth_frame + 6, 6);
    if (g1_q == NULL || xQueueSend(g1_q, &job, 0) != pdTRUE)
        atomic_fetch_add(&g1_dreq_drops, 1);
}

static void g1_peer_seen(const g1_dreq_job_t *job)
{
    int64_t now = esp_timer_get_time() / 1000;
    uint16_t port = ntohs(job->req_port_id.port_number);
    portENTER_CRITICAL(&g1_lock);
    int slot = -1, oldest = 0;
    for (int i = 0; i < G1_PEER_MAX; i++)
    {
        if (g1_peers[i].last_ms && g1_peers[i].port == port &&
            memcmp(g1_peers[i].clock_id, job->req_port_id.clock_identity, 8) == 0)
        {
            slot = i;
            break;
        }
        if (g1_peers[i].last_ms < g1_peers[oldest].last_ms)
            oldest = i;
    }
    if (slot < 0)
    {
        slot = oldest;
        memcpy(g1_peers[slot].clock_id, job->req_port_id.clock_identity, 8);
        g1_peers[slot].port = port;
        g1_peers[slot].dreq = 0;
    }
    memcpy(g1_peers[slot].mac, job->src_mac, 6);
    g1_peers[slot].last_ms = now;
    g1_peers[slot].dreq++;
    portEXIT_CRITICAL(&g1_lock);
}

static int g1_active_peers(void)
{
    int64_t now = esp_timer_get_time() / 1000;
    int n = 0;
    portENTER_CRITICAL(&g1_lock);
    for (int i = 0; i < G1_PEER_MAX; i++)
        if (g1_peers[i].last_ms && now - g1_peers[i].last_ms < G1_PEER_TIMEOUT_MS)
            n++;
    portEXIT_CRITICAL(&g1_lock);
    return n;
}

static void g1_send_delay_resp(const g1_dreq_job_t *job)
{
    ptp_delay_resp_msg_t resp = {0};
    g1_header(&resp.hdr, PTP_MSG_DELAY_RESP, sizeof(resp), job->req_seq, 0, G1_LOG_DELAY_REQ, 0x03);
    resp.hdr.correction_field = job->req_correction;
    encode_ptp_timestamp(&resp.receive_timestamp, &job->rx_hw_ts);
    resp.requesting_port_id = job->req_port_id;
    if (l2tap_send_ptp_to(G1_MCAST_MAC, &resp, sizeof(resp), NULL) > 0)
        atomic_fetch_add(&g1_dresp_tx, 1);
    else
        atomic_fetch_add(&g1_tx_errors, 1);
    g1_peer_seen(job);
}

static void g1_send_sync(void)
{
    uint16_t seq = g1_sync_seq++;
    ptp_sync_msg_t sync = {0};
    g1_header(&sync.hdr, PTP_MSG_SYNC, sizeof(sync), seq, PTP_FLAG_TWO_STEP, G1_LOG_SYNC, 0x00);
    struct timespec t1 = {0};
    if (l2tap_send_ptp_to(G1_MCAST_MAC, &sync, sizeof(sync), &t1) <= 0)
    {
        atomic_fetch_add(&g1_tx_errors, 1);
        return;
    }
    if (t1.tv_sec == 0 && t1.tv_nsec == 0)
    {
        atomic_fetch_add(&g1_txts_fallback, 1);
        emac_get_time(&t1);
    }
    ptp_sync_msg_t fu = {0};
    g1_header(&fu.hdr, PTP_MSG_FOLLOW_UP, sizeof(fu), seq, 0, G1_LOG_SYNC, 0x02);
    encode_ptp_timestamp(&fu.origin_timestamp, &t1);
    if (l2tap_send_ptp_to(G1_MCAST_MAC, &fu, sizeof(fu), NULL) <= 0)
        atomic_fetch_add(&g1_tx_errors, 1);
    atomic_fetch_add(&g1_sync_tx, 1);
}

static void g1_send_announce(void)
{
    uint8_t cc = advertised_clock_class();
    uint16_t flags = 0;
    if (cc != 248) /* same gating as the default-profile port, see send_announce() */
    {
        flags |= PTP_FLAG_UTC_OFFSET_VALID | PTP_FLAG_PTP_TIMESCALE;
        if (cc == 6)
            flags |= PTP_FLAG_TIME_TRACEABLE | PTP_FLAG_FREQ_TRACEABLE;
    }
    ptp_announce_msg_t ann = {0};
    g1_header(&ann.hdr, PTP_MSG_ANNOUNCE, sizeof(ann), g1_ann_seq++, flags, G1_LOG_ANNOUNCE, 0x05);
    struct timespec now;
    emac_get_time(&now);
    encode_ptp_timestamp(&ann.origin_timestamp, &now);
    ann.current_utc_offset = htons(g_utc_offset);
    ann.grandmaster_priority1 = 128; /* fixed by G.8275.1 */
    ann.grandmaster_clock_class = cc;
    ann.grandmaster_clock_accuracy = (cc == 6) ? 0x21 : 0xFE;
    ann.grandmaster_clock_variance = htons(cc == 6 ? 0x4E5D : 0xFFFF);
    ann.grandmaster_priority2 = 128;
    memcpy(ann.grandmaster_identity, g_clock_id, 8);
    ann.steps_removed = 0;
    ann.time_source = (cc == 6) ? 0x20 : 0xA0;
    if (l2tap_send_ptp_to(G1_MCAST_MAC, &ann, sizeof(ann), NULL) > 0)
        atomic_fetch_add(&g1_ann_tx, 1);
    else
        atomic_fetch_add(&g1_tx_errors, 1);
}

/* One task does all G.8275.1 TX. It sleeps on the Delay_Req queue until the
 * next Sync/Announce is due, so Delay_Resp goes out immediately and Sync /
 * Announce keep their schedule (to the 10 ms FreeRTOS tick: 62.5 ms Sync
 * spacing becomes 60/70 ms, which G.8275.1 tolerates). */
static void g1_task(void *arg)
{
    (void)arg;
    while (!atomic_load(&g_l2tap_ready))
        vTaskDelay(pdMS_TO_TICKS(500));
    int64_t next_sync = esp_timer_get_time(), next_ann = next_sync;
    g1_running = true;
    ESP_LOGI("G8275.1", "G.8275.1 master: domain %d, dst %02x-%02x-%02x-%02x-%02x-%02x",
             G1_DOMAIN, G1_MCAST_MAC[0], G1_MCAST_MAC[1], G1_MCAST_MAC[2],
             G1_MCAST_MAC[3], G1_MCAST_MAC[4], G1_MCAST_MAC[5]);
    while (1)
    {
        int64_t now = esp_timer_get_time();
        int64_t due = next_sync < next_ann ? next_sync : next_ann;
        TickType_t wait = 0;
        if (due > now)
            wait = pdMS_TO_TICKS((due - now + 999) / 1000);
        g1_dreq_job_t job;
        if (xQueueReceive(g1_q, &job, wait) == pdTRUE)
        {
            if (atomic_load(&g_link_up))
                g1_send_delay_resp(&job);
            continue;
        }
        now = esp_timer_get_time();
        bool up = atomic_load(&g_link_up);
        if (now >= next_sync)
        {
            if (up && g_ever_locked) /* no Sync before the PHC holds GNSS time */
                g1_send_sync();
            next_sync += G1_SYNC_US;
            if (next_sync < now) /* stalled (e.g. link down): resync schedule */
                next_sync = now + G1_SYNC_US;
        }
        if (now >= next_ann)
        {
            if (up)
                g1_send_announce();
            next_ann += G1_ANNOUNCE_US;
            if (next_ann < now)
                next_ann = now + G1_ANNOUNCE_US;
        }
    }
}

/* Called from on_link_up: accept frames to the non-forwardable address too. */
static void g1_add_mac_filter(void)
{
    uint8_t mac[6];
    memcpy(mac, G1_MCAST_MAC, 6);
    esp_err_t err = esp_eth_ioctl(g_eth_hndl, ETH_CMD_ADD_MAC_FILTER, mac);
    if (err != ESP_OK)
        ESP_LOGW("G8275.1", "multicast filter add: %s", esp_err_to_name(err));
}

static void g8275_1_start(void)
{
    g1_q = xQueueCreate(16, sizeof(g1_dreq_job_t));
    if (g1_q == NULL)
    {
        ESP_LOGE("G8275.1", "queue allocation failed");
        return;
    }
    /* Priority 5: below the timing core (pps/servo), same as the L2 port */
    task_create_tracked(g1_task, "g8275_1", 4096, NULL, 5, NULL);
}

#endif /* G8275_1_H */
