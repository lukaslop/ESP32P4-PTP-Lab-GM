/* ============================================================================
 *  metrics.h  --  Prometheus text-format endpoint (GET /metrics)
 *
 *  Exposes the same data as /api/status, /api/sats, /api/clients and
 *  /api/offsets, plus chip temperature and reset reason, as Prometheus
 *  metrics (text exposition format 0.0.4). All metric names start with
 *  "ptpgm_". The response is streamed in chunks, so no large buffer is
 *  needed regardless of the number of satellites / clients.
 *
 *  Included from main.c (before web_server.h), so it uses main.c's statics.
 * ============================================================================ */
#ifndef METRICS_H
#define METRICS_H

#include <math.h>
#include <stdarg.h>
#include "esp_http_server.h"
#include "esp_system.h"
#include "esp_heap_caps.h"

/* chip temperature: holdover_model.c owns the sensor */
static bool metrics_chip_temp(float *out) { return hm_temp(out); }

/* ── chunked writer ── */
typedef struct
{
    httpd_req_t *req;
    char buf[1536];
    size_t len;
    esp_err_t err;
} mw_t;

static void mw_flush(mw_t *w)
{
    if (w->len && w->err == ESP_OK)
        w->err = httpd_resp_send_chunk(w->req, w->buf, w->len);
    w->len = 0;
}

static void mw_printf(mw_t *w, const char *fmt, ...)
{
    if (w->err != ESP_OK)
        return;
    for (int attempt = 0; attempt < 2; attempt++)
    {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(w->buf + w->len, sizeof(w->buf) - w->len, fmt, ap);
        va_end(ap);
        if (n >= 0 && (size_t)n < sizeof(w->buf) - w->len)
        {
            w->len += (size_t)n;
            if (w->len > sizeof(w->buf) - 256)
                mw_flush(w);
            return;
        }
        mw_flush(w); /* didn't fit: flush and retry once into an empty buffer */
    }
}

/* # HELP + # TYPE header */
static void mw_head(mw_t *w, const char *name, const char *type, const char *help)
{
    mw_printf(w, "# HELP %s %s\n# TYPE %s %s\n", name, help, name, type);
}

/* single unlabelled sample */
static void mw_g(mw_t *w, const char *name, const char *type, const char *help, double v)
{
    mw_head(w, name, type, help);
    if (isnan(v))
        mw_printf(w, "%s NaN\n", name);
    else
        mw_printf(w, "%s %.10g\n", name, v);
}

static const char *metrics_reset_reason(void)
{
    switch (esp_reset_reason())
    {
    case ESP_RST_POWERON:   return "poweron";
    case ESP_RST_EXT:       return "external";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "interrupt_watchdog";
    case ESP_RST_TASK_WDT:  return "task_watchdog";
    case ESP_RST_WDT:       return "other_watchdog";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "sdio";
    default:                return "unknown";
    }
}

static const char *metrics_sys_name(const char *talker)
{
    if (talker[0] == 'G' && talker[1] == 'P') return "GPS";
    if (talker[0] == 'G' && talker[1] == 'L') return "GLONASS";
    if (talker[0] == 'G' && talker[1] == 'A') return "Galileo";
    if ((talker[0] == 'G' && talker[1] == 'B') || (talker[0] == 'B' && talker[1] == 'D')) return "BeiDou";
    if (talker[0] == 'G' && talker[1] == 'Q') return "QZSS";
    if (talker[0] == 'G' && talker[1] == 'I') return "NavIC";
    return "other";
}

