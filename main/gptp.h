/* ============================================================================
 *  gptp.h  --  IEEE 802.1AS (gPTP) grandmaster port, as used by AVB / TSN
 *              (incl. AVnu Milan)
 *
 *  A further PTP "port" on the same Ethernet interface (setting ptp.gptp):
 *    - Layer 2, destination 01-80-C2-00-00-0E, majorSdoId 1, domain 0
 *      (told apart from the default-profile port by the SDO ID)
 *    - peer-to-peer delay: answers Pdelay_Req (Pdelay_Resp + _Follow_Up,
 *      two-step, hardware timestamps) and measures the link itself
 *      (Pdelay_Req 1/s: meanLinkDelay, neighborRateRatio)
 *    - asCapable: the neighbour answers our Pdelay_Req with 802.1AS
 *      responses, exactly one responder, link delay <= ptp.gptp_delay_max_ns.
 *      Sync and Announce only go out while asCapable (802.1AS 10.2.5)
 *    - Sync 8/s (logSyncInterval -3) + Follow_Up with the Follow_Up
 *      information TLV, Announce 1/s with the path trace TLV
 *    - BMCA: a better grandmaster in Announces (ptp.priority1, clockClass,
 *      ... as in 1588) puts the port into passive (no Sync/Announce) until
 *      its Announces stop (3 s); we never follow it, we are GNSS-disciplined
 *
 *  Grandmaster dataset: priority1/2 from ptp.priority1 / ptp.priority2,
 *  clockClass 6 (locked) / 7 (holdover) / 248, timeSource GNSS.
 *
 *  RX: ptp_rx_task hands every frame with majorSdoId 1 to gptp_rx() (no I/O
 *  there); one task does all gPTP TX and the pdelay arithmetic.
 *
 *  Included from main.c right before app_main (like g8275_1.h).
 * ============================================================================ */
#ifndef GPTP_H
#define GPTP_H

#define GP_LOG_SYNC (-3)     /* 125 ms */
#define GP_LOG_ANNOUNCE (0)  /* 1 s */
#define GP_LOG_PDELAY (0)    /* 1 s */
#define GP_SYNC_US 125000
#define GP_ANNOUNCE_US 1000000
#define GP_PDELAY_US 1000000
#define GP_ANNOUNCE_TIMEOUT_MS 3000 /* announceReceiptTimeout 3 x 1 s */
#define GP_ALLOWED_LOST 3           /* allowedLostResponses */
#define GP_MSG_PDELAY_REQ 0x2
#define GP_MSG_PDELAY_RESP 0x3
#define GP_MSG_PDELAY_RESP_FU 0xA

static const uint8_t gp_mac[6] = {0x01, 0x80, 0xC2, 0x00, 0x00, 0x0E};

#pragma pack(push, 1)
typedef struct
{
    ptp_header_t hdr;
    uint8_t reserved[10];
} gp_sync_t; /* 44 */

typedef struct
{
    ptp_header_t hdr;
    ptp_timestamp_t precise_origin;
    uint16_t tlv_type;   /* 0x0003 organization extension */
    uint16_t tlv_len;    /* 28 */
    uint8_t org_id[3];   /* 00-80-C2 */
    uint8_t org_sub[3];  /* 1 */
    int32_t cumulative_scaled_rate_offset;
    uint16_t gm_time_base_indicator;
    uint8_t last_gm_phase_change[12];
    int32_t scaled_last_gm_freq_change;
} gp_follow_up_t; /* 76 */

typedef struct
{
    ptp_announce_msg_t a;
    uint16_t tlv_type; /* 0x0008 path trace */
    uint16_t tlv_len;  /* 8 */
    uint8_t path[8];
} gp_announce_t; /* 76 */

typedef struct
{
    ptp_header_t hdr;
    uint8_t reserved[20];
} gp_pdelay_req_t; /* 54 */

typedef struct
{
    ptp_header_t hdr;
    ptp_timestamp_t ts; /* requestReceiptTimestamp / responseOriginTimestamp */
    ptp_port_id_t requesting;
} gp_pdelay_resp_t; /* 54 */
#pragma pack(pop)
_Static_assert(sizeof(gp_sync_t) == 44, "Sync");
_Static_assert(sizeof(gp_follow_up_t) == 76, "Follow_Up");
_Static_assert(sizeof(gp_announce_t) == 76, "Announce");
_Static_assert(sizeof(gp_pdelay_req_t) == 54 && sizeof(gp_pdelay_resp_t) == 54, "Pdelay");

