/* ============================================================================
 *  web_server.h  --  Drop-in HTTP server for ESP32-P4 PTP Grandmaster
 *
 *  Serves two endpoints:
 *
 *    GET /            -> the status_page.h HTML (served from flash/RAM)
 *    GET /api/status  -> JSON snapshot of every runtime value the page needs
 *
 *  HOW TO USE (one-line integration in main.c):
 *
 *      #include "status_page.h"   // already created
 *      #include "web_server.h"    // this file
 *      ...
 *      // Inside app_main(), AFTER ethernet_init() and AFTER xTaskCreate(...)
 *      // calls, anywhere is fine -- the server self-gates on g_link_up:
 *      web_server_start();
 *
 *  No other changes are required to main.c. The header is a single-include
 *  unit: it pulls in all ESP-IDF and FreeRTOS headers it needs and contains
 *  both the function definitions and the start call. It is designed to be
 *  included EXACTLY ONCE, from main.c, AFTER all the static globals it reads
 *  (g_last_offset, g_freq_ppb, g_integral, g_emac_restart_count, g_sync_seq,
 *  g_announce_seq, g_utc_offset, g_gnss_valid, g_gnss_seconds, g_link_up,
 *  g_l2tap_ready, s_led_state, g_phc_offset_ns, g_lock_qual_ring,
 *  g_lock_acquired_ms, g_settled_after_holdover, g_boot_time_ms, g_eth_netif,
 *  g_src_mac, g_clock_id, g_hostname) and after the function
 *  slave_active_count() is
 *  defined. The simplest place is right above app_main(), at the bottom of
 *  main.c.
 *
 *  Required component dependency: add "esp_http_server" and "app_update" to
 *  your component's CMakeLists.txt REQUIRES list (or your main component's
 *  idf_component_register REQUIRES). Example:
 *
 *      idf_component_register(SRCS "main.c"
 *                             INCLUDE_DIRS "."
 *                             REQUIRES esp_http_server app_update esp_netif
 *                                      esp_eth esp_timer esp_system esp_event
 *                                      freertos driver)
 *
 *  Memory cost: ~6 KB stack for the httpd task plus ~32 KB rodata for the
 *  embedded HTML. Total RAM impact is negligible.
 *
 *  Project: https://github.com/lukaslop/ESP32P4-PTP-Lab-GM
 *           (based on https://github.com/Montecri/GNSSTimeServer, src/PTP/Master)
 *  Target : ESP32-P4-Function-EV-Board, ESP-IDF v5.5.4
 * ============================================================================ */

#ifndef WEB_SERVER_H
#define WEB_SERVER_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <time.h>
#include <sys/time.h>

#include "sdkconfig.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_chip_info.h"
#include "esp_app_desc.h"
#include "esp_idf_version.h"
#include "esp_netif.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_mac.h"

/* CPU frequency: read from menuconfig (CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ).
 * The boot log shows 360 MHz on this P4 build; we surface the configured
 * value rather than calling the private esp_clk_cpu_freq() API. */
#ifdef CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ
  #define WEB_CPU_MHZ  CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ
#else
  #define WEB_CPU_MHZ  360
#endif

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "status_page.h"   /* defines STATUS_PAGE_HTML */
#include "ota_page.h"      /* defines OTA_PAGE_HTML */

#include <stdarg.h>

/* ── Bounded JSON append ──
 * snprintf returns the WOULD-HAVE-written length when it truncates; the
 * naive `off += snprintf(buf + off, CAP - off, ...)` pattern therefore
 * lets `off` sail past CAP on the first truncation, after which the next
 * call's `CAP - off` underflows (size_t) and writes out of bounds. The
 * buffers here are generously sized, so that was latent — this helper
 * makes it impossible: `off` saturates at CAP-1 (the NUL) and further
 * appends become no-ops, yielding truncated-but-safe JSON. Defined before
 * ota_handler.h so ota_info_handler can use it too (single-TU include
 * chain, see the file header). */
__attribute__((format(printf, 4, 5)))
static size_t web_append(char *buf, size_t cap, size_t off, const char *fmt, ...)
{
    if (off >= cap)
        return off;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + off, cap - off, fmt, ap);
    va_end(ap);
    if (n < 0)
        return off;
    off += (size_t)n;
    if (off >= cap)
        off = cap - 1;
    return off;
}

#include "ota_handler.h"
#include "esp_https_server.h"
#include "https_cert.h"   /* defines ota_upload_handler, ota_info_handler */

/* The static globals below are defined in main.c. They are referenced
 * directly because this header is included from main.c (single TU). */

static const char *WEB_TAG = "WEB";
static httpd_handle_t g_https_server = NULL; /* web.https, started by https_start() */

/* ----------------------------------------------------------------------------
 *  GET /  --  serves the embedded HTML page
 * --------------------------------------------------------------------------- */
static esp_err_t root_handler(httpd_req_t *req)
{
    settings_net_confirm();
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    return httpd_resp_send(req, STATUS_PAGE_HTML, HTTPD_RESP_USE_STRLEN);
}

/* ----------------------------------------------------------------------------
 *  Small helpers used by status_handler
 * --------------------------------------------------------------------------- */

/* Translate the led_state_t enum (defined in main.c) into the strings the
 * front-end expects. */
static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r)
    {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_EXT: return "external pin";
    case ESP_RST_SW: return "software (reboot/OTA)";
    case ESP_RST_PANIC: return "panic (crash)";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "other watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "SDIO";
    default: return "unknown";
    }
}

static const char *web_state_str(led_state_t s)
{
    switch (s)
    {
    case LED_STATE_NO_LINK:   return "NO_LINK";
    case LED_STATE_ACQUIRING: return "ACQUIRING";
    case LED_STATE_LOCKED:    return "LOCKED";
    case LED_STATE_HOLDOVER:  return "HOLDOVER";
    case LED_STATE_FAULT:     return "FAULT";
    default:                  return "UNKNOWN";
    }
}


/* ----------------------------------------------------------------------------
 *  web_append_bmca  --  shared "bmca":{...} JSON fragment
 *
 *  Used by both /api/status and GET /api/bmca so the two endpoints can never
 *  disagree about BMCA state. Never calls build_local_dataset() or
 *  advertised_clock_class() (side effect on g_settled_after_holdover) and
 *  never writes into *v (single-writer seqlock — httpd only reads).
 * --------------------------------------------------------------------------- */
static size_t web_append_bmca(char *buf, size_t cap, size_t off,
                              bool i_am_master, int64_t uptime_ms,
                              const bmca_view_t *v)
{
    off = web_append(buf, cap, off, "\"bmca\":{");

    /* local: MASTER reads the packed dataset last placed on the wire;
     * PASSIVE reads the seqlock snapshot (refreshed on every accepted
     * Announce via bmca_update -> build_local_dataset in ptp_rx_task). */
    if (i_am_master)
    {
        uint32_t packed = atomic_load(&g_local_ds_packed);
        if (packed == 0)
        {
            off = web_append(buf, cap, off, "\"local\":null,");
        }
        else
        {
            off = web_append(buf, cap, off,
                "\"local\":{\"priority1\":%u,\"clock_class\":%u,\"accuracy\":%u,"
                "\"variance\":65535,\"priority2\":%u},",
                (unsigned)((packed >> 16) & 0xFF), (unsigned)(packed & 0xFF),
                (unsigned)((packed >> 8) & 0xFF), (unsigned)((packed >> 24) & 0xFF));
        }
    }
    else if (v->local_valid)
    {
        off = web_append(buf, cap, off,
            "\"local\":{\"priority1\":%u,\"clock_class\":%u,\"accuracy\":%u,"
            "\"variance\":%u,\"priority2\":%u},",
            v->local.priority1, v->local.clock_class, v->local.accuracy,
            v->local.variance, v->local.priority2);
    }
    else
    {
        off = web_append(buf, cap, off, "\"local\":null,");
    }

    /* peer + peer_better */
    if (v->peer_valid)
    {
        char peer_str[24];
        snprintf(peer_str, sizeof(peer_str), "%02X%02X %02X%02X %02X%02X %02X%02X",
                 v->peer.clock_id[0], v->peer.clock_id[1], v->peer.clock_id[2], v->peer.clock_id[3],
                 v->peer.clock_id[4], v->peer.clock_id[5], v->peer.clock_id[6], v->peer.clock_id[7]);
        off = web_append(buf, cap, off,
            "\"peer\":{\"clock_id\":\"%s\",\"priority1\":%u,\"clock_class\":%u,"
            "\"accuracy\":%u,\"variance\":%u,\"priority2\":%u,\"steps_removed\":%u},"
            "\"peer_better\":%s,",
            peer_str, v->peer.priority1, v->peer.clock_class, v->peer.accuracy,
            v->peer.variance, v->peer.priority2, v->peer.steps_removed,
            v->peer_better ? "true" : "false");
    }
    else
    {
        off = web_append(buf, cap, off, "\"peer\":null,\"peer_better\":null,");
    }

    const char *decided = bmca_field_str(v->decided_by);
    off = decided ? web_append(buf, cap, off, "\"decided_by\":\"%s\",", decided)
                 : web_append(buf, cap, off, "\"decided_by\":null,");

    if (v->cand_valid)
    {
        char cand_str[24];
        snprintf(cand_str, sizeof(cand_str), "%02X%02X %02X%02X %02X%02X %02X%02X",
                 v->cand_id[0], v->cand_id[1], v->cand_id[2], v->cand_id[3],
                 v->cand_id[4], v->cand_id[5], v->cand_id[6], v->cand_id[7]);
        off = web_append(buf, cap, off, "\"candidate\":{\"clock_id\":\"%s\",\"count\":%u},",
                         cand_str, (unsigned)v->cand_count);
    }
    else
    {
        off = web_append(buf, cap, off, "\"candidate\":null,");
    }

    if (v->last_ann_rx_ms > 0)
        off = web_append(buf, cap, off, "\"last_announce_rx_age_ms\":%lld,",
                         (long long)(uptime_ms - v->last_ann_rx_ms));
    else
        off = web_append(buf, cap, off, "\"last_announce_rx_age_ms\":null,");

    off = web_append(buf, cap, off, "\"role_changes\":%" PRIu32 ",\"events\":[",
                     v->role_changes);

    /* events[]: ring holds up to BMCA_EVENT_RING entries, oldest overwritten
     * first; ev_next is the slot the NEXT write will use, so ev_next-1 is
     * the newest entry. Walk backwards for newest-first order. */
    bool first = true;
    for (uint8_t k = 0; k < v->ev_count; k++)
    {
        int idx = ((int)v->ev_next - 1 - (int)k + BMCA_EVENT_RING) % BMCA_EVENT_RING;
        const bmca_event_t *e = &v->ev[idx];
        const char *reason = bmca_reason_str(e->reason);
        const char *field = bmca_field_str(e->decided_by);

        off = web_append(buf, cap, off, "%s{\"t_ms\":%lld,\"to\":\"%s\",\"reason\":\"%s\",",
                         first ? "" : ",", (long long)e->t_ms,
                         e->to_master ? "MASTER" : "PASSIVE", reason ? reason : "?");
        if (e->peer_valid)
            off = web_append(buf, cap, off, "\"peer\":\"%02X%02X %02X%02X %02X%02X %02X%02X\",",
                             e->peer_id[0], e->peer_id[1], e->peer_id[2], e->peer_id[3],
                             e->peer_id[4], e->peer_id[5], e->peer_id[6], e->peer_id[7]);
        else
            off = web_append(buf, cap, off, "\"peer\":null,");
        off = field ? web_append(buf, cap, off, "\"decided_by\":\"%s\"}", field)
                   : web_append(buf, cap, off, "\"decided_by\":null}");
        first = false;
    }

    off = web_append(buf, cap, off, "]}");
    return off;
}