static esp_err_t metrics_handler(httpd_req_t *req)
{
    mw_t *w = (mw_t *)malloc(sizeof(mw_t));
    if (!w)
    {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    w->req = req;
    w->len = 0;
    w->err = ESP_OK;
    httpd_resp_set_type(req, "text/plain; version=0.0.4; charset=utf-8");

    int64_t now_ms = esp_timer_get_time() / 1000;
    double uptime_s = (now_ms - g_boot_time_ms) / 1000.0;
    led_state_t st = atomic_load(&s_led_state);
    const esp_app_desc_t *app = esp_app_get_description();
    char clk[17];
    snprintf(clk, sizeof(clk), "%02x%02x%02x%02x%02x%02x%02x%02x",
             g_clock_id[0], g_clock_id[1], g_clock_id[2], g_clock_id[3],
             g_clock_id[4], g_clock_id[5], g_clock_id[6], g_clock_id[7]);

    /* ── device ── */
    mw_head(w, "ptpgm_build_info", "gauge", "Firmware and device identity (value is always 1).");
    mw_printf(w, "ptpgm_build_info{version=\"%s\",idf=\"%s\",project=\"%s\",hostname=\"%s\",clock_id=\"%s\"} 1\n",
              app->version, app->idf_ver, app->project_name, g_hostname, clk);
    mw_g(w, "ptpgm_uptime_seconds", "gauge", "Seconds since boot.", uptime_s);
    mw_head(w, "ptpgm_reset_reason", "gauge", "Reason of the last reset (value is always 1).");
    mw_printf(w, "ptpgm_reset_reason{reason=\"%s\"} 1\n", metrics_reset_reason());
    float temp;
    mw_g(w, "ptpgm_chip_temperature_celsius", "gauge", "On-chip temperature sensor.",
         metrics_chip_temp(&temp) ? roundf(temp * 10.0f) / 10.0 : NAN);
    mw_g(w, "ptpgm_heap_free_bytes", "gauge", "Free internal heap.",
         heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    mw_g(w, "ptpgm_heap_min_free_bytes", "gauge", "Lowest free internal heap since boot.",
         heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    mw_g(w, "ptpgm_heap_largest_free_block_bytes", "gauge", "Largest free internal heap block.",
         heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    {
        static const char *wnames[] = {"arming", "ok", "phc_frozen", "heap_critical", "restart_limit"};
        uint8_t ws = atomic_load(&g_wdt_state);
        mw_head(w, "ptpgm_watchdog_state", "gauge", "Application watchdog state (1 = current state).");
        for (unsigned i = 0; i < sizeof(wnames) / sizeof(wnames[0]); i++)
            mw_printf(w, "ptpgm_watchdog_state{state=\"%s\"} %d\n", wnames[i], ws == i ? 1 : 0);
        mw_g(w, "ptpgm_watchdog_alerts_total", "counter", "Watchdog checks that found a problem.",
             atomic_load(&g_wdt_alerts));
    }

    /* ── network ── */
    mw_g(w, "ptpgm_link_up", "gauge", "Ethernet link state (1 = up).", atomic_load(&g_link_up) ? 1 : 0);
    mw_g(w, "ptpgm_l2tap_ready", "gauge", "PTP L2TAP socket bound (1 = yes).", atomic_load(&g_l2tap_ready) ? 1 : 0);
    mw_g(w, "ptpgm_emac_restarts_total", "counter", "EMAC restarts (RX descriptor recovery).", g_emac_restart_count);

    /* ── servo / time ── */
    {
        static const char *snames[] = {"no_link", "acquiring", "locked", "holdover", "fault"};
        mw_head(w, "ptpgm_servo_state", "gauge", "Servo / sync state (1 = current state).");
        for (unsigned i = 0; i < sizeof(snames) / sizeof(snames[0]); i++)
            mw_printf(w, "ptpgm_servo_state{state=\"%s\"} %d\n", snames[i], (unsigned)st == i ? 1 : 0);
    }
    bool tvalid = g_phc_ready && (st == LED_STATE_LOCKED || st == LED_STATE_HOLDOVER);
    mw_g(w, "ptpgm_time_valid", "gauge", "Time is served as synchronised (locked or holdover).", tvalid ? 1 : 0);
    mw_g(w, "ptpgm_offset_nanoseconds", "gauge", "Servo offset PHC vs GNSS PPS (averaged once locked).", (double)g_last_offset);
    mw_g(w, "ptpgm_phc_residual_nanoseconds", "gauge", "Raw PPS-to-PHC residual of the last edge.", (double)g_phc_offset_ns);
    mw_g(w, "ptpgm_frequency_adjustment_ppb", "gauge", "Frequency correction applied to the PHC.", g_freq_ppb);
    mw_g(w, "ptpgm_servo_integrator", "gauge", "Servo PI integrator.", g_integral);
    {
        int good = 0;
        for (int i = 0; i < LOCK_QUAL_WINDOW; i++)
            good += g_lock_qual_ring[i];
        mw_g(w, "ptpgm_lock_quality_ratio", "gauge", "Share of recent samples within the lock-quality threshold.",
             (double)good / LOCK_QUAL_WINDOW);
    }
    mw_g(w, "ptpgm_locked_for_seconds", "gauge", "Seconds since the servo last entered LOCKED (0 if not locked).",
         (st == LED_STATE_LOCKED && g_lock_acquired_ms > 0) ? (now_ms - g_lock_acquired_ms) / 1000.0 : 0);
    mw_g(w, "ptpgm_servo_rejects_total", "counter", "Offset samples rejected by the servo.", g_total_rejects);
    mw_g(w, "ptpgm_servo_reject_streak", "gauge", "Current run of consecutive rejected samples.", g_consecutive_rejects);
    {
        portENTER_CRITICAL(&g_lockhist_lock);
        int64_t locked_ms = g_locked_total_ms + (st == LED_STATE_LOCKED ? now_ms - g_state_since_ms : 0);
        uint32_t locks = g_lock_count, losses = g_lock_losses, hos = g_holdover_events;
        int64_t last_loss = g_last_lock_loss_ms;
        portEXIT_CRITICAL(&g_lockhist_lock);
        mw_g(w, "ptpgm_locks_total", "counter", "Transitions into LOCKED.", locks);
        mw_g(w, "ptpgm_lock_losses_total", "counter", "Transitions out of LOCKED.", losses);
        mw_g(w, "ptpgm_holdovers_total", "counter", "Transitions into HOLDOVER.", hos);
        mw_g(w, "ptpgm_locked_seconds_total", "counter", "Total time spent LOCKED since boot.", locked_ms / 1000.0);
        mw_g(w, "ptpgm_seconds_since_lock_loss", "gauge", "Seconds since the last lock loss (NaN = never).",
             last_loss ? (now_ms - last_loss) / 1000.0 : NAN);
    }
    {
        /* offset statistics over the 5-minute history (locked samples only) */
        int32_t v[OFFSET_HIST_LEN];
        portENTER_CRITICAL(&g_off_hist_lock);
        uint16_t n = g_off_hist_count;
        memcpy(v, g_off_hist, sizeof(v));
        portEXIT_CRITICAL(&g_off_hist_lock);
        double sq = 0;
        int32_t mn = INT32_MAX, mx = INT32_MIN;
        int cnt = 0;
        for (uint16_t i = 0; i < n; i++)
        {
            if (v[i] == OFFSET_HIST_GAP)
                continue;
            sq += (double)v[i] * v[i];
            if (v[i] < mn) mn = v[i];
            if (v[i] > mx) mx = v[i];
            cnt++;
        }
        mw_g(w, "ptpgm_offset_5m_rms_nanoseconds", "gauge", "RMS servo offset over the last 5 minutes.", cnt ? sqrt(sq / cnt) : NAN);
        mw_g(w, "ptpgm_offset_5m_min_nanoseconds", "gauge", "Minimum servo offset over the last 5 minutes.", cnt ? mn : NAN);
        mw_g(w, "ptpgm_offset_5m_max_nanoseconds", "gauge", "Maximum servo offset over the last 5 minutes.", cnt ? mx : NAN);
        mw_g(w, "ptpgm_offset_5m_samples", "gauge", "Locked samples in the 5-minute window.", cnt);
    }
    mw_g(w, "ptpgm_utc_offset_seconds", "gauge", "TAI - UTC offset in use.", g_utc_offset);

    /* ── PPS ── */
    mw_g(w, "ptpgm_pps_edges_total", "counter", "PPS edges captured.", g_pps_capture_seq);
    mw_g(w, "ptpgm_pps_extra_edges_total", "counter", "Extra (glitch) PPS edges absorbed.", g_pps_coast_extra);
    mw_g(w, "ptpgm_pps_missing_seconds_total", "counter", "Missing PPS edges, in seconds.", g_pps_coast_missing);
    mw_g(w, "ptpgm_pps_hw_capture", "gauge", "Last PPS edge used the hardware (ETM) capture.", g_pps_hw_capture ? 1 : 0);
    mw_g(w, "ptpgm_pps_isr_latency_nanoseconds", "gauge", "PPS edge to ISR PHC read latency (subtracted).",
         g_pps_isr_latency_ns >= 0 ? g_pps_isr_latency_ns : NAN);
    mw_g(w, "ptpgm_pps_bracket_single_sd_nanoseconds", "gauge",
         "Spread of the individual timer->PHC mapping estimates at the last PPS edge (error of one bracket).",
         g_pps_bracket_var_ns2 >= 0 ? sqrt((double)g_pps_bracket_var_ns2) : NAN);
    mw_g(w, "ptpgm_pps_hw_capture_fallbacks_total", "counter", "PPS edges without a valid hardware capture.", g_pps_hw_fallbacks);
    mw_g(w, "ptpgm_gnss_seconds_agree", "gauge", "Receiver second and PHC second agree.", g_seconds_agree ? 1 : 0);
    {
        xcheck_info_t xc;
        xcheck_get(&xc);
        if (xc.valid)
        {
            mw_g(w, "ptpgm_xcheck_offset_nanoseconds", "gauge",
                 "This clock minus the active grandmaster it is passive to (cross-check).", (double)xc.offset_ns);
            mw_g(w, "ptpgm_xcheck_path_delay_nanoseconds", "gauge", "Path delay to that grandmaster.",
                 (double)xc.delay_ns);
        }
    }
    {
        gnss_integrity_t gi;
        gnss_integrity_get(&gi);
        mw_g(w, "ptpgm_gnss_trusted", "gauge", "GNSS passes the integrity checks (0: holding over).", gi.trusted ? 1 : 0);
        mw_g(w, "ptpgm_gnss_integrity_events_total", "counter", "Integrity checks that started failing.", gi.events);
        mw_g(w, "ptpgm_gnss_antenna_status", "gauge",
             "Antenna: -1 unknown, 0 init, 1 don't know, 2 ok, 3 short, 4 open.", gi.ant_status);
        mw_g(w, "ptpgm_gnss_jamming_state", "gauge", "-1 unknown, 0 off, 1 ok, 2 warning, 3 critical.", gi.jam_state);
        mw_g(w, "ptpgm_gnss_jamming_indicator", "gauge", "CW jamming indicator 0-255 (-1 unknown).", gi.jam_ind);
        mw_g(w, "ptpgm_gnss_spoofing_state", "gauge", "-1 unknown, 0 off, 1 none, 2 indicated, 3 multiple.",
             gi.spoof_state);
    }
    mw_g(w, "ptpgm_gnss_seconds_diff", "gauge", "Receiver second minus PHC second.", g_seconds_diff);

    /* ── GNSS ── */
    {
        time_t now_w = time(NULL);
        long age = (long)(now_w - g_last_gnss_update);
        if (age < 0) age = 0;
        bool fix = age < 3 && g_gnss_valid;
        mw_g(w, "ptpgm_gnss_fix", "gauge", "GNSS receiver reports a valid fix.", fix ? 1 : 0);
        mw_g(w, "ptpgm_gnss_last_update_seconds", "gauge", "Seconds since the last valid GNSS time.", age);
    }
    mw_g(w, "ptpgm_gnss_fix_mode", "gauge", "GSA fix mode (1 none, 2 2D, 3 3D, 0 unknown).", g_gnss_fix_mode);
    mw_g(w, "ptpgm_gnss_pdop", "gauge", "Position dilution of precision.", g_gnss_pdop_x100 ? g_gnss_pdop_x100 / 100.0 : NAN);
    mw_g(w, "ptpgm_gnss_hdop", "gauge", "Horizontal dilution of precision.", g_gnss_hdop_x100 ? g_gnss_hdop_x100 / 100.0 : NAN);
    mw_g(w, "ptpgm_gnss_vdop", "gauge", "Vertical dilution of precision.", g_gnss_vdop_x100 ? g_gnss_vdop_x100 / 100.0 : NAN);
    {
        portENTER_CRITICAL(&g_gnss_sig_lock);
        uint8_t inview = g_gnss_sv_in_view, used = g_gnss_sv_used;
        uint8_t savg = g_gnss_snr_avg, smin = g_gnss_snr_min, smax = g_gnss_snr_max;
        portEXIT_CRITICAL(&g_gnss_sig_lock);
        mw_g(w, "ptpgm_gnss_satellites_in_view", "gauge", "Satellites in view (receiver-reported).", inview);
        mw_g(w, "ptpgm_gnss_satellites_used", "gauge", "Satellites used in the fix (GGA).", used);
        mw_g(w, "ptpgm_gnss_cn0_avg_dbhz", "gauge", "Average C/N0 of tracked signals.", savg);
        mw_g(w, "ptpgm_gnss_cn0_min_dbhz", "gauge", "Minimum C/N0 of tracked signals.", smin);
        mw_g(w, "ptpgm_gnss_cn0_max_dbhz", "gauge", "Maximum C/N0 of tracked signals.", smax);
    }
    {
        sat_entry_t *sats = (sat_entry_t *)malloc(sizeof(g_sats));
        if (sats)
        {
            portENTER_CRITICAL(&g_sats_lock);
            memcpy(sats, g_sats, sizeof(g_sats));
            portEXIT_CRITICAL(&g_sats_lock);
            mw_head(w, "ptpgm_gnss_satellite_cn0_dbhz", "gauge", "Per-signal C/N0 (0 = in view, not tracked).");
            for (int i = 0; i < SAT_TABLE_MAX; i++)
            {
                const sat_entry_t *e = &sats[i];
                if (!e->talker[0] || now_ms - e->seen_ms > SAT_TABLE_EXPIRE_MS)
                    continue;
                mw_printf(w, "ptpgm_gnss_satellite_cn0_dbhz{system=\"%s\",prn=\"%u\",signal=\"%u\"} %u\n",
                          metrics_sys_name(e->talker), (unsigned)e->prn, (unsigned)e->sig, (unsigned)e->snr);
            }
            mw_head(w, "ptpgm_gnss_satellite_elevation_degrees", "gauge", "Satellite elevation.");
            for (int i = 0; i < SAT_TABLE_MAX; i++)
            {
                const sat_entry_t *e = &sats[i];
                if (!e->talker[0] || now_ms - e->seen_ms > SAT_TABLE_EXPIRE_MS || e->elev < 0)
                    continue;
                mw_printf(w, "ptpgm_gnss_satellite_elevation_degrees{system=\"%s\",prn=\"%u\",signal=\"%u\"} %d\n",
                          metrics_sys_name(e->talker), (unsigned)e->prn, (unsigned)e->sig, (int)e->elev);
            }
            mw_head(w, "ptpgm_gnss_satellite_used", "gauge", "Signal's satellite is used in the fix (GSA).");
            for (int i = 0; i < SAT_TABLE_MAX; i++)
            {
                const sat_entry_t *e = &sats[i];
                if (!e->talker[0] || now_ms - e->seen_ms > SAT_TABLE_EXPIRE_MS)
                    continue;
                bool used = e->used_ms != 0 && now_ms - e->used_ms < SAT_USED_FRESH_MS;
                mw_printf(w, "ptpgm_gnss_satellite_used{system=\"%s\",prn=\"%u\",signal=\"%u\"} %d\n",
                          metrics_sys_name(e->talker), (unsigned)e->prn, (unsigned)e->sig, used ? 1 : 0);
            }
            free(sats);
        }
    }

    /* ── PTP ── */
    mw_g(w, "ptpgm_ptp_is_master", "gauge", "This clock is the PTP master (BMCA).", g_i_am_master ? 1 : 0);
    mw_g(w, "ptpgm_ptp_clock_class", "gauge", "Advertised clockClass (6 locked, 7 holdover, 248 free-running).",
         advertised_clock_class());
    mw_g(w, "ptpgm_ptp_priority1", "gauge", "Advertised priority1.", atomic_load(&g_priority1));
    mw_g(w, "ptpgm_ptp_priority2", "gauge", "Advertised priority2.", atomic_load(&g_priority2));
    {
        bmca_view_t bv;
        if (bmca_view_snapshot(&bv))
            mw_g(w, "ptpgm_ptp_bmca_role_changes_total", "counter", "BMCA role changes.", bv.role_changes);
    }
    mw_g(w, "ptpgm_ptp_clients_active", "gauge", "PTP clients seen (Delay_Req) in the last 30 s.", slave_active_count());
    mw_g(w, "ptpgm_ptp_sync_sent_total", "counter", "Sync messages sent (each followed by Follow_Up).", atomic_load(&g_ptp_sync_tx));
    mw_g(w, "ptpgm_ptp_announce_sent_total", "counter", "Announce messages sent.", atomic_load(&g_ptp_announce_tx));
    mw_g(w, "ptpgm_ptp_delay_req_received_total", "counter", "Delay_Req messages received.", atomic_load(&g_ptp_delay_req_rx));
    mw_g(w, "ptpgm_ptp_delay_resp_sent_total", "counter", "Delay_Resp messages sent.", atomic_load(&g_ptp_delay_resp_tx));
    mw_g(w, "ptpgm_ptp_delay_resp_dropped_total", "counter", "Delay_Req dropped (response queue full).", atomic_load(&g_delay_resp_drops));
    mw_g(w, "ptpgm_ptp_sync_hw_timestamp_fallbacks_total", "counter", "Sync sent without a hardware TX timestamp.",
         atomic_load(&g_ptp_txts_fallback));
    {
        slave_track_t sl[SLAVE_TRACK_MAX];
        portENTER_CRITICAL(&g_slaves_spinlock);
        memcpy(sl, g_slaves, sizeof(sl));
        portEXIT_CRITICAL(&g_slaves_spinlock);
        mw_head(w, "ptpgm_ptp_client_delay_requests_total", "counter", "Delay_Req received per active PTP client.");
        for (int i = 0; i < SLAVE_TRACK_MAX; i++)
        {
            if (sl[i].last_seen_ms == 0 || now_ms - sl[i].last_seen_ms >= SLAVE_TIMEOUT_MS)
                continue;
            mw_printf(w, "ptpgm_ptp_client_delay_requests_total{clock_id=\"%02x%02x%02x%02x%02x%02x%02x%02x\"} %" PRIu32 "\n",
                      sl[i].clock_id[0], sl[i].clock_id[1], sl[i].clock_id[2], sl[i].clock_id[3],
                      sl[i].clock_id[4], sl[i].clock_id[5], sl[i].clock_id[6], sl[i].clock_id[7], sl[i].requests);
        }
    }

    mw_g(w, "ptpgm_gptp_up", "gauge", "802.1AS (gPTP) port is running.", gp_running ? 1 : 0);
    mw_g(w, "ptpgm_gptp_as_capable", "gauge", "802.1AS asCapable (neighbour answers peer delay).", gp_as_capable ? 1 : 0);
    mw_g(w, "ptpgm_gptp_master", "gauge", "802.1AS port sends Sync (asCapable and no better grandmaster).",
         gp_running && gp_as_capable && gp_role == GP_ROLE_MASTER ? 1 : 0);
    mw_g(w, "ptpgm_gptp_link_delay_ns", "gauge", "802.1AS meanLinkDelay to the neighbour (-1 unknown).", gp_link_delay_ns);
    mw_g(w, "ptpgm_gptp_sync_sent_total", "counter", "802.1AS Sync (+Follow_Up) sent.", atomic_load(&gp_sync_tx));
    mw_g(w, "ptpgm_gptp_pdelay_lost_total", "counter", "802.1AS Pdelay_Req without a complete answer.", atomic_load(&gp_lost));
    mw_g(w, "ptpgm_gptp_pdelay_answered_total", "counter", "802.1AS Pdelay_Req from the neighbour answered.", atomic_load(&gp_pdresp_tx));
    mw_g(w, "ptpgm_g8275_1_up", "gauge", "G.8275.1 port is running.", g1_running ? 1 : 0);
    mw_g(w, "ptpgm_g8275_1_peers_active", "gauge", "G.8275.1 peers that sent a Delay_Req in the last 30 s.", g1_active_peers());
    mw_g(w, "ptpgm_g8275_1_sync_sent_total", "counter", "G.8275.1 Sync (+Follow_Up) sent.", atomic_load(&g1_sync_tx));
    mw_g(w, "ptpgm_g8275_1_announce_sent_total", "counter", "G.8275.1 Announce sent.", atomic_load(&g1_ann_tx));
    mw_g(w, "ptpgm_g8275_1_delay_req_received_total", "counter", "G.8275.1 Delay_Req received.", atomic_load(&g1_dreq_rx));
    mw_g(w, "ptpgm_g8275_1_delay_resp_sent_total", "counter", "G.8275.1 Delay_Resp sent.", atomic_load(&g1_dresp_tx));
    mw_g(w, "ptpgm_g8275_1_delay_req_without_timestamp_total", "counter", "G.8275.1 Delay_Req without a hardware RX timestamp (not answered).", atomic_load(&g1_dreq_no_ts));
    mw_g(w, "ptpgm_g8275_1_delay_req_dropped_total", "counter", "G.8275.1 Delay_Req dropped (queue full).", atomic_load(&g1_dreq_drops));
    mw_g(w, "ptpgm_g8275_1_sync_without_tx_timestamp_total", "counter", "G.8275.1 Sync sent with a software timestamp.", atomic_load(&g1_txts_fallback));
    mw_g(w, "ptpgm_g8275_1_tx_errors_total", "counter", "G.8275.1 messages the EMAC did not accept.", atomic_load(&g1_tx_errors));
    mw_g(w, "ptpgm_g8275_1_foreign_announce_received_total", "counter", "Announce from other clocks in the G.8275.1 domain (ignored).", atomic_load(&g1_foreign_announce));
    /* ── G.8275.2 (PTP over UDP, unicast) ── */
    mw_g(w, "ptpgm_g8275_2_up", "gauge", "G.8275.2 UDP port is listening.", g2_running ? 1 : 0);
    mw_g(w, "ptpgm_g8275_2_clients_active", "gauge", "G.8275.2 clients with an active grant.", g2_active_clients());
    mw_g(w, "ptpgm_g8275_2_signaling_received_total", "counter", "Signaling messages received.", g2_signaling_rx);
    mw_g(w, "ptpgm_g8275_2_grants_total", "counter", "Unicast transmission requests granted.", g2_grants);
    mw_g(w, "ptpgm_g8275_2_denials_total", "counter", "Unicast transmission requests denied.", g2_denials);
    mw_g(w, "ptpgm_g8275_2_cancels_total", "counter", "Unicast transmission cancellations.", g2_cancels);
    mw_g(w, "ptpgm_g8275_2_sync_sent_total", "counter", "Unicast Sync (+Follow_Up) sent.", g2_sync_tx);
    mw_g(w, "ptpgm_g8275_2_announce_sent_total", "counter", "Unicast Announce sent.", g2_ann_tx);
    mw_g(w, "ptpgm_g8275_2_delay_req_received_total", "counter", "Unicast Delay_Req received.", g2_dreq_rx);
    mw_g(w, "ptpgm_g8275_2_delay_resp_sent_total", "counter", "Unicast Delay_Resp sent.", g2_dresp_tx);
    mw_g(w, "ptpgm_g8275_2_delay_req_without_timestamp_total", "counter", "Delay_Req without a hardware RX timestamp (not answered).", g2_dreq_no_ts);
    mw_g(w, "ptpgm_g8275_2_tx_no_mac_total", "counter", "Messages not sent: next-hop MAC unknown.", g2_tx_no_mac);
    mw_g(w, "ptpgm_g8275_2_tx_errors_total", "counter", "Messages the EMAC did not accept.", g2_tx_errors);

    /* ── NTP ── */
    mw_g(w, "ptpgm_ntp_up", "gauge", "NTP server socket is listening.", g_ntp_running ? 1 : 0);
    mw_g(w, "ptpgm_ntp_requests_total", "counter", "NTP requests answered.", g_ntp_requests);
    mw_g(w, "ptpgm_ntp_unsynchronized_replies_total", "counter", "NTP requests answered while unsynchronised (LI=3).",
         g_ntp_unsync_replies);
    mw_g(w, "ptpgm_ntp_dropped_total", "counter", "Malformed or non-client NTP packets.", g_ntp_dropped);
    mw_g(w, "ptpgm_ntp_clients_active", "gauge", "NTP clients seen in the last 15 minutes.", ntp_active_clients());
    {
        ntp_client_t nc[NTP_CLIENT_TRACK_MAX];
        portENTER_CRITICAL(&g_ntp_lock);
        memcpy(nc, g_ntp_clients, sizeof(nc));
        portEXIT_CRITICAL(&g_ntp_lock);
        mw_head(w, "ptpgm_ntp_client_requests_total", "counter", "NTP requests per active client.");
        for (int i = 0; i < NTP_CLIENT_TRACK_MAX; i++)
        {
            if (nc[i].ip == 0 || now_ms - nc[i].last_seen_ms >= NTP_CLIENT_TIMEOUT_MS)
                continue;
            const uint8_t *b = (const uint8_t *)&nc[i].ip;
            mw_printf(w, "ptpgm_ntp_client_requests_total{address=\"%u.%u.%u.%u\"} %" PRIu32 "\n",
                      b[0], b[1], b[2], b[3], nc[i].requests);
        }
    }

    mw_flush(w);
    esp_err_t err = w->err;
    if (err == ESP_OK)
        err = httpd_resp_send_chunk(req, NULL, 0); /* end of chunked response */
    free(w);
    return err;
}

#endif /* METRICS_H */