typedef enum
{
    GPJ_PDELAY_REQ, /* answer it */
    GPJ_PDELAY_RESP,
    GPJ_PDELAY_RESP_FU,
    GPJ_ANNOUNCE,
} gp_job_type_t;

typedef struct
{
    gp_job_type_t type;
    uint16_t seq;
    struct timespec rx_ts;   /* hardware RX timestamp */
    ptp_port_id_t src;       /* sender */
    ptp_port_id_t requesting;
    int64_t peer_ts_ns;      /* t2 / t3 from the message */
    int64_t correction;      /* raw on-wire */
    bmca_dataset_t ds;       /* Announce */
    bool path_has_us;        /* Announce path trace contains our identity */
} gp_job_t;

typedef enum
{
    GP_ROLE_MASTER,
    GP_ROLE_PASSIVE,  /* a better grandmaster is on the link */
} gp_role_t;

static QueueHandle_t gp_q = NULL;
static volatile bool gp_running = false;
static volatile gp_role_t gp_role = GP_ROLE_MASTER;
static volatile bool gp_as_capable = false;
static uint16_t gp_sync_seq, gp_ann_seq, gp_pdreq_seq;
static _Atomic uint32_t gp_sync_tx, gp_ann_tx, gp_pdreq_tx, gp_pdresp_rx, gp_pdreq_rx, gp_pdresp_tx;
static _Atomic uint32_t gp_lost, gp_multi, gp_no_ts, gp_drops, gp_tx_errors, gp_foreign_announce;
/* link measurement (gptp task only, read by status code) */
static volatile int32_t gp_link_delay_ns = -1;  /* meanLinkDelay, -1 unknown */
static volatile double gp_nrr = 1.0;            /* neighborRateRatio */
static uint8_t gp_peer_id[8];                   /* responder's clock identity */
static uint16_t gp_peer_port;
static volatile int64_t gp_peer_ms;             /* last valid exchange, esp_timer ms */
static uint8_t gp_foreign_gm[8];
static volatile int64_t gp_foreign_ms;
static const char *volatile gp_why = "starting";       /* explanation */
static const char *volatile gp_why_short = "starting"; /* a few words for the status page */

static void gp_header(ptp_header_t *h, uint8_t msg_type, uint16_t len, uint16_t seq, uint16_t flags, int8_t log,
                      uint8_t control)
{
    memset(h, 0, sizeof(*h));
    h->msg_type_transport = 0x10 | (msg_type & 0x0F); /* majorSdoId 1 = 802.1AS */
    h->version_ptp = 0x02;
    h->msg_length = htons(len);
    h->domain_number = 0;
    h->flags = htons(flags);
    memcpy(h->source_port_id.clock_identity, g_clock_id, 8);
    h->source_port_id.port_number = htons(1);
    h->sequence_id = htons(seq);
    h->control = control;
    h->log_msg_interval = log;
}

static int64_t gp_wire_ns(const ptp_timestamp_t *t)
{
    uint64_t s = ((uint64_t)t->seconds_msb[0] << 40) | ((uint64_t)t->seconds_msb[1] << 32) |
                 ((uint64_t)t->seconds_lsb[0] << 24) | ((uint64_t)t->seconds_lsb[1] << 16) |
                 ((uint64_t)t->seconds_lsb[2] << 8) | t->seconds_lsb[3];
    uint32_t n = ((uint32_t)t->nanoseconds[0] << 24) | ((uint32_t)t->nanoseconds[1] << 16) |
                 ((uint32_t)t->nanoseconds[2] << 8) | t->nanoseconds[3];
    return (int64_t)s * 1000000000LL + n;
}

/* correctionField as received (raw big-endian bytes in an int64) -> host */
static int64_t gp_be64(int64_t raw)
{
    const uint8_t *b = (const uint8_t *)&raw;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v = (v << 8) | b[i];
    return (int64_t)v;
}