/* ----------------------------------------------------------------------------
 *  GET /api/status  --  JSON snapshot
 *
 *  Builds the JSON document the front-end expects (see contract in
 *  status_page.h). Uses snprintf into a fixed buffer rather than cJSON to
 *  keep heap pressure minimal during the high-frequency poll.
 * --------------------------------------------------------------------------- */
static esp_err_t status_handler(httpd_req_t *req)
{
    settings_net_confirm(); /* someone reached us: keep new network settings */
    /* ---------- snapshot every global into local variables ---------- */
    bool   link_up      = atomic_load(&g_link_up);
    bool   l2tap_ready  = atomic_load(&g_l2tap_ready);
    led_state_t st      = atomic_load(&s_led_state);
    bool   i_am_master  = g_i_am_master;

    int64_t offset_ns   = g_last_offset;
    double  freq_ppb    = g_freq_ppb;
    double  integ       = g_integral;
    int     tai_off     = g_utc_offset;
    bool    gnss_valid   = g_gnss_valid;
    time_t  gnss_sec     = g_gnss_seconds;
    time_t  last_gnss_up = g_last_gnss_update;
    int64_t phc_resid   = g_phc_offset_ns;
    uint8_t lock_qual   = 0;  /* good samples (within LOCK_QUAL_GOOD_NS) in the quality window, as on the OLED */
    for (int i = 0; i < LOCK_QUAL_WINDOW; i++)
        lock_qual += g_lock_qual_ring[i];
    int64_t lock_ms     = g_lock_acquired_ms;
    bool    settled     = g_settled_after_holdover;
    uint16_t sync_seq   = g_sync_seq;
    uint16_t ann_seq    = g_announce_seq;
    uint32_t emac_rst   = g_emac_restart_count;
    int      slaves     = slave_active_count();
    uint32_t pps_seq    = g_pps_capture_seq;     /* real PPS edge count */
    uint32_t coast_xtra = g_pps_coast_extra;     /* extra (glitch) PPS edges seen */
    uint32_t coast_miss = g_pps_coast_missing;   /* missing PPS edges seen */
    bool     sec_agree  = g_seconds_agree;       /* receiver and PHC agree on the second */
    int32_t  sec_diff   = g_seconds_diff;        /* receiver second - PHC second (0 = agree) */
    uint32_t sec_dis_n  = g_seconds_disagree_n;  /* consecutive checks with that difference */
    uint32_t rej_total  = g_total_rejects;       /* lifetime servo rejects */
    uint32_t rej_streak = g_consecutive_rejects; /* live reject streak */
    bool     promisc    = g_promiscuous;

    int64_t  now_ms     = esp_timer_get_time() / 1000;
    int64_t  uptime_ms  = now_ms - g_boot_time_ms;
    int64_t  uptime_s   = uptime_ms / 1000;

    /* BMCA seqlock snapshot, taken once and shared with web_append_bmca. A
     * failed snapshot (extremely rare — see bmca_view_snapshot) degrades to
     * "bmca":null rather than failing the whole /api/status response. */
    bmca_view_t bmca_snap;
    bool bmca_ok = bmca_view_snapshot(&bmca_snap);

    /* Heap stats */
    size_t heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t heap_min  = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    size_t heap_lfb  = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

    /* heap_leak: delta vs. the baseline heap_monitor_task took ~10 s after
     * boot; null until that baseline exists. */
    uint32_t heap_baseline = atomic_load(&g_heap_baseline_free);
    bool     have_leak     = (heap_baseline != 0);
    int32_t  heap_leak     = have_leak ? (int32_t)heap_free - (int32_t)heap_baseline : 0;

    /* ESP32-P4 retention-capable internal SRAM. This reports the live
     * capability heap, rather than a build-specific address copied from the
     * startup log. */
#ifdef MALLOC_CAP_RETENTION
    size_t retent_total = heap_caps_get_total_size(MALLOC_CAP_RETENTION);
    size_t retent_free  = heap_caps_get_free_size(MALLOC_CAP_RETENTION);
#else
    size_t retent_total = 0;
    size_t retent_free  = 0;
#endif

    /* Watchdog health */
    uint8_t  wdt_state  = atomic_load(&g_wdt_state);
    uint32_t wdt_alerts = atomic_load(&g_wdt_alerts);
    uint32_t wdt_last_s = atomic_load(&g_wdt_last_alert_s);
    const char *wdt_state_str;
    switch ((wdt_state_t)wdt_state)
    {
    case WDT_ARMING:        wdt_state_str = "arming";        break;
    case WDT_OK:             wdt_state_str = "ok";            break;
    case WDT_PHC_FROZEN:     wdt_state_str = "phc_frozen";    break;
    case WDT_HEAP_CRITICAL:  wdt_state_str = "heap_critical"; break;
    case WDT_RESTART_LIMIT:  wdt_state_str = "restart_limit"; break;
    default:                 wdt_state_str = "arming";        break;
    }

    /* App info (project name, version, compile time, ELF SHA) */
    const esp_app_desc_t *app = esp_app_get_description();

    /* Chip info */
    esp_chip_info_t chip;
    esp_chip_info(&chip);

    /* MAC address */
    char mac_str[18] = {0};
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             g_src_mac[0], g_src_mac[1], g_src_mac[2],
             g_src_mac[3], g_src_mac[4], g_src_mac[5]);

    /* Clock ID (8-byte EUI-64 derived) */
    char clk_str[24] = {0};
    snprintf(clk_str, sizeof(clk_str), "%02X%02X %02X%02X %02X%02X %02X%02X",
             g_clock_id[0], g_clock_id[1], g_clock_id[2], g_clock_id[3],
             g_clock_id[4], g_clock_id[5], g_clock_id[6], g_clock_id[7]);

    /* IP address + source ("Static"/"DHCP", null while unassigned) */
    char ip_str[20] = "0.0.0.0";
    bool have_ip = false;
    if (g_eth_netif)
    {
        esp_netif_ip_info_t ipinfo;
        if (esp_netif_get_ip_info(g_eth_netif, &ipinfo) == ESP_OK && ipinfo.ip.addr != 0)
        {
            snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&ipinfo.ip));
            have_ip = true;
        }
    }
    bool static_ip = g_static_applied;

    /* GNSS UTC epoch seconds (number), null when GNSS time isn't valid */
    bool have_gnss_utc = gnss_valid && gnss_sec > 1577836800LL;

    /* "Locked for", now a plain second count (0 when not LOCKED) */
    int64_t locked_for_s = 0;
    if (st == LED_STATE_LOCKED && lock_ms > 0)
    {
        locked_for_s = (now_ms - lock_ms) / 1000;
        if (locked_for_s < 0) locked_for_s = 0;
    }

    /* GNSS age in seconds (clamped to a sane range) */
    time_t now_w = time(NULL);
    long gnss_age = (long)(now_w - last_gnss_up);
    if (gnss_age < 0) gnss_age = 0;
    if (gnss_age > 99999) gnss_age = 99999;
    bool gnss_fix = (gnss_age < 3) && gnss_valid;

    /* ---------- build JSON ---------- */
    /* config (~0.7 KB) + bmca (up to ~1.8 KB with 8 events) push the worst
     * case well past the old 8 KB. */
    const size_t BUF_SZ = 12288;
    char *buf = (char *)malloc(BUF_SZ);
    if (!buf)
    {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    size_t off = 0;

    /* ELF SHA256: app_desc holds a 32-byte binary; we want the first 9 hex
     * chars (matches what the front-end displays). */
    char sha_str[20] = {0};
    if (app)
    {
        snprintf(sha_str, sizeof(sha_str),
                 "%02x%02x%02x%02x%02x",
                 app->app_elf_sha256[0], app->app_elf_sha256[1],
                 app->app_elf_sha256[2], app->app_elf_sha256[3],
                 app->app_elf_sha256[4]);
    }

    /* Compile date+time string */
    char compile_str[40] = {0};
    if (app)
    {
        snprintf(compile_str, sizeof(compile_str), "%s %s",
                 app->date, app->time);
    }

    off = web_append(buf, BUF_SZ, off,
        "{"
        "\"chip\":\"ESP32-P4\","
        "\"chip_rev\":\"v%d.%d\","
        "\"cpu_mhz\":%" PRIu32 ","
        "\"project\":\"%s\","
        "\"app_version\":\"%s\","
        "\"idf_version\":\"%s\","
        "\"compile_time\":\"%s\","
        "\"elf_sha\":\"%s\","
        "\"flash_mb\":%" PRIu32 ","
        "\"flash_mode\":\"%s\","
        "\"flash_mhz\":%" PRIu32 ","
        "\"uptime_s\":%lld,"
        "\"heap_free\":%u,"
        "\"heap_min\":%u,"
        "\"heap_lfb\":%u,",
        chip.revision / 100, chip.revision % 100,
        g_boot_facts.cpu_mhz,
        app ? app->project_name : "PTP_Master",
        app ? app->version      : "unknown",
        app ? app->idf_ver      : esp_get_idf_version(),
        compile_str,
        sha_str,
        g_boot_facts.flash_bytes / (1024u * 1024u),
        g_boot_facts.flash_mode,
        g_boot_facts.flash_mhz,
        (long long)uptime_s,
        (unsigned)heap_free,
        (unsigned)heap_min,
        (unsigned)heap_lfb);

    if (have_leak)
        off = web_append(buf, BUF_SZ, off, "\"heap_leak\":%" PRId32 ",", heap_leak);
    else
        off = web_append(buf, BUF_SZ, off, "\"heap_leak\":null,");

    off = web_append(buf, BUF_SZ, off,
        "\"heap_internal_total\":%u,"
        "\"retent_total\":%u,"
        "\"retent_free\":%u,",
        (unsigned)g_boot_facts.heap_internal_total,
        (unsigned)retent_total,
        (unsigned)retent_free);

    if (g_boot_facts.rtc_heap_total >= 0)
        off = web_append(buf, BUF_SZ, off, "\"rtc_heap_total\":%ld,", g_boot_facts.rtc_heap_total);
    else
        off = web_append(buf, BUF_SZ, off, "\"rtc_heap_total\":null,");
    if (g_boot_facts.tcm_heap_total >= 0)
        off = web_append(buf, BUF_SZ, off, "\"tcm_heap_total\":%ld,", g_boot_facts.tcm_heap_total);
    else
        off = web_append(buf, BUF_SZ, off, "\"tcm_heap_total\":null,");

    off = web_append(buf, BUF_SZ, off,
        "\"link_up\":%s,"
        "\"l2tap_ready\":%s,"
        "\"ip\":\"%s\",",
        link_up     ? "true" : "false",
        l2tap_ready ? "true" : "false",
        ip_str);

    if (have_ip)
        off = web_append(buf, BUF_SZ, off, "\"ip_source\":\"%s\",", static_ip ? "Static" : "DHCP");
    else
        off = web_append(buf, BUF_SZ, off, "\"ip_source\":null,");

    off = web_append(buf, BUF_SZ, off,
        "\"mac\":\"%s\","
        "\"hostname\":\"%s\","
        "\"emac_restarts\":%" PRIu32 ","
        "\"promiscuous\":%s,"
        "\"wdt\":{\"state\":\"%s\",\"alerts\":%" PRIu32 ",",
        mac_str,
        g_hostname[0] ? g_hostname : "",
        emac_rst,
        promisc ? "true" : "false",
        wdt_state_str, wdt_alerts);

    if (wdt_last_s > 0)
        off = web_append(buf, BUF_SZ, off, "\"last_alert_uptime_s\":%" PRIu32 "},", wdt_last_s);
    else
        off = web_append(buf, BUF_SZ, off, "\"last_alert_uptime_s\":null},");

    off = web_append(buf, BUF_SZ, off,
        "\"role\":\"%s\","
        "\"clock_id\":\"%s\",",
        i_am_master ? "MASTER" : "PASSIVE",
        clk_str);

    if (have_gnss_utc)
        off = web_append(buf, BUF_SZ, off, "\"gnss_utc_s\":%lld,", (long long)gnss_sec);
    else
        off = web_append(buf, BUF_SZ, off, "\"gnss_utc_s\":null,");

    off = web_append(buf, BUF_SZ, off,
        "\"tai_offset\":%d,"
        "\"sync_seq\":%u,"
        "\"announce_seq\":%u,"
        "\"slaves_active\":%d,"
        /* servo_gain_set was evaluated (see §4.7 of the BMCA/JSON handover)
         * and deliberately NOT added: LED-derived servo_state already tells
         * the dashboard which gain set is active (ACQUIRING => acquire
         * gains, LOCKED/HOLDOVER => lock gains) without exposing servo_task's
         * internal state enum. */
        "\"servo_state\":\"%s\","
        "\"locked_for_s\":%lld,"
        "\"offset_ns\":%lld,"
        "\"freq_ppb\":%.2f,"
        "\"integrator\":%.2f,"
        "\"lock_qual\":%u,"
        "\"pps_count\":%" PRIu32 ","
        "\"pps_coast_extra\":%" PRIu32 ","
        "\"pps_coast_missing\":%" PRIu32 ","
        "\"pps_hw_capture\":%s,"
        "\"pps_isr_latency_ns\":%ld,"
        "\"pps_hw_fallbacks\":%" PRIu32 ","
        "\"reject_total\":%" PRIu32 ","
        "\"reject_streak\":%" PRIu32 ","
        "\"phc_residual_ns\":%lld,"
        "\"sec_agree\":%s,"
        "\"sec_diff\":%ld,"
        "\"sec_disagree_n\":%" PRIu32 ","
        "\"settled\":%s,"
        "\"gnss_age_s\":%ld,"
        "\"gnss_fix\":%s,",
        tai_off,
        (unsigned)sync_seq,
        (unsigned)ann_seq,
        slaves,
        web_state_str(st),
        (long long)locked_for_s,
        (long long)offset_ns,
        freq_ppb,
        integ,
        (unsigned)lock_qual,
        pps_seq,
        coast_xtra,
        coast_miss,
        g_pps_hw_capture ? "true" : "false",
        (long)g_pps_isr_latency_ns,
        g_pps_hw_fallbacks,
        rej_total,
        rej_streak,
        (long long)phc_resid,
        sec_agree ? "true" : "false",
        (long)sec_diff,
        sec_dis_n,
        settled ? "true" : "false",
        gnss_age,
        gnss_fix ? "true" : "false");

    if (bmca_ok)
        off = web_append_bmca(buf, BUF_SZ, off, i_am_master, uptime_ms, &bmca_snap);
    else
        off = web_append(buf, BUF_SZ, off, "\"bmca\":null");
    off = web_append(buf, BUF_SZ, off, ",");

    /* Device UTC time from the PHC (TAI - UTC offset), for the page clock.
     * Read as late as possible before sending. time_valid follows the NTP
     * rule: servo LOCKED or in HOLDOVER. */
    {
        struct timespec now_ts;
        emac_get_time(&now_ts);
        long long utc_ms = ((long long)now_ts.tv_sec - g_utc_offset) * 1000LL + now_ts.tv_nsec / 1000000;
        bool tvalid = g_phc_ready && (st == LED_STATE_LOCKED || st == LED_STATE_HOLDOVER);
        off = web_append(buf, BUF_SZ, off, "\"utc_ms\":%lld,\"time_valid\":%s,",
                         utc_ms, tvalid ? "true" : "false");
        /* Time zone (setting time.tz) for the page clock: offset and
         * abbreviation in force right now. */
        time_t us = (time_t)(utc_ms / 1000);
        struct tm lt;
        localtime_r(&us, &lt);
        long tz_off = (long)(my_timegm(&lt) - us);
        off = web_append(buf, BUF_SZ, off, "\"tz\":{\"posix\":\"%s\",\"offset_s\":%ld,\"abbr\":\"%s\"},",
                         CFG_S(TIME_TZ), tz_off, tzname[lt.tm_isdst > 0 ? 1 : 0]);
        off = web_append(buf, BUF_SZ, off, "\"reset_reason\":\"%s\",", reset_reason_str(esp_reset_reason()));
        off = web_append(buf, BUF_SZ, off, "\"acl\":{\"active\":%s,\"refused\":%" PRIu32 "},",
                         acl_active() ? "true" : "false", acl_refused());
        {
            char v6[4][48];
            int n6 = netsvc_ipv6_addrs(g_eth_netif, v6, 4);
            off = web_append(buf, BUF_SZ, off, "\"ipv6\":[");
            for (int i = 0; i < n6; i++)
                off = web_append(buf, BUF_SZ, off, "%s\"%s\"", i ? "," : "", v6[i]);
            off = web_append(buf, BUF_SZ, off, "],\"mdns\":%s%s%s,", CFG_I(NET_MDNS) ? "\"" : "",
                             CFG_I(NET_MDNS) ? g_hostname : "null", CFG_I(NET_MDNS) ? ".local\"" : "");
        }
        off = web_append(buf, BUF_SZ, off, "\"https\":{\"mode\":\"%s\",\"running\":%s,\"certificate\":\"%s\"},",
                         CFG_I(WEB_HTTPS) == 0 ? "on" : (CFG_I(WEB_HTTPS) == 1 ? "off" : "only"),
                         g_https_server ? "true" : "false", https_cert_fingerprint());
        off = web_append(buf, BUF_SZ, off, "\"settings\":{\"reboot_required\":%s,\"net_guard\":%s},",
                         settings_reboot_required() ? "true" : "false",
                         settings_net_guard_active() ? "true" : "false");
    }

    off = web_append(buf, BUF_SZ, off,
        "\"g8275_1\":{\"running\":%s,\"domain\":%d,\"dst_mac\":\"%02x-%02x-%02x-%02x-%02x-%02x\","
        "\"peers_active\":%d,\"sync_tx\":%" PRIu32 ",\"announce_tx\":%" PRIu32 ",\"delay_req_rx\":%" PRIu32
        ",\"delay_resp_tx\":%" PRIu32 ",\"delay_req_no_ts\":%" PRIu32 ",\"delay_req_drops\":%" PRIu32
        ",\"txts_fallbacks\":%" PRIu32 ",\"tx_errors\":%" PRIu32 ",\"foreign_announce_rx\":%" PRIu32 "},",
        g1_running ? "true" : "false", G1_DOMAIN, G1_MCAST_MAC[0], G1_MCAST_MAC[1], G1_MCAST_MAC[2],
        G1_MCAST_MAC[3], G1_MCAST_MAC[4], G1_MCAST_MAC[5], g1_active_peers(),
        atomic_load(&g1_sync_tx), atomic_load(&g1_ann_tx), atomic_load(&g1_dreq_rx),
        atomic_load(&g1_dresp_tx), atomic_load(&g1_dreq_no_ts), atomic_load(&g1_dreq_drops),
        atomic_load(&g1_txts_fallback), atomic_load(&g1_tx_errors), atomic_load(&g1_foreign_announce));

    {
        int64_t nowms = esp_timer_get_time() / 1000;
        off = web_append(buf, BUF_SZ, off,
            "\"gptp\":{\"running\":%s,\"as_capable\":%s,\"role\":\"%s\",\"why_short\":\"%s\",\"why\":\"%s\",\"link_delay_ns\":%ld,"
            "\"neighbor_rate_ratio_ppm\":%.3f,\"peer\":\"%02x%02x%02x.%02x%02x.%02x%02x%02x-%u\",\"peer_age_s\":%lld,"
            "\"sync_tx\":%" PRIu32 ",\"announce_tx\":%" PRIu32 ",\"pdelay_req_tx\":%" PRIu32 ",\"pdelay_resp_rx\":%" PRIu32
            ",\"pdelay_req_rx\":%" PRIu32 ",\"pdelay_resp_tx\":%" PRIu32 ",\"lost\":%" PRIu32 ",\"multi\":%" PRIu32
            ",\"no_ts\":%" PRIu32 ",\"tx_errors\":%" PRIu32 ",\"announce_rx\":%" PRIu32 "},",
            gp_running ? "true" : "false", gp_as_capable ? "true" : "false", gp_role_name(), gp_why_short, gp_why,
            (long)gp_link_delay_ns, (gp_nrr - 1.0) * 1e6, gp_peer_id[0], gp_peer_id[1], gp_peer_id[2],
            gp_peer_id[3], gp_peer_id[4], gp_peer_id[5], gp_peer_id[6], gp_peer_id[7], (unsigned)gp_peer_port,
            gp_peer_ms ? (long long)((nowms - gp_peer_ms) / 1000) : -1LL, atomic_load(&gp_sync_tx),
            atomic_load(&gp_ann_tx), atomic_load(&gp_pdreq_tx), atomic_load(&gp_pdresp_rx), atomic_load(&gp_pdreq_rx),
            atomic_load(&gp_pdresp_tx), atomic_load(&gp_lost), atomic_load(&gp_multi), atomic_load(&gp_no_ts),
            atomic_load(&gp_tx_errors), atomic_load(&gp_foreign_announce));
    }

    off = web_append(buf, BUF_SZ, off,
        "\"g8275_2\":{\"running\":%s,\"domain\":%d,\"clients_active\":%d,\"signaling_rx\":%" PRIu32
        ",\"grants\":%" PRIu32 ",\"denials\":%" PRIu32 ",\"cancels\":%" PRIu32 ",\"sync_tx\":%" PRIu32
        ",\"announce_tx\":%" PRIu32 ",\"delay_req_rx\":%" PRIu32 ",\"delay_resp_tx\":%" PRIu32
        ",\"delay_req_no_ts\":%" PRIu32 ",\"tx_no_mac\":%" PRIu32 ",\"tx_errors\":%" PRIu32
        ",\"hook_dreq\":%" PRIu32 ",\"hook_dreq_ts\":%" PRIu32 "},",
        g2_running ? "true" : "false", G2_DOMAIN, g2_active_clients(), g2_signaling_rx, g2_grants, g2_denials,
        g2_cancels, g2_sync_tx, g2_ann_tx, g2_dreq_rx, g2_dresp_tx, g2_dreq_no_ts, g2_tx_no_mac, g2_tx_errors,
        g2_rx_dreq_frames, g2_rx_dreq_ts);

    off = web_append(buf, BUF_SZ, off,
        "\"ntp\":{\"running\":%s,\"requests\":%" PRIu32 ",\"unsync_replies\":%" PRIu32
        ",\"dropped\":%" PRIu32 ",\"clients_active\":%d},",
        g_ntp_running ? "true" : "false", g_ntp_requests, g_ntp_unsync_replies,
        g_ntp_dropped, ntp_active_clients());

    off = web_append(buf, BUF_SZ, off,
        "\"pps_bracket\":{\"timer\":\"%s\",\"n\":%d,\"single_sd_ns\":%.1f,\"width_min_ns\":%u,\"width_max_ns\":%u},",
#if CONFIG_PTP_PPS_CAPTURE_MCPWM
        g_pps_mcpwm ? (g_pps_mcpwm_shift == 2 ? "mcpwm-160MHz" : "mcpwm-80MHz") :
#endif
        (g_pps_gptimer ? "gptimer-40MHz" : "none"),
        PPS_BRACKETS, g_pps_bracket_var_ns2 >= 0 ? sqrt((double)g_pps_bracket_var_ns2) : -1.0,
        (unsigned)g_pps_bracket_wmin, (unsigned)g_pps_bracket_wmax);

    {
        const char *err = g_timing_error_step;
        double px = 0, py = 0, pz = 0;
        gnss_pos_mode_t pm = gnss_effective_position(&px, &py, &pz);
        static const char *const pm_names[] = {"auto", "survey", "fixed", "none"};
        off = web_append(buf, BUF_SZ, off,
            "\"gnss_module\":{\"name\":\"%s\",\"state\":\"%s\",\"error_step\":%s%s%s,"
            "\"version\":\"%s\",\"baud\":%" PRIu32 ",\"position\":{\"mode\":\"%s\",\"setting\":\"%s\"",
            gnss_module_name(), gnss_state(), err ? "\"" : "", err ? err : "null", err ? "\"" : "",
            gnss_version(), gnss_baud(), pm_names[pm], pm_names[CFG_I(GNSS_POS)]);
        if (pm == GNSS_POS_FIXED)
            off = web_append(buf, BUF_SZ, off, ",\"ecef\":[%.4f,%.4f,%.4f]", px, py, pz);
        off = web_append(buf, BUF_SZ, off, "}");
        if (gnss_module() == GNSS_MOD_LG290P)
        {
            lg290p_survey_t sv;
            lg290p_get_survey(&sv);
            off = web_append(buf, BUF_SZ, off,
                ",\"survey\":{\"valid\":%d,\"obs\":%" PRIu32 ",\"min_obs\":%" PRIu32 ",\"mean_acc_m\":%.3f,\"target_acc_m\":%.2f,\"age_ms\":%lld}",
                sv.valid, sv.obs, sv.cfg_dur, sv.mean_acc_m, CFG_I(GNSS_SVIN_ACC) / 100.0, (long long)sv.age_ms);
        }
        else if (gnss_module() == GNSS_MOD_ZEDF9P)
        {
            ubx_survey_t sv;
            ubx_get_survey(&sv);
            uint32_t tp_rx, tp_tow;
            uint8_t tp_flags;
            ubx_tp_diag(&tp_rx, &tp_tow, &tp_flags);
            off = web_append(buf, BUF_SZ, off,
                ",\"survey\":{\"valid\":%d,\"obs\":%" PRIu32
                ",\"dur_s\":%" PRIu32 ",\"min_dur_s\":%" PRIu32 ",\"mean_acc_m\":%.3f,\"target_acc_m\":%.2f,\"age_ms\":%lld},"
                "\"qerr\":{\"applied\":\"%s\",\"last_ps\":%ld,\"matched\":%" PRIu32 ",\"missed\":%" PRIu32
                ",\"noise_ns\":{\"none\":%.1f,\"plus\":%.1f,\"minus\":%.1f},"
                "\"tp_rx\":%" PRIu32 ",\"tp_last_tow\":%" PRIu32 ",\"tp_last_flags\":%u,\"want_tow\":%" PRIu32 ",\"tp_raw_qerr_ps\":%ld}",
                sv.valid, sv.obs, sv.dur_s, sv.min_dur_s, sv.mean_acc_m, CFG_I(GNSS_SVIN_ACC) / 100.0, (long long)sv.age_ms,
                g_qerr_sign > 0 ? "plus" : (g_qerr_sign < 0 ? "minus" : "none"), (long)g_qerr_last_ps,
                g_qerr_matched, g_qerr_missed,
                isnan(g_qerr_rms[0]) ? -1.0 : g_qerr_rms[0], isnan(g_qerr_rms[1]) ? -1.0 : g_qerr_rms[1],
                isnan(g_qerr_rms[2]) ? -1.0 : g_qerr_rms[2], tp_rx, tp_tow, (unsigned)tp_flags, g_qerr_want_tow,
                (long)ubx_tp_last_qerr_raw());
        }
        off = web_append(buf, BUF_SZ, off, "},");
        xcheck_info_t xc;
        xcheck_get(&xc);
        if (xc.valid)
            off = web_append(buf, BUF_SZ, off,
                "\"xcheck\":{\"peer\":\"%02X%02X%02X.%02X%02X.%02X%02X%02X\",\"offset_ns\":%lld,\"delay_ns\":%lld,"
                "\"mean_ns\":%.1f,\"sd_ns\":%.1f,\"n\":%d,\"results\":%" PRIu32 ",\"age_s\":%lld},",
                xc.peer[0], xc.peer[1], xc.peer[2], xc.peer[3], xc.peer[4], xc.peer[5], xc.peer[6], xc.peer[7],
                (long long)xc.offset_ns, (long long)xc.delay_ns, xc.mean_ns, xc.sd_ns, xc.n, xc.results,
                (long long)((esp_timer_get_time() / 1000 - xc.updated_ms) / 1000));
        else
            off = web_append(buf, BUF_SZ, off, "\"xcheck\":null,");
        hm_info_t hm;
        hm_get(&hm);
        off = web_append(buf, BUF_SZ, off,
            "\"holdover_model\":{\"enabled\":%s,\"bins\":%d,\"t_min_c\":%.0f,\"t_max_c\":%.0f,"
            "\"slope_ppb_per_c\":%.3f,\"temp_c\":%.1f,\"samples\":%" PRIu32 "},",
            CFG_I(HOLD_TEMPCOMP) ? "true" : "false", hm.bins, isfinite(hm.t_min) ? hm.t_min : -999.0,
            isfinite(hm.t_max) ? hm.t_max : -999.0, isfinite(hm.slope_ppb_c) ? hm.slope_ppb_c : 0.0,
            isfinite(hm.temp_c) ? hm.temp_c : -999.0, hm.samples);
        gnss_integrity_t gi;
        gnss_integrity_get(&gi);
        static const char *const ap[] = {"off", "on", "unknown"};
        off = web_append(buf, BUF_SZ, off,
            "\"gnss_integrity\":{\"trusted\":%s,\"problem\":\"%s\",\"events\":%" PRIu32 ",\"mode\":\"%s\","
            "\"antenna_status\":\"%s\",\"antenna_power\":%s%s%s,\"jamming_state\":%d,\"jamming_indicator\":%d,"
            "\"spoofing_state\":%d,\"position_deviation_m\":%ld,\"step_hold_s\":%lld},",
            gi.trusted ? "true" : "false", gi.problem, gi.events,
            CFG_I(GNSS_INTEGRITY) == 0 ? "holdover" : (CFG_I(GNSS_INTEGRITY) == 1 ? "warn" : "off"),
            gnss_ant_status_name(gi.ant_status), gi.ant_power >= 0 ? "\"" : "",
            gi.ant_power >= 0 && gi.ant_power <= 2 ? ap[gi.ant_power] : "null", gi.ant_power >= 0 ? "\"" : "",
            gi.jam_state, gi.jam_ind, gi.spoof_state, (long)gi.pos_dev_m,
            gi.step_hold_until_ms > esp_timer_get_time() / 1000
                ? (long long)((gi.step_hold_until_ms - esp_timer_get_time() / 1000) / 1000) : 0LL);
    }
    {
        eee_info_t e = g_eee;
        off = web_append(buf, BUF_SZ, off,
            "\"eee\":{\"checked\":%s,\"mmd_ok\":%s,\"phy_id\":\"%04x:%04x\",\"cap\":%u,\"adv\":%u,"
            "\"lp\":%u,\"pcs_status1\":%u,\"active\":%s,\"disabled_by_fw\":%s},",
            e.checked ? "true" : "false", e.mmd_ok ? "true" : "false", e.phy_id1, e.phy_id2,
            e.cap, e.adv, e.lp, e.pcs_stat, e.active ? "true" : "false", e.disabled ? "true" : "false");
    }

    off = web_append(buf, BUF_SZ, off, "%s,", g_config_json);

    /* PTP traffic */
    off = web_append(buf, BUF_SZ, off,
        "\"ptp_traffic\":{\"sync_tx\":%" PRIu32 ",\"announce_tx\":%" PRIu32
        ",\"delay_req_rx\":%" PRIu32 ",\"delay_resp_tx\":%" PRIu32
        ",\"delay_resp_drops\":%" PRIu32 ",\"txts_fallbacks\":%" PRIu32 "},",
        atomic_load(&g_ptp_sync_tx), atomic_load(&g_ptp_announce_tx),
        atomic_load(&g_ptp_delay_req_rx), atomic_load(&g_ptp_delay_resp_tx),
        atomic_load(&g_delay_resp_drops), atomic_load(&g_ptp_txts_fallback));

    /* Lock history */
    {
        portENTER_CRITICAL(&g_lockhist_lock);
        int64_t locked_ms = g_locked_total_ms;
        if (st == LED_STATE_LOCKED)
            locked_ms += now_ms - g_state_since_ms;
        uint32_t locks = g_lock_count, losses = g_lock_losses, hos = g_holdover_events;
        int64_t last_loss = g_last_lock_loss_ms;
        portEXIT_CRITICAL(&g_lockhist_lock);
        double pct = uptime_ms > 0 ? (100.0 * (double)locked_ms / (double)uptime_ms) : 0.0;
        off = web_append(buf, BUF_SZ, off,
            "\"lock_hist\":{\"locks\":%" PRIu32 ",\"lock_losses\":%" PRIu32
            ",\"holdovers\":%" PRIu32 ",\"locked_pct\":%.2f,\"last_loss_ago_s\":",
            locks, losses, hos, pct);
        if (last_loss)
            off = web_append(buf, BUF_SZ, off, "%lld},", (long long)((now_ms - last_loss) / 1000));
        else
            off = web_append(buf, BUF_SZ, off, "null},");
    }

    /* GNSS fix geometry and position */
    {
        portENTER_CRITICAL(&g_pos_lock);
        double lat = g_pos_lat, lon = g_pos_lon, alt = g_pos_alt_m;
        float hacc = g_pos_hacc_m, vacc = g_pos_vacc_m;
        int64_t pms = g_pos_ms;
        portEXIT_CRITICAL(&g_pos_lock);
        off = web_append(buf, BUF_SZ, off,
            "\"gnss_geom\":{\"fix_mode\":%u,\"pdop\":%.2f,\"hdop\":%.2f,\"vdop\":%.2f,\"pos\":",
            (unsigned)g_gnss_fix_mode, g_gnss_pdop_x100 / 100.0, g_gnss_hdop_x100 / 100.0,
            g_gnss_vdop_x100 / 100.0);
        if (pms)
            off = web_append(buf, BUF_SZ, off,
                "{\"lat\":%.7f,\"lon\":%.7f,\"alt_m\":%.2f,\"hacc_m\":%.2f,\"vacc_m\":%.2f,\"age_s\":%lld}",
                lat, lon, alt, (double)hacc, (double)vacc, (long long)((esp_timer_get_time() / 1000 - pms) / 1000));
        else
            off = web_append(buf, BUF_SZ, off, "null");
        off = web_append(buf, BUF_SZ, off, "}}");
    }


    /* web_append() saturates `off` at BUF_SZ-1 on truncation. Never send a
     * truncated (invalid) JSON document. */
    if (off >= BUF_SZ - 2)
    {
        free(buf);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    esp_err_t r = httpd_resp_send(req, buf, off);
    free(buf);
    return r;
}

/* ----------------------------------------------------------------------------
 *  GET /api/bmca  --  standalone BMCA snapshot
 *
 *  Lets the dashboard's BMCA card poll at 1 Hz without the task-table walk
 *  /api/status does. Same seqlock, same web_append_bmca() fragment as
 *  /api/status, so the two endpoints can never disagree.
 * --------------------------------------------------------------------------- */
/* ----------------------------------------------------------------------------
 *  GET /api/sats  --  satellites currently reported by the receiver
 *
 *  {"age_ms":N,"sats":[[talker,prn,sig,elev,az,snr,used],...]}
 *  talker = NMEA talker ("GP","GL","GA","GB","GQ",...), sig = NMEA 4.10
 *  signal ID (0 = not reported), elev/az = degrees (-1 unknown),
 *  snr = C/N0 dB-Hz (0 = not tracked), used = 1 if in the last fix (GSA).
 * --------------------------------------------------------------------------- */
static esp_err_t sats_handler(httpd_req_t *req)
{
    sat_entry_t *snap = (sat_entry_t *)malloc(sizeof(g_sats));
    const size_t BUF_SZ = SAT_TABLE_MAX * 40 + 64;
    char *buf = (char *)malloc(BUF_SZ);
    if (!snap || !buf)
    {
        free(snap);
        free(buf);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    portENTER_CRITICAL(&g_sats_lock);
    memcpy(snap, g_sats, sizeof(g_sats));
    portEXIT_CRITICAL(&g_sats_lock);

    int64_t now_ms = esp_timer_get_time() / 1000;
    int64_t newest = 0;
    size_t off = web_append(buf, BUF_SZ, 0, "{\"sats\":[");
    bool first = true;
    for (int i = 0; i < SAT_TABLE_MAX; i++)
    {
        const sat_entry_t *e = &snap[i];
        if (!e->talker[0] || now_ms - e->seen_ms > SAT_TABLE_EXPIRE_MS)
            continue;
        if (e->seen_ms > newest)
            newest = e->seen_ms;
        bool used = e->used_ms != 0 && now_ms - e->used_ms < SAT_USED_FRESH_MS;
        off = web_append(buf, BUF_SZ, off, "%s[\"%c%c\",%u,%u,%d,%d,%u,%d]",
                         first ? "" : ",", e->talker[0], e->talker[1],
                         (unsigned)e->prn, (unsigned)e->sig, (int)e->elev,
                         (int)e->az, (unsigned)e->snr, used ? 1 : 0);
        first = false;
    }
    off = web_append(buf, BUF_SZ, off, "],\"age_ms\":%lld}",
                     newest ? (long long)(now_ms - newest) : -1LL);
    free(snap);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    esp_err_t r = httpd_resp_send(req, buf, off);
    free(buf);
    return r;
}

/* ----------------------------------------------------------------------------
 *  GET /api/clients  --  PTP clients (by Delay_Req) and NTP clients
 *
 *  {"ptp":[{"id":"xxxxxxfffexxxxxx","req":N,"first_s":S,"last_s":S},...],
 *   "ntp":[{"ip":"a.b.c.d","req":N,"last_s":S},...]}
 *  first_s/last_s = seconds ago. Entries older than the respective
 *  timeout are omitted.
 * --------------------------------------------------------------------------- */
static esp_err_t clients_handler(httpd_req_t *req)
{
    slave_track_t ptp[SLAVE_TRACK_MAX];
    ntp_client_t ntp[NTP_CLIENT_TRACK_MAX];
    portENTER_CRITICAL(&g_slaves_spinlock);
    memcpy(ptp, g_slaves, sizeof(ptp));
    portEXIT_CRITICAL(&g_slaves_spinlock);
    portENTER_CRITICAL(&g_ntp_lock);
    memcpy(ntp, g_ntp_clients, sizeof(ntp));
    portEXIT_CRITICAL(&g_ntp_lock);

    const size_t BUF_SZ = 128 + SLAVE_TRACK_MAX * 96 + NTP_CLIENT_TRACK_MAX * 72 + 8 * 320 + 8 * 140;
    char *buf = (char *)malloc(BUF_SZ);
    if (!buf)
    {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    int64_t now_ms = esp_timer_get_time() / 1000;
    size_t off = web_append(buf, BUF_SZ, 0, "{\"ptp\":[");
    bool first = true;
    for (int i = 0; i < SLAVE_TRACK_MAX; i++)
    {
        const slave_track_t *s = &ptp[i];
        if (s->last_seen_ms == 0 || now_ms - s->last_seen_ms >= SLAVE_TIMEOUT_MS)
            continue;
        off = web_append(buf, BUF_SZ, off,
            "%s{\"id\":\"%02x%02x%02x%02x%02x%02x%02x%02x\",\"req\":%" PRIu32
            ",\"first_s\":%lld,\"last_s\":%lld}",
            first ? "" : ",", s->clock_id[0], s->clock_id[1], s->clock_id[2], s->clock_id[3],
            s->clock_id[4], s->clock_id[5], s->clock_id[6], s->clock_id[7], s->requests,
            (long long)((now_ms - s->first_seen_ms) / 1000), (long long)((now_ms - s->last_seen_ms) / 1000));
        first = false;
    }
    off = web_append(buf, BUF_SZ, off, "],\"g8275_1\":[");
    {
        g1_peer_t pe[G1_PEER_MAX];
        portENTER_CRITICAL(&g1_lock);
        memcpy(pe, g1_peers, sizeof(pe));
        portEXIT_CRITICAL(&g1_lock);
        bool f1 = true;
        for (int i = 0; i < G1_PEER_MAX; i++)
        {
            const g1_peer_t *q = &pe[i];
            if (q->last_ms == 0 || now_ms - q->last_ms >= G1_PEER_TIMEOUT_MS)
                continue;
            off = web_append(buf, BUF_SZ, off,
                "%s{\"id\":\"%02x%02x%02x%02x%02x%02x%02x%02x\",\"port\":%u,"
                "\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"req\":%" PRIu32 ",\"last_s\":%lld}",
                f1 ? "" : ",", q->clock_id[0], q->clock_id[1], q->clock_id[2], q->clock_id[3],
                q->clock_id[4], q->clock_id[5], q->clock_id[6], q->clock_id[7], q->port,
                q->mac[0], q->mac[1], q->mac[2], q->mac[3], q->mac[4], q->mac[5], q->dreq,
                (long long)((now_ms - q->last_ms) / 1000));
            f1 = false;
        }
    }
    off = web_append(buf, BUF_SZ, off, "],\"unicast\":[");
    {
        g2_client_t uc[G2_MAX_CLIENTS];
        portENTER_CRITICAL(&g2_lock);
        memcpy(uc, g2_clients, sizeof(uc));
        portEXIT_CRITICAL(&g2_lock);
        bool f2 = true;
        for (int i = 0; i < G2_MAX_CLIENTS; i++)
        {
            const g2_client_t *c = &uc[i];
            if (!c->ip)
                continue;
            const uint8_t *b = (const uint8_t *)&c->ip;
            off = web_append(buf, BUF_SZ, off,
                "%s{\"ip\":\"%u.%u.%u.%u\",\"id\":\"%02x%02x%02x%02x%02x%02x%02x%02x\",\"grants\":[",
                f2 ? "" : ",", b[0], b[1], b[2], b[3], c->port_id[0], c->port_id[1], c->port_id[2],
                c->port_id[3], c->port_id[4], c->port_id[5], c->port_id[6], c->port_id[7]);
            for (int g = 0; g < G2_NGRANT; g++)
            {
                bool act = c->g[g].active && c->g[g].expire_ms > now_ms;
                if (act)
                    off = web_append(buf, BUF_SZ, off, "%s{\"log\":%d,\"left_s\":%lld}", g ? "," : "",
                                     (int)c->g[g].log, (long long)((c->g[g].expire_ms - now_ms) / 1000));
                else
                    off = web_append(buf, BUF_SZ, off, "%snull", g ? "," : "");
            }
            off = web_append(buf, BUF_SZ, off,
                "],\"sync_tx\":%" PRIu32 ",\"ann_tx\":%" PRIu32 ",\"dreq_rx\":%" PRIu32 ",\"dresp_tx\":%" PRIu32
                ",\"last_s\":%lld}", c->sync_tx, c->ann_tx, c->dreq_rx, c->dresp_tx,
                (long long)((now_ms - c->last_rx_ms) / 1000));
            f2 = false;
        }
    }
    off = web_append(buf, BUF_SZ, off, "],\"ntp\":[");
    first = true;
    for (int i = 0; i < NTP_CLIENT_TRACK_MAX; i++)
    {
        const ntp_client_t *c = &ntp[i];
        if (c->ip == 0 || now_ms - c->last_seen_ms >= NTP_CLIENT_TIMEOUT_MS)
            continue;
        char ipt[48];
        if (c->v6)
            inet_ntop(AF_INET6, c->a6, ipt, sizeof(ipt));
        else
        {
            const uint8_t *b = (const uint8_t *)&c->ip;
            snprintf(ipt, sizeof(ipt), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        }
        off = web_append(buf, BUF_SZ, off,
            "%s{\"ip\":\"%s\",\"req\":%" PRIu32 ",\"last_s\":%lld}",
            first ? "" : ",", ipt, c->requests,
            (long long)((now_ms - c->last_seen_ms) / 1000));
        first = false;
    }
    off = web_append(buf, BUF_SZ, off, "]}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    esp_err_t r = httpd_resp_send(req, buf, off);
    free(buf);
    return r;
}

/* ----------------------------------------------------------------------------
 *  GET /api/offsets  --  servo offset history, 1 sample/s, oldest first
 *
 *  {"interval_s":1,"values":[ns|null,...]}  (null = not locked / holdover)
 * --------------------------------------------------------------------------- */
static esp_err_t offsets_handler(httpd_req_t *req)
{
    int32_t *v = (int32_t *)malloc(2 * sizeof(g_off_hist));
    const size_t BUF_SZ = 2 * OFFSET_HIST_LEN * 12 + 64;
    char *buf = (char *)malloc(BUF_SZ);
    if (!v || !buf)
    {
        free(v);
        free(buf);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    portENTER_CRITICAL(&g_off_hist_lock);
    uint16_t n = g_off_hist_count, head = g_off_hist_head;
    memcpy(v, g_off_hist, sizeof(g_off_hist));
    memcpy(v + OFFSET_HIST_LEN, g_off_hist_raw, sizeof(g_off_hist_raw));
    portEXIT_CRITICAL(&g_off_hist_lock);

    /* "values": servo (averaged) offset, "raw": unaveraged PPS offset */
    size_t off = web_append(buf, BUF_SZ, 0, "{\"interval_s\":1,\"values\":[");
    for (int k = 0; k < 2; k++)
    {
        if (k)
            off = web_append(buf, BUF_SZ, off, "],\"raw\":[");
        for (uint16_t i = 0; i < n; i++)
        {
            int32_t x = v[k * OFFSET_HIST_LEN + (head + OFFSET_HIST_LEN - n + i) % OFFSET_HIST_LEN];
            if (x == OFFSET_HIST_GAP)
                off = web_append(buf, BUF_SZ, off, "%snull", i ? "," : "");
            else
                off = web_append(buf, BUF_SZ, off, "%s%ld", i ? "," : "", (long)x);
        }
    }
    off = web_append(buf, BUF_SZ, off, "]}");
    free(v);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    esp_err_t r = httpd_resp_send(req, buf, off);
    free(buf);
    return r;
}

/* ---------------------------------------------------------------------------
 *  GET /api/gnss/raw          most recent raw sentences from the LG290P
 *  GET /api/gnss/cmd?c=PQTM...  send one PQTM command, return the reply
 *                               (Basic Auth: OTA credential, can change config)
 * --------------------------------------------------------------------------- */
static esp_err_t gnss_not_lg290p(httpd_req_t *req)
{
    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "only available with an LG290P receiver\n");
}

static esp_err_t gnss_raw_handler(httpd_req_t *req)
{
    if (gnss_module() != GNSS_MOD_LG290P)
        return gnss_not_lg290p(req);
    const size_t n = 48 * 122 + 1;
    char *buf = (char *)malloc(n);
    if (!buf)
    {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    size_t len = lg290p_raw_lines(buf, n);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    esp_err_t r = httpd_resp_send(req, buf, len);
    free(buf);
    return r;
}

static void url_decode_inplace(char *s)
{
    char *o = s;
    for (; *s; s++)
    {
        if (*s == '%' && s[1] && s[2])
        {
            char h[3] = {s[1], s[2], 0};
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        }
        else
            *o++ = (*s == '+') ? ' ' : *s;
    }
    *o = 0;
}

static esp_err_t gnss_cmd_handler(httpd_req_t *req)
{
    if (gnss_module() != GNSS_MOD_LG290P)
        return gnss_not_lg290p(req);
    if (ota_check_basic_auth(req) != ESP_OK)
        return ESP_FAIL;
    char q[200], c[160];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "c", c, sizeof(c)) != ESP_OK)
    {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "usage: /api/gnss/cmd?c=PQTMCFGCNST,R\n");
        return ESP_OK;
    }
    url_decode_inplace(c);
    char resp[200];
    int r = lg290p_command(c, resp, sizeof(resp));
    httpd_resp_set_type(req, "text/plain");
    if (r == -2)
    {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "rejected: only PQTM commands, without $ and checksum\n");
    }
    if (r == -1)
        return httpd_resp_sendstr(req, "no response\n");
    strlcat(resp, "\n", sizeof(resp));
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t bmca_handler(httpd_req_t *req)
{
    bool i_am_master = g_i_am_master;
    int64_t uptime_ms = esp_timer_get_time() / 1000 - g_boot_time_ms;

    bmca_view_t v;
    if (!bmca_view_snapshot(&v))
    {
        /* Never emit a torn object. */
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    char clk_str[24];
    snprintf(clk_str, sizeof(clk_str), "%02X%02X %02X%02X %02X%02X %02X%02X",
             g_clock_id[0], g_clock_id[1], g_clock_id[2], g_clock_id[3],
             g_clock_id[4], g_clock_id[5], g_clock_id[6], g_clock_id[7]);

    const size_t BUF_SZ = 2048;
    char *buf = (char *)malloc(BUF_SZ);
    if (!buf)
    {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    size_t off = 0;

    off = web_append(buf, BUF_SZ, off,
        "{\"uptime_ms\":%lld,\"role\":\"%s\",\"clock_id\":\"%s\",",
        (long long)uptime_ms, i_am_master ? "MASTER" : "PASSIVE", clk_str);
    off = web_append_bmca(buf, BUF_SZ, off, i_am_master, uptime_ms, &v);
    off = web_append(buf, BUF_SZ, off, "}");

    if (off >= BUF_SZ - 2)
    {
        free(buf);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    esp_err_t r = httpd_resp_send(req, buf, off);
    free(buf);
    return r;
}

/* ----------------------------------------------------------------------------
 *  POST /api/bmca/priority?p1=N&p2=M  --  runtime priority1/priority2
 *
 *  Same credentials as OTA (ota_check_basic_auth). RAM-only: a reboot
 *  restores PTP_PRIORITY1_DEFAULT/PTP_PRIORITY2_DEFAULT (see g_priority1/
 *  g_priority2 in main.c) — no NVS write, by design.
 * --------------------------------------------------------------------------- */
static esp_err_t bmca_priority_handler(httpd_req_t *req)
{
    if (ota_check_basic_auth(req) != ESP_OK)
        return ESP_FAIL; /* helper already sent 401/503 */

    /* No request body is expected; drain one if present so the connection
     * can be reused cleanly. */
    int remaining = req->content_len;
    char drain[64];
    while (remaining > 0)
    {
        int chunk = remaining < (int)sizeof(drain) ? remaining : (int)sizeof(drain);
        int r = httpd_req_recv(req, drain, chunk);
        if (r <= 0)
            break;
        remaining -= r;
    }

    char query[64] = {0};
    bool have_p1 = false, have_p2 = false;
    long p1 = 0, p2 = 0;

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK)
    {
        char val[8];
        if (httpd_query_key_value(query, "p1", val, sizeof(val)) == ESP_OK)
        {
            char *end = NULL;
            long v = strtol(val, &end, 10);
            if (end == val || *end != '\0' || v < 0 || v > 255)
            {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "p1 must be an integer 0-255");
                return ESP_FAIL;
            }
            p1 = v;
            have_p1 = true;
        }
        if (httpd_query_key_value(query, "p2", val, sizeof(val)) == ESP_OK)
        {
            char *end = NULL;
            long v = strtol(val, &end, 10);
            if (end == val || *end != '\0' || v < 0 || v > 255)
            {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "p2 must be an integer 0-255");
                return ESP_FAIL;
            }
            p2 = v;
            have_p2 = true;
        }
    }

    if (!have_p1 && !have_p2)
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "specify p1 and/or p2 (0-255)");
        return ESP_FAIL;
    }

    /* Takes effect on the next Announce sent and the next Announce
     * received — no forced BMCA re-evaluation needed. */
    if (have_p1) atomic_store(&g_priority1, (uint8_t)p1);
    if (have_p2) atomic_store(&g_priority2, (uint8_t)p2);

    char resp[64];
    int n = snprintf(resp, sizeof(resp), "{\"priority1\":%u,\"priority2\":%u}",
                     (unsigned)atomic_load(&g_priority1), (unsigned)atomic_load(&g_priority2));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, resp, n);
}


