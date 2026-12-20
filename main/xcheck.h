/* ============================================================================
 *  xcheck.h  --  cross-check against another grandmaster on the LAN
 *
 *  When BMCA has made another master the active one on the Layer-2 default
 *  domain (this unit is passive), this unit measures that master like a PTP
 *  slave, but only to report: Sync/Follow_Up give t1/t2, its own Delay_Req
 *  every 2 s gives t3/t4, and
 *      delay  = ((t2 - t1) + (t4 - t3)) / 2
 *      offset = (t2 - t1) - delay        (this clock minus the other one)
 *  with the transparent-clock corrections of Sync/Follow_Up and Delay_Resp.
 *  Two GNSS-disciplined units should agree to within tens of ns; a larger
 *  or drifting offset shows a problem in one of the two timing chains.
 *  Setting ptp.xcheck. Part of main.c's translation unit (included there).
 * ============================================================================ */
#ifndef XCHECK_H
#define XCHECK_H

#define XCHECK_DREQ_MS 2000
#define XCHECK_HIST 64

typedef struct
{
    bool valid;
    uint8_t peer[8];      /* clock identity of the measured master */
    int64_t offset_ns;    /* last: this clock minus the peer */
    int64_t delay_ns;     /* last mean path delay */
    int64_t updated_ms;   /* esp_timer ms of the last result */
    uint32_t results;     /* since boot */
    double mean_ns, sd_ns; /* over the last XCHECK_HIST results */
    int n;
} xcheck_info_t;

static portMUX_TYPE s_xc_lock = portMUX_INITIALIZER_UNLOCKED;
static xcheck_info_t s_xc;
static int64_t s_xc_hist[XCHECK_HIST];
static int s_xc_hidx;
/* in-flight state (ptp_rx_task / ptp_tx_task) */
static uint8_t s_xc_sync_src[8];
static uint16_t s_xc_sync_seq;
static struct timespec s_xc_t2;   /* Sync receive, our clock */
static int64_t s_xc_sync_corr;    /* Sync + Follow_Up correction, ns */
static bool s_xc_have_t2;
static int64_t s_xc_t21_ns;       /* t2 - t1 - corrections of the last pair */
static bool s_xc_have_t21;
static uint16_t s_xc_dreq_seq;
static struct timespec s_xc_t3;
static bool s_xc_t3_valid;
static int64_t s_xc_last_dreq_ms;

static int64_t xc_ts_ns(const ptp_timestamp_t *t)
{
    uint64_t sec = ((uint64_t)t->seconds_msb[0] << 40) | ((uint64_t)t->seconds_msb[1] << 32) |
                   ((uint64_t)t->seconds_lsb[0] << 24) | ((uint64_t)t->seconds_lsb[1] << 16) |
                   ((uint64_t)t->seconds_lsb[2] << 8) | t->seconds_lsb[3];
    uint32_t ns = ((uint32_t)t->nanoseconds[0] << 24) | ((uint32_t)t->nanoseconds[1] << 16) |
                  ((uint32_t)t->nanoseconds[2] << 8) | t->nanoseconds[3];
    return (int64_t)sec * 1000000000LL + ns;
}

static int64_t xc_corr_ns(int64_t raw_be) /* correctionField: big-endian, ns << 16 */
{
    return (int64_t)__builtin_bswap64((uint64_t)raw_be) >> 16;
}

static int64_t xc_tspec_ns(const struct timespec *t) { return (int64_t)t->tv_sec * 1000000000LL + t->tv_nsec; }

static void xc_result(int64_t t21, int64_t t43)
{
    int64_t delay = (t21 + t43) / 2;
    int64_t off = t21 - delay;
    if (delay < 0 || delay > 1000000 || llabs(off) > 1000000000LL)
        return; /* nonsense (restart, wrong pairing) */
    portENTER_CRITICAL(&s_xc_lock);
    s_xc.valid = true;
    memcpy(s_xc.peer, s_xc_sync_src, 8);
    s_xc.offset_ns = off;
    s_xc.delay_ns = delay;
    s_xc.updated_ms = esp_timer_get_time() / 1000;
    s_xc.results++;
    s_xc_hist[s_xc_hidx] = off;
    s_xc_hidx = (s_xc_hidx + 1) % XCHECK_HIST;
    if (s_xc.n < XCHECK_HIST)
        s_xc.n++;
    double m = 0, v = 0;
    for (int i = 0; i < s_xc.n; i++)
        m += s_xc_hist[i];
    m /= s_xc.n;
    for (int i = 0; i < s_xc.n; i++)
        v += (s_xc_hist[i] - m) * (s_xc_hist[i] - m);
    s_xc.mean_ns = m;
    s_xc.sd_ns = s_xc.n > 1 ? sqrt(v / (s_xc.n - 1)) : 0;
    portEXIT_CRITICAL(&s_xc_lock);
}