static int64_t gp_ts_ns(const struct timespec *t) { return (int64_t)t->tv_sec * 1000000000LL + t->tv_nsec; }

static bool gp_ts_zero(const struct timespec *t) { return t->tv_sec == 0 && t->tv_nsec == 0; }

/* Called from ptp_rx_task for every frame with majorSdoId 1. No I/O here. */
static void gptp_rx(const uint8_t *eth_frame, size_t eth_len, const struct timespec *hw_ts)
{
    if (!gp_running || eth_len < 14 + sizeof(ptp_header_t))
        return;
    const uint8_t *p = eth_frame + 14;
    const ptp_header_t *h = (const ptp_header_t *)p;
    if ((h->version_ptp & 0x0F) != 2 || h->domain_number != 0)
        return;
    if (!memcmp(h->source_port_id.clock_identity, g_clock_id, 8))
        return; /* our own frame (should not loop back, but be safe) */
    uint8_t t = p[0] & 0x0F;
    size_t plen = eth_len - 14;
    gp_job_t j;
    memset(&j, 0, sizeof(j));
    j.seq = ntohs(h->sequence_id);
    j.rx_ts = *hw_ts;
    j.src = h->source_port_id;
    j.correction = h->correction_field;
    switch (t)
    {
    case GP_MSG_PDELAY_REQ:
        if (plen < sizeof(gp_pdelay_req_t))
            return;
        atomic_fetch_add(&gp_pdreq_rx, 1);
        if (gp_ts_zero(hw_ts))
        {
            atomic_fetch_add(&gp_no_ts, 1);
            return;
        }
        j.type = GPJ_PDELAY_REQ;
        break;
    case GP_MSG_PDELAY_RESP:
    case GP_MSG_PDELAY_RESP_FU:
    {
        if (plen < sizeof(gp_pdelay_resp_t))
            return;
        const gp_pdelay_resp_t *r = (const gp_pdelay_resp_t *)p;
        if (memcmp(r->requesting.clock_identity, g_clock_id, 8))
            return; /* answer to somebody else's request */
        j.type = t == GP_MSG_PDELAY_RESP ? GPJ_PDELAY_RESP : GPJ_PDELAY_RESP_FU;
        j.requesting = r->requesting;
        j.peer_ts_ns = gp_wire_ns(&r->ts);
        if (t == GP_MSG_PDELAY_RESP)
        {
            atomic_fetch_add(&gp_pdresp_rx, 1);
            if (gp_ts_zero(hw_ts))
            {
                atomic_fetch_add(&gp_no_ts, 1);
                return;
            }
        }
        break;
    }
    case PTP_MSG_ANNOUNCE:
    {
        if (plen < sizeof(ptp_announce_msg_t))
            return;
        const ptp_announce_msg_t *a = (const ptp_announce_msg_t *)p;
        atomic_fetch_add(&gp_foreign_announce, 1);
        j.type = GPJ_ANNOUNCE;
        j.ds.priority1 = a->grandmaster_priority1;
        j.ds.clock_class = a->grandmaster_clock_class;
        j.ds.accuracy = a->grandmaster_clock_accuracy;
        j.ds.variance = ntohs(a->grandmaster_clock_variance);
        j.ds.priority2 = a->grandmaster_priority2;
        memcpy(j.ds.clock_id, a->grandmaster_identity, 8);
        j.ds.steps_removed = ntohs(a->steps_removed);
        /* path trace TLV(s) after the 64-byte body */
        size_t off = sizeof(ptp_announce_msg_t);
        size_t mlen = ntohs(h->msg_length) < plen ? ntohs(h->msg_length) : plen;
        while (off + 4 <= mlen)
        {
            uint16_t tt = (uint16_t)(p[off] << 8 | p[off + 1]), tl = (uint16_t)(p[off + 2] << 8 | p[off + 3]);
            if (off + 4 + tl > mlen)
                break;
            if (tt == 0x0008)
                for (size_t k = 0; k + 8 <= tl; k += 8)
                    if (!memcmp(p + off + 4 + k, g_clock_id, 8))
                        j.path_has_us = true;
            off += 4 + tl;
        }
        break;
    }
    default:
        return; /* Sync/Follow_Up from another master, Signaling: not used */
    }
    if (gp_q == NULL || xQueueSend(gp_q, &j, 0) != pdTRUE)
        atomic_fetch_add(&gp_drops, 1);
}