/* ----------------------------------------------------------------------------
 *  GET /ota  --  serves the embedded OTA upload page
 * --------------------------------------------------------------------------- */
static esp_err_t ota_page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    return httpd_resp_send(req, OTA_PAGE_HTML, HTTPD_RESP_USE_STRLEN);
}

/* ----------------------------------------------------------------------------
 *  POST /api/reboot  --  restart the device
 *
 *  Same credentials as OTA (ota_check_basic_auth). Answers first, then
 *  restarts from a small task after 1 s (as an OTA update does), so the client
 *  gets the reply. Refused with 409 while an OTA upload is in progress.
 * --------------------------------------------------------------------------- */
static void web_reboot_task(void *arg)
{
    (void)arg;
    ESP_LOGW(WEB_TAG, "Rebooting in 1 second (requested via /api/reboot)...");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

/* ----------------------------------------------------------------------------
 *  Settings (settings.h)
 *
 *  GET  /settings              -> settings page (renders from the schema)
 *  GET  /api/settings          -> schema + stored/active values (no secrets)
 *  POST /api/settings          -> {"key":value,...}, all-or-nothing; admin
 *                                 auth, Content-Type application/json (not
 *                                 CORS-safelisted, so no cross-site posts)
 *  POST /api/settings/reset    -> ?key=<key> or everything; admin auth
 *  GET  /api/settings/export   -> changed settings as JSON (import = POST)
 *
 *  Without any admin credential (no password.txt in the build and none set),
 *  the only accepted change is setting auth.password.
 * --------------------------------------------------------------------------- */
extern const char settings_html_start[] asm("_binary_settings_html_start");
extern const char settings_html_end[] asm("_binary_settings_html_end");

/* Settings pages and APIs: always behind the admin login. Exception: a unit
 * without any credential yet (the settings page is where one is set). */
static esp_err_t settings_auth_gate(httpd_req_t *req)
{
    if (!settings_auth_configured())
        return ESP_OK;
    return ota_check_basic_auth(req);
}

static esp_err_t settings_page_handler(httpd_req_t *req)
{
    if (settings_auth_gate(req) != ESP_OK)
        return ESP_FAIL;
    settings_net_confirm();
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    return httpd_resp_send(req, settings_html_start, settings_html_end - settings_html_start - 1);
}

static esp_err_t settings_send_json(httpd_req_t *req, size_t (*fn)(char *, size_t), const char *disp)
{
    size_t cap = 16384;
    char *buf = malloc(cap);
    if (!buf)
        return httpd_resp_send_500(req);
    size_t len = fn(buf, cap);
    if (len >= cap)
    {
        free(buf);
        cap = len + 256;
        buf = malloc(cap);
        if (!buf)
            return httpd_resp_send_500(req);
        len = fn(buf, cap);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (disp)
        httpd_resp_set_hdr(req, "Content-Disposition", disp);
    esp_err_t r = httpd_resp_send(req, buf, len);
    free(buf);
    return r;
}

static esp_err_t settings_get_handler(httpd_req_t *req)
{
    if (settings_auth_gate(req) != ESP_OK)
        return ESP_FAIL;
    settings_net_confirm();
    return settings_send_json(req, settings_schema_json, NULL);
}

static esp_err_t settings_export_handler(httpd_req_t *req)
{
    if (settings_auth_gate(req) != ESP_OK)
        return ESP_FAIL;
    return settings_send_json(req, cli_export_json, "attachment; filename=\"ptp-master-settings.json\"");
}

static esp_err_t settings_json_error(httpd_req_t *req, const char *status, const char *msg)
{
    char out[320];
    size_t o = 0;
    o += snprintf(out, sizeof(out), "{\"error\":\"");
    for (const char *p = msg; *p && o < sizeof(out) - 4; p++)
    {
        if (*p == '"' || *p == '\\')
            out[o++] = '\\';
        out[o++] = (*p >= 0x20) ? *p : ' ';
    }
    snprintf(out + o, sizeof(out) - o, "\"}");
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t settings_post_handler(httpd_req_t *req)
{
    settings_net_confirm();
    char ct[64] = {0};
    if (httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof(ct)) != ESP_OK ||
        strncasecmp(ct, "application/json", 16) != 0)
        return settings_json_error(req, "415 Unsupported Media Type", "Content-Type must be application/json");
    if (req->content_len <= 0 || req->content_len > 16384)
        return settings_json_error(req, "400 Bad Request", "body missing or too large");

    char *body = malloc(req->content_len + 1);
    if (!body)
        return httpd_resp_send_500(req);
    int got = 0;
    while (got < req->content_len)
    {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0)
        {
            free(body);
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = '\0';

    const char *keys[CFG_COUNT + 8], *vals[CFG_COUNT + 8];
    int n = settings_parse_flat_json(body, keys, vals, CFG_COUNT + 8);
    if (n < 0)
    {
        free(body);
        return settings_json_error(req, "400 Bad Request", "body must be a flat JSON object {\"key\":value,...}");
    }

    /* First-time setup: without any credential only auth.password may be set. */
    bool open_setup = !settings_auth_configured();
    if (open_setup)
    {
        for (int i = 0; i < n; i++)
            if (strcmp(keys[i], "auth.password") != 0)
            {
                free(body);
                return settings_json_error(req, "403 Forbidden", "set auth.password first");
            }
    }
    else if (ota_check_basic_auth(req) != ESP_OK)
    {
        free(body);
        return ESP_FAIL;
    }

    char err[200];
    /* ssh.authorized_keys (settings export) is not a setting: add the keys */
    int added = 0;
    for (int i = 0; i < n; i++)
        if (!strcmp(keys[i], "ssh.authorized_keys"))
        {
            added = cli_ssh_keys_import(vals[i], err, sizeof(err));
            if (added < 0)
            {
                free(body);
                return settings_json_error(req, "400 Bad Request", err);
            }
            keys[i] = keys[n - 1];
            vals[i] = vals[n - 1];
            n--;
            i--;
        }
    struct sockaddr_storage peer;
    socklen_t pl = sizeof(peer);
    bool have_peer = getpeername(httpd_req_to_sockfd(req), (struct sockaddr *)&peer, &pl) == 0;
    esp_err_t e = settings_set_batch_from(keys, vals, n, have_peer ? (struct sockaddr *)&peer : NULL, err, sizeof(err));
    free(body);
    if (e != ESP_OK)
        return settings_json_error(req, "400 Bad Request", err);
    char out[96];
    snprintf(out, sizeof(out), "{\"ok\":true,\"reboot_required\":%s}", settings_reboot_required() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t settings_reset_handler(httpd_req_t *req)
{
    if (ota_check_basic_auth(req) != ESP_OK)
        return ESP_FAIL;
    char q[96] = {0}, key[64] = {0};
    bool have_key = httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
                    httpd_query_key_value(q, "key", key, sizeof(key)) == ESP_OK && key[0];
    esp_err_t e = settings_reset(have_key ? key : NULL);
    if (e != ESP_OK)
        return settings_json_error(req, "400 Bad Request", have_key ? "unknown setting" : "reset failed");
    char out[96];
    snprintf(out, sizeof(out), "{\"ok\":true,\"reboot_required\":%s}", settings_reboot_required() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* ----------------------------------------------------------------------------
 *  Log in the browser (the RAM ring of cli.c, like 'log follow')
 *
 *  GET  /log                  -> log page
 *  GET  /api/log?pos=N        -> {"pos":..,"lost":..,"level":..,"text":".."}
 *                                (new text from byte position N, 0 = oldest)
 *  POST /api/log/level?l=X    -> none|error|warn|info until reboot, or
 *                                "setting" (back to log.level)
 *  Admin auth: the log names clients, IPs and logins.
 * --------------------------------------------------------------------------- */
extern const char log_html_start[] asm("_binary_log_html_start");
extern const char log_html_end[] asm("_binary_log_html_end");

static esp_err_t log_page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    return httpd_resp_send(req, log_html_start, log_html_end - log_html_start - 1);
}

static int s_web_log_level = -1; /* temporary level set from the log page */

static esp_err_t log_get_handler(httpd_req_t *req)
{
    if (ota_check_basic_auth(req) != ESP_OK)
        return ESP_FAIL;
    char q[48] = {0}, v[16] = {0};
    uint32_t pos = 0, lost = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && httpd_query_key_value(q, "pos", v, sizeof(v)) == ESP_OK)
        pos = strtoul(v, NULL, 10);
    char *raw = malloc(4097), *out = malloc(4097 * 6 + 160);
    if (!raw || !out)
    {
        free(raw);
        free(out);
        return httpd_resp_send_500(req);
    }
    size_t n = cli_log_read(&pos, raw, 4097, &lost);
    size_t o = snprintf(out, 160, "{\"pos\":%" PRIu32 ",\"lost\":%" PRIu32 ",\"level\":\"%s\",\"temporary\":%s,\"text\":\"",
                        pos, lost, cli_log_level_name(s_web_log_level >= 0 ? s_web_log_level : CFG_I(LOG_LEVEL)),
                        s_web_log_level >= 0 ? "true" : "false");
    for (size_t i = 0; i < n; i++)
    {
        unsigned char c = (unsigned char)raw[i];
        if (c == '"' || c == '\\')
            out[o++] = '\\', out[o++] = c;
        else if (c == '\n')
            out[o++] = '\\', out[o++] = 'n';
        else if (c < 0x20)
            o += sprintf(out + o, "\\u%04x", c);
        else
            out[o++] = c; /* UTF-8 passes through */
    }
    o += sprintf(out + o, "\"}");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_send(req, out, o);
    free(raw);
    free(out);
    return r;
}

static esp_err_t log_level_handler(httpd_req_t *req)
{
    if (ota_check_basic_auth(req) != ESP_OK)
        return ESP_FAIL;
    char q[48] = {0}, v[16] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK || httpd_query_key_value(q, "l", v, sizeof(v)) != ESP_OK)
        return settings_json_error(req, "400 Bad Request", "l=none|error|warn|info|setting");
    int lvl = -1;
    if (strcmp(v, "setting"))
    {
        for (int i = 0; i <= CONFIG_LOG_MAXIMUM_LEVEL; i++)
            if (!strcmp(v, cli_log_level_name(i)))
                lvl = i;
        if (lvl < 0)
            return settings_json_error(req, "400 Bad Request", "l=none|error|warn|info|setting");
    }
    cli_log_set_level(lvl);
    s_web_log_level = lvl;
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ----------------------------------------------------------------------------
 *  SSH (cli_ssh.c)
 *
 *  GET  /api/ssh        -> host key fingerprint, login methods, authorized keys
 *  POST /api/ssh/keys   -> {"add":"<authorized_keys line>"} or {"delete":<n>}
 *                          (1-based), admin auth, application/json
 * --------------------------------------------------------------------------- */
static esp_err_t ssh_get_handler(httpd_req_t *req)
{
    if (settings_auth_gate(req) != ESP_OK)
        return ESP_FAIL;
    return settings_send_json(req, cli_ssh_json, NULL);
}

static esp_err_t ssh_keys_post_handler(httpd_req_t *req)
{
    char ct[64] = {0};
    if (httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof(ct)) != ESP_OK ||
        strncasecmp(ct, "application/json", 16) != 0)
        return settings_json_error(req, "415 Unsupported Media Type", "Content-Type must be application/json");
    if (ota_check_basic_auth(req) != ESP_OK)
        return ESP_FAIL;
    if (req->content_len <= 0 || req->content_len > 1024)
        return settings_json_error(req, "400 Bad Request", "body missing or too large");
    char body[1025];
    int got = 0;
    while (got < req->content_len)
    {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0)
            return ESP_FAIL;
        got += r;
    }
    body[got] = '\0';
    const char *keys[4], *vals[4];
    int n = settings_parse_flat_json(body, keys, vals, 4);
    char err[160] = "expected {\"add\":\"<key line>\"} or {\"delete\":<n>}";
    esp_err_t e = ESP_ERR_INVALID_ARG;
    if (n == 1 && !strcmp(keys[0], "add"))
        e = cli_ssh_key_add(vals[0], err, sizeof(err));
    else if (n == 1 && !strcmp(keys[0], "delete"))
        e = cli_ssh_key_del(atoi(vals[0]), err, sizeof(err));
    if (e != ESP_OK)
        return settings_json_error(req, "400 Bad Request", err);
    return settings_send_json(req, cli_ssh_json, NULL);
}

static httpd_handle_t g_web_server = NULL; /* set by app_main */

/* OTA health check (ota_handler.h): what "the new firmware works" means */
static bool ota_healthy(void)
{
    esp_netif_ip_info_t ii = {0};
    return atomic_load(&g_link_up) && g_eth_netif && esp_netif_get_ip_info(g_eth_netif, &ii) == ESP_OK &&
           ii.ip.addr != 0 && atomic_load(&g_phc_ready) && g_web_server != NULL;
}

static esp_err_t reboot_handler(httpd_req_t *req)
{
    if (ota_check_basic_auth(req) != ESP_OK)
        return ESP_FAIL; /* helper already sent 401/503 */

    /* No request body is expected; drain one if present. */
    int remaining = req->content_len;
    char drain[64];
    while (remaining > 0)
    {
        int chunk = remaining < (int)sizeof(drain) ? remaining : (int)sizeof(drain);
        int r = httpd_req_recv(req, drain, chunk);
        if (r <= 0)
            break;
        remaining -= r;
    }

    httpd_resp_set_type(req, "application/json");
    if (atomic_load(&g_ota_in_progress))
    {
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "{\"error\":\"OTA update in progress\"}");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "{\"rebooting\":true,\"in_ms\":1000}");
    if (xTaskCreate(web_reboot_task, "web_reboot", 2048, NULL, 5, NULL) != pdPASS)
    {
        /* No memory for a 2 KB task: the client was promised a reboot. */
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }
    return ESP_OK;
}

/* ----------------------------------------------------------------------------
 *  web_server_start()  --  start the httpd
 *
 *  Safe to call any time after esp_netif_init() and esp_event_loop_create()
 *  -- which the project already does inside ethernet_init(). The TCP/IP
 *  stack does not need a live link to accept the listening socket; once
 *  Ethernet comes up and DHCP assigns an IP, the server will be reachable
 *  on port 80.
 *
 *  Returns the handle for advanced use, or NULL on failure.
 * --------------------------------------------------------------------------- */
/* All handlers, registered on the HTTP and the HTTPS server alike. */
/* web.auth: every handler goes through this gate (original handler in
 * user_ctx). Without any admin credential there is nothing to check. */
static esp_err_t web_auth_gate(httpd_req_t *req)
{
    if (CFG_I(WEB_AUTH) && settings_auth_configured() && ota_check_basic_auth(req) != ESP_OK)
        return ESP_OK; /* 401 sent */
    esp_err_t (*h)(httpd_req_t *) = req->user_ctx;
    return h(req);
}

static esp_err_t web_register_gated(httpd_handle_t server, const httpd_uri_t *u)
{
    httpd_uri_t g = *u; /* httpd copies the struct */
    g.handler = web_auth_gate;
    g.user_ctx = (void *)u->handler;
    return httpd_register_uri_handler(server, &g);
}
#define httpd_register_uri_handler(s, u) web_register_gated(s, u)

static void web_register_handlers(httpd_handle_t server)
{
    static const httpd_uri_t uri_root = {
        .uri      = "/",
        .method   = HTTP_GET,
        .handler  = root_handler,
        .user_ctx = NULL,
    };
    static const httpd_uri_t uri_status = {
        .uri      = "/api/status",
        .method   = HTTP_GET,
        .handler  = status_handler,
        .user_ctx = NULL,
    };
    static const httpd_uri_t uri_ota_page = {
        .uri      = "/ota",
        .method   = HTTP_GET,
        .handler  = ota_page_handler,
        .user_ctx = NULL,
    };
    static const httpd_uri_t uri_ota_info = {
        .uri      = "/api/ota/info",
        .method   = HTTP_GET,
        .handler  = ota_info_handler,
        .user_ctx = NULL,
    };
    static const httpd_uri_t uri_ota_upload = {
        .uri      = "/api/ota",
        .method   = HTTP_POST,
        .handler  = ota_upload_handler,
        .user_ctx = NULL,
    };
    static const httpd_uri_t uri_bmca = {
        .uri      = "/api/bmca",
        .method   = HTTP_GET,
        .handler  = bmca_handler,
        .user_ctx = NULL,
    };
    static const httpd_uri_t uri_bmca_priority = {
        .uri      = "/api/bmca/priority",
        .method   = HTTP_POST,
        .handler  = bmca_priority_handler,
        .user_ctx = NULL,
    };
    static const httpd_uri_t uri_reboot = {
        .uri      = "/api/reboot",
        .method   = HTTP_POST,
        .handler  = reboot_handler,
        .user_ctx = NULL,
    };

    httpd_register_uri_handler(server, &uri_root);
    httpd_register_uri_handler(server, &uri_status);
    static const httpd_uri_t uri_settings_page = {.uri = "/settings", .method = HTTP_GET, .handler = settings_page_handler};
    static const httpd_uri_t uri_settings_get = {.uri = "/api/settings", .method = HTTP_GET, .handler = settings_get_handler};
    static const httpd_uri_t uri_settings_post = {.uri = "/api/settings", .method = HTTP_POST, .handler = settings_post_handler};
    static const httpd_uri_t uri_settings_reset = {.uri = "/api/settings/reset", .method = HTTP_POST, .handler = settings_reset_handler};
    static const httpd_uri_t uri_settings_export = {.uri = "/api/settings/export", .method = HTTP_GET, .handler = settings_export_handler};
    httpd_register_uri_handler(server, &uri_settings_page);
    httpd_register_uri_handler(server, &uri_settings_get);
    httpd_register_uri_handler(server, &uri_settings_post);
    httpd_register_uri_handler(server, &uri_settings_reset);
    httpd_register_uri_handler(server, &uri_settings_export);
    static const httpd_uri_t uri_ssh_get = {.uri = "/api/ssh", .method = HTTP_GET, .handler = ssh_get_handler};
    static const httpd_uri_t uri_ssh_keys = {.uri = "/api/ssh/keys", .method = HTTP_POST, .handler = ssh_keys_post_handler};
    httpd_register_uri_handler(server, &uri_ssh_get);
    static const httpd_uri_t uri_log_page = {.uri = "/log", .method = HTTP_GET, .handler = log_page_handler};
    static const httpd_uri_t uri_log_get = {.uri = "/api/log", .method = HTTP_GET, .handler = log_get_handler};
    static const httpd_uri_t uri_log_level = {.uri = "/api/log/level", .method = HTTP_POST, .handler = log_level_handler};
    httpd_register_uri_handler(server, &uri_log_page);
    httpd_register_uri_handler(server, &uri_log_get);
    httpd_register_uri_handler(server, &uri_log_level);
    httpd_register_uri_handler(server, &uri_ssh_keys);
    httpd_register_uri_handler(server, &uri_ota_page);
    httpd_register_uri_handler(server, &uri_ota_info);
    httpd_register_uri_handler(server, &uri_ota_upload);
    httpd_register_uri_handler(server, &uri_bmca);
    httpd_register_uri_handler(server, &uri_bmca_priority);
    httpd_register_uri_handler(server, &uri_reboot);

    static const httpd_uri_t uri_sats = {
        .uri      = "/api/sats",
        .method   = HTTP_GET,
        .handler  = sats_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &uri_sats);

    static const httpd_uri_t uri_clients = {
        .uri      = "/api/clients",
        .method   = HTTP_GET,
        .handler  = clients_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &uri_clients);

    static const httpd_uri_t uri_offsets = {
        .uri      = "/api/offsets",
        .method   = HTTP_GET,
        .handler  = offsets_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &uri_offsets);

    static const httpd_uri_t uri_metrics = {
        .uri      = "/metrics",
        .method   = HTTP_GET,
        .handler  = metrics_handler,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &uri_metrics);
    static const httpd_uri_t uri_gnss_raw = {
        .uri = "/api/gnss/raw", .method = HTTP_GET, .handler = gnss_raw_handler, .user_ctx = NULL};
    static const httpd_uri_t uri_gnss_cmd = {
        .uri = "/api/gnss/cmd", .method = HTTP_GET, .handler = gnss_cmd_handler, .user_ctx = NULL};
    httpd_register_uri_handler(server, &uri_gnss_raw);
    httpd_register_uri_handler(server, &uri_gnss_cmd);

}
#undef httpd_register_uri_handler

/* web.https = only: every HTTP request gets a redirect to the same path on
 * HTTPS. */
static esp_err_t https_redirect_handler(httpd_req_t *req)
{
    char host[64] = {0}, loc[640];
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK)
    {
        esp_netif_ip_info_t ii = {0};
        if (g_eth_netif)
            esp_netif_get_ip_info(g_eth_netif, &ii);
        snprintf(host, sizeof(host), IPSTR, IP2STR(&ii.ip));
    }
    char *colon = strchr(host, ':'); /* drop an explicit :80 */
    if (colon && !strchr(colon + 1, ']'))
        *colon = '\0';
    snprintf(loc, sizeof(loc), "https://%s%s", host, req->uri);
    httpd_resp_set_status(req, "301 Moved Permanently");
    httpd_resp_set_hdr(req, "Location", loc);
    return httpd_resp_send(req, NULL, 0);
}

static void web_register_redirect(httpd_handle_t server)
{
    static const httpd_uri_t r_get = {.uri = "/*", .method = HTTP_GET, .handler = https_redirect_handler};
    static const httpd_uri_t r_post = {.uri = "/*", .method = HTTP_POST, .handler = https_redirect_handler};
    httpd_register_uri_handler(server, &r_get);
    httpd_register_uri_handler(server, &r_post);
}

/* ----------------------------------------------------------------------------
 *  HTTPS (setting web.https: on = HTTP and HTTPS, only = HTTP redirects,
 *  off). Same handlers on port 443, self-signed ECDSA certificate
 *  (https_cert.c), made once GNSS time is valid on the first start.
 * --------------------------------------------------------------------------- */
static void https_start_task(void *arg)
{
    const char *crt = NULL, *key = NULL;
    bool waited = false;
    for (;;)
    {
        time_t utc = (g_gnss_valid && g_gnss_seconds > 1704067200LL) ? g_gnss_seconds : 0;
        if (https_cert_get(utc, g_hostname[0] ? g_hostname : "ptp-grandmaster", &crt, &key))
            break;
        if (!waited)
            ESP_LOGW(WEB_TAG, "HTTPS: waiting for GNSS time to create the certificate");
        waited = true;
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    httpd_ssl_config_t c = HTTPD_SSL_CONFIG_DEFAULT();
    c.httpd.max_uri_handlers = 32;
    c.httpd.max_open_sockets = 3;
    c.httpd.recv_wait_timeout = 30;
    c.httpd.send_wait_timeout = 10;
    c.servercert = (const uint8_t *)crt;
    c.servercert_len = strlen(crt) + 1;
    c.prvtkey_pem = (const uint8_t *)key;
    c.prvtkey_len = strlen(key) + 1;
    c.port_secure = 443;
    esp_err_t e = httpd_ssl_start(&g_https_server, &c);
    if (e == ESP_OK)
    {
        web_register_handlers(g_https_server);
        ESP_LOGW(WEB_TAG, "HTTPS on port 443, certificate %s", https_cert_fingerprint());
    }
    else
        ESP_LOGE(WEB_TAG, "HTTPS start failed: %s", esp_err_to_name(e));
    vTaskDelete(NULL);
}

static void https_start(void)
{
    if (CFG_I(WEB_HTTPS) != 1) /* 0 on, 1 off, 2 only */
        xTaskCreate(https_start_task, "https_start", 6144, NULL, 2, NULL);
}

static httpd_handle_t web_server_start(void)
{
    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();

    /* The defaults are fine for the status page, but we need extra headroom
     * for OTA uploads: a longer recv timeout (slow uploaders, ~3 MB images)
     * and more URI handlers. */
    config.server_port      = 80;
    config.ctrl_port        = 32768;        /* default; explicit for clarity */
    config.max_open_sockets = 8;            /* page polls 5 endpoints in parallel; needs CONFIG_LWIP_MAX_SOCKETS >= 11 (+1 NTP) */
    config.max_uri_handlers = 32; /* settings, SSH keys, log */ /* +2: /api/gnss/raw, /api/gnss/cmd (LG290P) */           /* /, status, OTA x3, bmca x2, reboot, sats, clients, offsets, metrics (12 used) */
    config.stack_size       = 8192;         /* OTA needs slightly more stack */
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 30;          /* OTA: large uploads can pause */
    config.send_wait_timeout = 10;
    if (CFG_I(WEB_HTTPS) == 2)
        config.uri_match_fn = httpd_uri_match_wildcard; /* redirect everything */

    /* The httpd task itself never goes through task_create_tracked() (IDF
     * creates it internally); register its stack size directly so the
     * dashboard's task table shows a real stack_bytes instead of null. The
     * task name is "httpd" (esp_http_server's httpd_os_thread_create). */

    ESP_LOGI(WEB_TAG, "Starting HTTP server on port %d", config.server_port);
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK)
    {
        ESP_LOGE(WEB_TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return NULL;
    }

    if (CFG_I(WEB_HTTPS) == 2)
        web_register_redirect(server); /* web.https = only: HTTP just redirects */
    else
        web_register_handlers(server);

    ESP_LOGI(WEB_TAG, "HTTP server ready -- open http://<device-ip>/ in a browser");
    ESP_LOGI(WEB_TAG, "  GET  /            -> status page");
    ESP_LOGI(WEB_TAG, "  POST /api/reboot  -> restart (OTA credentials)");
    ESP_LOGI(WEB_TAG, "  GET  /api/status  -> status JSON");
    ESP_LOGI(WEB_TAG, "  GET  /api/bmca    -> BMCA snapshot JSON (1 Hz poll)");
    ESP_LOGI(WEB_TAG, "  GET  /api/sats    -> satellites in view (GSV/GSA)");
    ESP_LOGI(WEB_TAG, "  GET  /api/clients -> PTP and NTP clients");
    ESP_LOGI(WEB_TAG, "  GET  /api/offsets -> servo offset history (5 min, 1 Hz)");
    ESP_LOGI(WEB_TAG, "  GET  /metrics     -> Prometheus metrics");
    ESP_LOGI(WEB_TAG, "  POST /api/bmca/priority -> set priority1/priority2 (OTA auth)");
    ESP_LOGI(WEB_TAG, "  GET  /ota         -> OTA upload page");
    ESP_LOGI(WEB_TAG, "  GET  /api/ota/info-> OTA partition info JSON");
    ESP_LOGI(WEB_TAG, "  POST /api/ota     -> firmware image upload");
    return server;
}

#endif /* WEB_SERVER_H */