/* ptp_rx_task, domain 0, while passive: Sync, Follow_Up, Delay_Resp */
static void xcheck_rx(uint8_t msg_type, const uint8_t *ptp, size_t len, const struct timespec *hw_ts)
{
    if (!CFG_I(PTP_XCHECK) || g_i_am_master || len < sizeof(ptp_header_t))
        return;
    const ptp_header_t *h = (const ptp_header_t *)ptp;
    uint16_t seq = ntohs(h->sequence_id);
    if (msg_type == PTP_MSG_SYNC && len >= sizeof(ptp_sync_msg_t))
    {
        memcpy(s_xc_sync_src, h->source_port_id.clock_identity, 8);
        s_xc_sync_seq = seq;
        s_xc_t2 = *hw_ts;
        s_xc_sync_corr = xc_corr_ns(h->correction_field);
        s_xc_have_t2 = true;
        if (!(ntohs(h->flags) & 0x0200)) /* one-step: t1 in the Sync itself */
        {
            const ptp_sync_msg_t *m = (const ptp_sync_msg_t *)ptp;
            s_xc_t21_ns = xc_tspec_ns(&s_xc_t2) - xc_ts_ns(&m->origin_timestamp) - s_xc_sync_corr;
            s_xc_have_t21 = true;
            s_xc_have_t2 = false;
        }
        return;
    }
    if (msg_type == PTP_MSG_FOLLOW_UP && len >= sizeof(ptp_sync_msg_t) && s_xc_have_t2 && seq == s_xc_sync_seq &&
        !memcmp(h->source_port_id.clock_identity, s_xc_sync_src, 8))
    {
        const ptp_sync_msg_t *m = (const ptp_sync_msg_t *)ptp;
        s_xc_t21_ns = xc_tspec_ns(&s_xc_t2) - xc_ts_ns(&m->origin_timestamp) - s_xc_sync_corr -
                      xc_corr_ns(h->correction_field);
        s_xc_have_t21 = true;
        s_xc_have_t2 = false;
        return;
    }
    if (msg_type == PTP_MSG_DELAY_RESP && len >= sizeof(ptp_delay_resp_msg_t) && s_xc_t3_valid &&
        seq == s_xc_dreq_seq)
    {
        const ptp_delay_resp_msg_t *m = (const ptp_delay_resp_msg_t *)ptp;
        if (memcmp(m->requesting_port_id.clock_identity, g_clock_id, 8))
            return; /* answer to another client */
        s_xc_t3_valid = false;
        int64_t t43 = xc_ts_ns(&m->receive_timestamp) - xc_tspec_ns(&s_xc_t3) - xc_corr_ns(h->correction_field);
        if (s_xc_have_t21)
            xc_result(s_xc_t21_ns, t43);
    }
}

/* ptp_tx_task, while passive: our Delay_Req every 2 s */
static void xcheck_tick(void)
{
    if (!CFG_I(PTP_XCHECK) || g_i_am_master || !s_xc_have_t21)
        return;
    int64_t now = esp_timer_get_time() / 1000;
    if (now - s_xc_last_dreq_ms < XCHECK_DREQ_MS)
        return;
    s_xc_last_dreq_ms = now;
    ptp_delay_req_msg_t req = {0};
    s_xc_dreq_seq++;
    build_ptp_header(&req.hdr, PTP_MSG_DELAY_REQ, sizeof(req), s_xc_dreq_seq, 0, 0x7F, 0x01);
    struct timespec t3;
    s_xc_t3_valid = false;
    if (l2tap_send_ptp(&req, sizeof(req), &t3) > 0)
    {
        s_xc_t3 = t3;
        s_xc_t3_valid = true;
    }
}

static void xcheck_get(xcheck_info_t *o)
{
    portENTER_CRITICAL(&s_xc_lock);
    *o = s_xc;
    portEXIT_CRITICAL(&s_xc_lock);
}

#endif /* XCHECK_H */