/* ── Pdelay responder ─────────────────────────────────────────────────── */
static void gp_answer_pdelay(const gp_job_t *j)
{
    gp_pdelay_resp_t r = {0};
    gp_header(&r.hdr, GP_MSG_PDELAY_RESP, sizeof(r), j->seq, PTP_FLAG_TWO_STEP, 0x7F, 0x05);
    encode_rx_wire_ts(&r.ts, &j->rx_ts); /* t2 */
    r.requesting = j->src;
    struct timespec t3 = {0};
    if (l2tap_send_ptp_to(gp_mac, &r, sizeof(r), &t3) <= 0)
    {
        atomic_fetch_add(&gp_tx_errors, 1);
        return;
    }
    if (gp_ts_zero(&t3))
    {
        atomic_fetch_add(&gp_no_ts, 1); /* no follow-up rather than a wrong t3 */
        return;
    }
    gp_pdelay_resp_t fu = {0};
    gp_header(&fu.hdr, GP_MSG_PDELAY_RESP_FU, sizeof(fu), j->seq, 0, 0x7F, 0x05);
    fu.hdr.correction_field = j->correction;
    encode_tx_wire_ts(&fu.ts, &t3);
    fu.requesting = j->src;
    if (l2tap_send_ptp_to(gp_mac, &fu, sizeof(fu), NULL) > 0)
        atomic_fetch_add(&gp_pdresp_tx, 1);
    else
        atomic_fetch_add(&gp_tx_errors, 1);
}

/* ── Pdelay initiator (link delay, neighbour rate ratio, asCapable) ─────── */
static struct
{
    uint16_t seq;
    bool active;
    int64_t t1, t2, t3, t4; /* ns; 0 = not yet */
    int responses;          /* Pdelay_Resp seen for this request */
    uint8_t resp_id[8];
    uint16_t resp_port;
    int lost;               /* consecutive requests without a complete answer */
    int64_t prev_t3, prev_t4; /* for neighborRateRatio */
    int nrr_n;
    bool delay_valid;
    double delay_f;
} gp_pd;

static void gp_set_capable(bool c, const char *why_short, const char *why)
{
    gp_why_short = why_short;
    gp_why = why;
    if (c == gp_as_capable)
        return;
    gp_as_capable = c;
    ESP_LOGW("gPTP", "asCapable %s%s%s", c ? "true" : "false", c ? "" : ": ", c ? "" : why);
}

static void gp_pdelay_complete(void)
{
    if (gp_pd.responses > 1)
    {
        atomic_fetch_add(&gp_multi, 1);
        gp_set_capable(false, "several neighbours", "several devices answer Pdelay_Req: not a point-to-point link (a switch "
                              "without 802.1AS in between?)");
        return;
    }
    double nrr = gp_nrr;
    if (gp_pd.prev_t3 && gp_pd.t4 > gp_pd.prev_t4 && gp_pd.t3 > gp_pd.prev_t3)
    {
        double r = (double)(gp_pd.t3 - gp_pd.prev_t3) / (double)(gp_pd.t4 - gp_pd.prev_t4);
        if (r > 0.9998 && r < 1.0002) /* +-200 ppm */
        {
            nrr = gp_pd.nrr_n ? gp_nrr + (r - gp_nrr) / 4 : r;
            gp_pd.nrr_n++;
            gp_nrr = nrr;
        }
    }
    gp_pd.prev_t3 = gp_pd.t3;
    gp_pd.prev_t4 = gp_pd.t4;
    /* meanLinkDelay = ((t4 - t1) * r - (t3 - t2)) / 2, r = neighborRateRatio */
    double d = ((double)(gp_pd.t4 - gp_pd.t1) * nrr - (double)(gp_pd.t3 - gp_pd.t2)) / 2.0;
    gp_pd.delay_f = gp_pd.delay_valid ? gp_pd.delay_f + (d - gp_pd.delay_f) / 8 : d;
    gp_pd.delay_valid = true;
    gp_link_delay_ns = (int32_t)(gp_pd.delay_f + (gp_pd.delay_f >= 0 ? 0.5 : -0.5));
    memcpy(gp_peer_id, gp_pd.resp_id, 8);
    gp_peer_port = gp_pd.resp_port;
    gp_peer_ms = esp_timer_get_time() / 1000;
    gp_pd.lost = 0;
    int32_t max = CFG_I(PTP_GPTP_DMAX);
    if (gp_link_delay_ns > max || gp_link_delay_ns < -max)
        gp_set_capable(false, "link delay too high", "the measured link delay is above ptp.gptp_delay_max_ns");
    else if (!gp_pd.nrr_n)
        gp_set_capable(false, "measuring", "measuring the neighbour rate ratio (a few seconds)");
    else
        gp_set_capable(true, "ok", "ok");
}

static void gp_pdelay_job(const gp_job_t *j)
{
    if (!gp_pd.active || j->seq != gp_pd.seq ||
        ntohs(j->requesting.port_number) != 1)
        return;
    if (j->type == GPJ_PDELAY_RESP)
    {
        if (gp_pd.responses && memcmp(gp_pd.resp_id, j->src.clock_identity, 8))
            gp_pd.responses++; /* a second responder */
        else if (!gp_pd.responses)
        {
            gp_pd.responses = 1;
            memcpy(gp_pd.resp_id, j->src.clock_identity, 8);
            gp_pd.resp_port = ntohs(j->src.port_number);
        }
        struct timespec t4 = j->rx_ts;
        ts_shift(&t4, -(int64_t)CFG_I(CAL_PTP_RX));
        gp_pd.t4 = gp_ts_ns(&t4);
        gp_pd.t2 = j->peer_ts_ns;
    }
    else
    {
        if (!gp_pd.responses || memcmp(gp_pd.resp_id, j->src.clock_identity, 8))
            return;
        /* t3 + the follow-up's correctionField (2^-16 ns) */
        gp_pd.t3 = j->peer_ts_ns + gp_be64(j->correction) / 65536;
    }
    if (gp_pd.t1 && gp_pd.t2 && gp_pd.t3 && gp_pd.t4)
    {
        gp_pd.active = false;
        gp_pdelay_complete();
    }
}

static void gp_send_pdelay_req(void)
{
    if (gp_pd.active) /* previous one unanswered */
    {
        atomic_fetch_add(&gp_lost, 1);
        if (++gp_pd.lost > GP_ALLOWED_LOST)
        {
            if (gp_peer_ms)
                gp_set_capable(false, "neighbour stopped answering",
                               "the neighbour stopped answering Pdelay_Req (peer delay requests)");
            else
                gp_set_capable(false, "no 802.1AS neighbour",
                               "no answer to Pdelay_Req (peer delay requests): the device on the other end of the "
                               "cable does not run 802.1AS. gPTP works hop by hop, so it needs an AVB/TSN switch "
                               "or a directly connected AVB device; ordinary switches drop these frames.");
            gp_link_delay_ns = -1;
            gp_pd.delay_valid = false;
            gp_pd.prev_t3 = 0;
            gp_pd.nrr_n = 0;
        }
    }
    gp_pdelay_req_t r = {0};
    uint16_t seq = gp_pdreq_seq++;
    gp_header(&r.hdr, GP_MSG_PDELAY_REQ, sizeof(r), seq, 0, GP_LOG_PDELAY, 0x05);
    gp_pd.t1 = gp_pd.t2 = gp_pd.t3 = gp_pd.t4 = 0;
    gp_pd.seq = seq;
    gp_pd.responses = 0;
    gp_pd.active = true;
    struct timespec t1 = {0};
    if (l2tap_send_ptp_to(gp_mac, &r, sizeof(r), &t1) <= 0)
    {
        atomic_fetch_add(&gp_tx_errors, 1);
        gp_pd.active = false;
        return;
    }
    atomic_fetch_add(&gp_pdreq_tx, 1);
    if (gp_ts_zero(&t1))
    {
        atomic_fetch_add(&gp_no_ts, 1);
        gp_pd.active = false;
        return;
    }
    ts_shift(&t1, CFG_I(CAL_PTP_TX));
    gp_pd.t1 = gp_ts_ns(&t1);
}

/* ── BMCA on this port ────────────────────────────────────────────────── */
static void gp_local_dataset(bmca_dataset_t *d)
{
    uint8_t cc = advertised_clock_class();
    memset(d, 0, sizeof(*d));
    d->priority1 = (uint8_t)CFG_I(PTP_PRIO1);
    d->clock_class = cc;
    d->accuracy = cc == 6 ? 0x21 : 0xFE;
    d->variance = cc == 6 ? 0x4E5D : 0xFFFF;
    d->priority2 = (uint8_t)CFG_I(PTP_PRIO2);
    memcpy(d->clock_id, g_clock_id, 8);
}

static void gp_announce_job(const gp_job_t *j)
{
    if (j->path_has_us || !memcmp(j->ds.clock_id, g_clock_id, 8))
        return; /* our own time coming back */
    bmca_dataset_t me;
    gp_local_dataset(&me);
    bmca_dataset_t them = j->ds;
    them.steps_removed = 0; /* compare the grandmasters themselves */
    if (bmca_compare(&them, &me, NULL) < 0)
    {
        if (gp_role != GP_ROLE_PASSIVE || memcmp(gp_foreign_gm, j->ds.clock_id, 8))
            ESP_LOGW("gPTP", "better grandmaster %02x%02x%02x.%02x%02x.%02x%02x%02x on the link: passive",
                     j->ds.clock_id[0], j->ds.clock_id[1], j->ds.clock_id[2], j->ds.clock_id[3], j->ds.clock_id[4],
                     j->ds.clock_id[5], j->ds.clock_id[6], j->ds.clock_id[7]);
        memcpy(gp_foreign_gm, j->ds.clock_id, 8);
        gp_foreign_ms = esp_timer_get_time() / 1000;
        gp_role = GP_ROLE_PASSIVE;
    }
}

/* ── Sync / Announce ──────────────────────────────────────────────────── */
static void gp_send_sync(void)
{
    uint16_t seq = gp_sync_seq++;
    gp_sync_t s = {0};
    gp_header(&s.hdr, PTP_MSG_SYNC, sizeof(s), seq, PTP_FLAG_TWO_STEP, GP_LOG_SYNC, 0x00);
    struct timespec t1 = {0};
    if (l2tap_send_ptp_to(gp_mac, &s, sizeof(s), &t1) <= 0)
    {
        atomic_fetch_add(&gp_tx_errors, 1);
        return;
    }
    if (gp_ts_zero(&t1))
    {
        atomic_fetch_add(&gp_no_ts, 1);
        return; /* no Follow_Up: the slave drops the Sync */
    }
    gp_follow_up_t f = {0};
    gp_header(&f.hdr, PTP_MSG_FOLLOW_UP, sizeof(f), seq, 0, GP_LOG_SYNC, 0x02);
    encode_tx_wire_ts(&f.precise_origin, &t1);
    f.tlv_type = htons(0x0003);
    f.tlv_len = htons(28);
    f.org_id[0] = 0x00;
    f.org_id[1] = 0x80;
    f.org_id[2] = 0xC2;
    f.org_sub[2] = 0x01;
    /* grandmaster: rateRatio 1 (cumulativeScaledRateOffset 0), no time base
     * change since start (gmTimeBaseIndicator 0) */
    if (l2tap_send_ptp_to(gp_mac, &f, sizeof(f), NULL) > 0)
        atomic_fetch_add(&gp_sync_tx, 1);
    else
        atomic_fetch_add(&gp_tx_errors, 1);
}

static void gp_send_announce(void)
{
    bmca_dataset_t me;
    gp_local_dataset(&me);
    uint16_t flags = 0;
    if (me.clock_class != 248)
    {
        flags |= PTP_FLAG_UTC_OFFSET_VALID | PTP_FLAG_PTP_TIMESCALE;
        if (me.clock_class == 6)
            flags |= PTP_FLAG_TIME_TRACEABLE | PTP_FLAG_FREQ_TRACEABLE;
    }
    gp_announce_t a = {0};
    gp_header(&a.a.hdr, PTP_MSG_ANNOUNCE, sizeof(a), gp_ann_seq++, flags, GP_LOG_ANNOUNCE, 0x05);
    a.a.current_utc_offset = htons(g_utc_offset);
    a.a.grandmaster_priority1 = me.priority1;
    a.a.grandmaster_clock_class = me.clock_class;
    a.a.grandmaster_clock_accuracy = me.accuracy;
    a.a.grandmaster_clock_variance = htons(me.variance);
    a.a.grandmaster_priority2 = me.priority2;
    memcpy(a.a.grandmaster_identity, g_clock_id, 8);
    a.a.steps_removed = 0;
    a.a.time_source = me.clock_class == 6 ? 0x20 : 0xA0;
    a.tlv_type = htons(0x0008);
    a.tlv_len = htons(8);
    memcpy(a.path, g_clock_id, 8);
    if (l2tap_send_ptp_to(gp_mac, &a, sizeof(a), NULL) > 0)
        atomic_fetch_add(&gp_ann_tx, 1);
    else
        atomic_fetch_add(&gp_tx_errors, 1);
}

static const char *gp_role_name(void)
{
    if (!gp_running)
        return "off";
    if (!gp_as_capable)
        return "disabled (not asCapable)";
    return gp_role == GP_ROLE_PASSIVE ? "passive (better grandmaster)" : "master";
}

static void gp_task(void *arg)
{
    (void)arg;
    while (!atomic_load(&g_l2tap_ready))
        vTaskDelay(pdMS_TO_TICKS(500));
    int64_t now = esp_timer_get_time();
    int64_t next_sync = now, next_ann = now, next_pd = now;
    gp_running = true;
    ESP_LOGI("gPTP", "802.1AS port: domain 0, dst 01-80-c2-00-00-0e");
    while (1)
    {
        now = esp_timer_get_time();
        int64_t due = next_sync;
        if (next_ann < due)
            due = next_ann;
        if (next_pd < due)
            due = next_pd;
        TickType_t wait = due > now ? pdMS_TO_TICKS((due - now + 999) / 1000) : 0;
        gp_job_t j;
        if (xQueueReceive(gp_q, &j, wait) == pdTRUE)
        {
            if (!atomic_load(&g_link_up))
                continue;
            if (j.type == GPJ_PDELAY_REQ)
                gp_answer_pdelay(&j);
            else if (j.type == GPJ_ANNOUNCE)
                gp_announce_job(&j);
            else
                gp_pdelay_job(&j);
            continue;
        }
        now = esp_timer_get_time();
        bool up = atomic_load(&g_link_up);
        if (!up)
        {
            gp_set_capable(false, "link down", "Ethernet link down");
            gp_pd.active = false;
            gp_pd.prev_t3 = 0;
            gp_pd.nrr_n = 0;
            gp_pd.delay_valid = false;
            gp_link_delay_ns = -1;
        }
        if (gp_role == GP_ROLE_PASSIVE && now / 1000 - gp_foreign_ms > GP_ANNOUNCE_TIMEOUT_MS)
        {
            ESP_LOGW("gPTP", "the better grandmaster's Announces stopped: master again");
            gp_role = GP_ROLE_MASTER;
        }
        bool send = up && gp_as_capable && gp_role == GP_ROLE_MASTER;
        if (now >= next_pd)
        {
            if (up)
                gp_send_pdelay_req();
            next_pd += GP_PDELAY_US;
            if (next_pd < now)
                next_pd = now + GP_PDELAY_US;
        }
        if (now >= next_sync)
        {
            if (send && g_ever_locked) /* no Sync before the PHC holds GNSS time */
                gp_send_sync();
            next_sync += GP_SYNC_US;
            if (next_sync < now)
                next_sync = now + GP_SYNC_US;
        }
        if (now >= next_ann)
        {
            if (send)
                gp_send_announce();
            next_ann += GP_ANNOUNCE_US;
            if (next_ann < now)
                next_ann = now + GP_ANNOUNCE_US;
        }
    }
}

static void gptp_start(void)
{
    gp_q = xQueueCreate(16, sizeof(gp_job_t));
    if (gp_q == NULL)
    {
        ESP_LOGE("gPTP", "queue allocation failed");
        return;
    }
    task_create_tracked(gp_task, "gptp", 4096, NULL, 5, NULL);
}

#endif /* GPTP_H */
