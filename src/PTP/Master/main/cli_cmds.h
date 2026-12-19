/* ============================================================================
 *  cli_cmds.h  --  CLI commands that read the timing core (main.c TU)
 *
 *  Included from main.c after web_server.h, like the web handlers, so the
 *  commands can read the same globals. Generic commands (help, config, log)
 *  are in cli.c. Register with cli_cmds_register() before the console starts.
 * ============================================================================ */
#ifndef CLI_CMDS_H
#define CLI_CMDS_H

#include "cli.h"
#include "cli_ssh.h"

static void cli_fmt_duration(char *out, size_t n, int64_t s)
{
    if (s >= 86400)
        snprintf(out, n, "%lldd %02lld:%02lld:%02lld", (long long)(s / 86400), (long long)(s % 86400 / 3600),
                 (long long)(s % 3600 / 60), (long long)(s % 60));
    else
        snprintf(out, n, "%02lld:%02lld:%02lld", (long long)(s / 3600), (long long)(s % 3600 / 60),
                 (long long)(s % 60));
}

static const char *cli_gnss_state(void)
{
    return gnss_state();
}

static int cmd_status(cli_session_t *s, int argc, char **argv)
{
    int64_t now_ms = esp_timer_get_time() / 1000;
    char up[32], locked[32] = "-";
    cli_fmt_duration(up, sizeof(up), (now_ms - g_boot_time_ms) / 1000);
    led_state_t st = atomic_load(&s_led_state);
    if (st == LED_STATE_LOCKED && g_lock_acquired_ms > 0)
        cli_fmt_duration(locked, sizeof(locked), (now_ms - g_lock_acquired_ms) / 1000);

    const esp_app_desc_t *app = esp_app_get_description();
    cli_printf(s, "%s %s, up %s\n", app->project_name, app->version, up);
    cli_printf(s, "clock      %s%s, locked for %s\n", web_state_str(st),
               g_i_am_master ? " (grandmaster)" : " (passive: better master on the LAN)", locked);
    cli_printf(s, "offset     %+lld ns   freq %+.1f ppb\n", (long long)g_last_offset, g_freq_ppb);

    time_t last = g_last_gnss_update;
    long age = (long)(time(NULL) - last);
    char utc[32] = "-";
    if (g_gnss_valid && g_gnss_seconds > 1577836800LL)
    {
        struct tm tl;
        time_t t = g_gnss_seconds;
        localtime_r(&t, &tl);
        strftime(utc, sizeof(utc), "%Y-%m-%d %H:%M:%S %Z", &tl);
    }
    cli_printf(s, "gnss       %s %s, %s, %u sats used, fix %s, time %s%s\n", gnss_module_name(), cli_gnss_state(),
               g_gnss_valid && age < 3 ? "valid" : "no valid time", (unsigned)g_gnss_sv_used,
               g_gnss_fix_mode == 3 ? "3D" : (g_gnss_fix_mode == 2 ? "2D" : "none"), utc,
               age > 3 && last ? " (stale)" : "");
    cli_printf(s, "pps        %" PRIu32 " edges, %" PRIu32 " missing, %" PRIu32 " extra\n", g_pps_capture_seq,
               g_pps_coast_missing, g_pps_coast_extra);

    char ip[20] = "-";
    if (g_eth_netif)
    {
        esp_netif_ip_info_t ii;
        if (esp_netif_get_ip_info(g_eth_netif, &ii) == ESP_OK && ii.ip.addr)
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ii.ip));
    }
    cli_printf(s, "network    link %s, %s%s\n", atomic_load(&g_link_up) ? "up" : "DOWN", ip,
               g_static_applied ? " (static)" : "");
    cli_printf(s, "ptp        L2 domain %d: %d clients", (int)PTP_DOMAIN, slave_active_count());
    if (g1_running)
        cli_printf(s, " | G.8275.1 domain %d: %d peers", G1_DOMAIN, g1_active_peers());
    if (g2_running)
        cli_printf(s, " | G.8275.2 domain %d: %d clients", G2_DOMAIN, g2_active_clients());
    cli_printf(s, "\nntp        %d clients, %" PRIu32 " requests\n", ntp_active_clients(), g_ntp_requests);
    if (settings_reboot_required())
        cli_printf(s, "note       saved settings are waiting for a reboot\n");
    return 0;
}

static int cmd_gnss(cli_session_t *s, int argc, char **argv)
{
    const char *err = g_timing_error_step;
    cli_printf(s, "module     %s, state %s%s%s\n", gnss_module_name(), cli_gnss_state(), err ? ", failed at " : "",
               err ? err : "");
    cli_printf(s, "uart       %" PRIu32 " baud%s%s\n", gnss_baud(), gnss_version()[0] ? ", firmware " : "",
               gnss_version());
    double px, py, pz;
    gnss_pos_mode_t pm = gnss_effective_position(&px, &py, &pz);
    if (pm == GNSS_POS_FIXED)
        cli_printf(s, "position   fixed %.4f,%.4f,%.4f (ECEF m)\n", px, py, pz);
    else
        cli_printf(s, "position   %s\n", pm == GNSS_POS_NONE ? "navigation mode" : "survey");
    if (gnss_module() == GNSS_MOD_LG290P)
    {
        lg290p_survey_t sv;
        lg290p_get_survey(&sv);
        cli_printf(s, "survey     valid %d, %" PRIu32 "/%" PRIu32 " observations, mean accuracy %.2f m\n", sv.valid,
                   sv.obs, sv.cfg_dur, sv.mean_acc_m);
    }
    else if (gnss_module() == GNSS_MOD_ZEDF9P && pm == GNSS_POS_SURVEY)
    {
        ubx_survey_t sv;
        ubx_get_survey(&sv);
        cli_printf(s, "survey     %s, %" PRIu32 "/%" PRIu32 " s, %" PRIu32 " observations, mean accuracy %.2f m\n",
                   sv.valid == 2 ? "valid" : (sv.valid == 1 ? "in progress" : "-"), sv.dur_s, sv.min_dur_s,
                   sv.obs, sv.mean_acc_m);
    }
    cli_printf(s, "fix        %s, %u sats used, PDOP %.2f HDOP %.2f VDOP %.2f\n",
               g_gnss_fix_mode == 3 ? "3D" : (g_gnss_fix_mode == 2 ? "2D" : "none"), (unsigned)g_gnss_sv_used,
               g_gnss_pdop_x100 / 100.0, g_gnss_hdop_x100 / 100.0, g_gnss_vdop_x100 / 100.0);
    cli_printf(s, "TAI-UTC    %d s\n", g_utc_offset);
    if (g_pos_ms)
    {
        portENTER_CRITICAL(&g_pos_lock);
        double lat = g_pos_lat, lon = g_pos_lon, alt = g_pos_alt_m;
        float hacc = g_pos_hacc_m, vacc = g_pos_vacc_m;
        portEXIT_CRITICAL(&g_pos_lock);
        cli_printf(s, "position   %.7f %c, %.7f %c, %.1f m above sea level", fabs(lat), lat < 0 ? 'S' : 'N', fabs(lon),
                   lon < 0 ? 'W' : 'E', alt);
        if (hacc >= 0)
            cli_printf(s, ", +-%.2f m horizontal, +-%.2f m vertical (1 sigma, this fix)", hacc, vacc);
        cli_printf(s, "\n");
    }
    gnss_integrity_t gi;
    gnss_integrity_get(&gi);
    static const char *const js[] = {"not monitored", "ok", "warning", "critical"};
    static const char *const ss[] = {"not monitored", "none", "INDICATED", "INDICATED (multiple)"};
    cli_printf(s, "antenna    %s%s\n", gi.ant_status < 0 ? "not reported" : gnss_ant_status_name(gi.ant_status),
               gi.ant_power == 1 ? ", powered" : (gi.ant_power == 0 ? ", not powered" : ""));
    if (gi.jam_state >= 0)
        cli_printf(s, "jamming    %s, indicator %d/255\n", js[gi.jam_state & 3], gi.jam_ind);
    else
        cli_printf(s, "jamming    not reported\n");
    cli_printf(s, "spoofing   %s\n", gi.spoof_state < 0 ? "not reported" : ss[gi.spoof_state & 3]);
    cli_printf(s, "integrity  %s%s, %" PRIu32 " event(s)%s\n", gi.problem[0] ? gi.problem : "ok",
               gi.trusted ? "" : " -> holding over", gi.events,
               gi.pos_dev_m >= 0 ? "" : "");
    if (gi.pos_dev_m >= 0)
        cli_printf(s, "           position %ld m from gnss.fixed_ecef\n", (long)gi.pos_dev_m);
    if (argc > 1 && !strcmp(argv[1], "sats"))
    {
        int64_t now = esp_timer_get_time() / 1000;
        cli_printf(s, "  sys  sv   elev  azim  C/N0  used\n");
        for (int i = 0; i < SAT_TABLE_MAX; i++)
        {
            sat_entry_t e = g_sats[i]; /* copy: written by gnss_task */
            if (!e.talker[0] || now - e.seen_ms > SAT_TABLE_EXPIRE_MS)
                continue;
            cli_printf(s, "  %-3.2s  %3u  %4d  %4d  %4u  %s\n", e.talker, (unsigned)e.prn, e.elev, e.az,
                       (unsigned)e.snr, (e.used_ms && now - e.used_ms < SAT_USED_FRESH_MS) ? "yes" : "");
        }
    }
    return 0;
}

static int cmd_ptp(cli_session_t *s, int argc, char **argv)
{
    cli_printf(s, "clock id   %02X%02X%02X.%02X%02X.%02X%02X%02X\n", g_clock_id[0], g_clock_id[1], g_clock_id[2],
               g_clock_id[3], g_clock_id[4], g_clock_id[5], g_clock_id[6], g_clock_id[7]);
    cli_printf(s, "role       %s, priority1 %u, priority2 %u\n", g_i_am_master ? "grandmaster" : "passive",
               (unsigned)atomic_load(&g_priority1), (unsigned)atomic_load(&g_priority2));
    cli_printf(s, "L2 default domain %d: %d clients, sync seq %u\n", (int)PTP_DOMAIN, slave_active_count(),
               (unsigned)g_sync_seq);
    if (g1_running)
        cli_printf(s,
                   "G.8275.1   domain %d, %02x-%02x-%02x-%02x-%02x-%02x, %d peers, %" PRIu32 " Delay_Req, %" PRIu32
                   " without timestamp, %" PRIu32 " TX errors\n",
                   G1_DOMAIN, G1_MCAST_MAC[0], G1_MCAST_MAC[1], G1_MCAST_MAC[2], G1_MCAST_MAC[3], G1_MCAST_MAC[4],
                   G1_MCAST_MAC[5], g1_active_peers(), atomic_load(&g1_dreq_rx), atomic_load(&g1_dreq_no_ts),
                   atomic_load(&g1_tx_errors));
    else
        cli_printf(s, "G.8275.1   off\n");
    if (g2_running)
        cli_printf(s,
                   "G.8275.2   domain %d, %d clients, %" PRIu32 " grants, %" PRIu32 " denials, %" PRIu32
                   " Delay_Req\n",
                   G2_DOMAIN, g2_active_clients(), g2_grants, g2_denials, g2_dreq_rx);
    else
        cli_printf(s, "G.8275.2   off\n");
    xcheck_info_t xc;
    xcheck_get(&xc);
    if (xc.valid)
        cli_printf(s,
                   "xcheck     vs %02X%02X%02X.%02X%02X.%02X%02X%02X: offset %+lld ns (mean %+.1f, sd %.1f over %d), "
                   "path delay %lld ns, %lld s ago\n",
                   xc.peer[0], xc.peer[1], xc.peer[2], xc.peer[3], xc.peer[4], xc.peer[5], xc.peer[6], xc.peer[7],
                   (long long)xc.offset_ns, xc.mean_ns, xc.sd_ns, xc.n, (long long)xc.delay_ns,
                   (long long)((esp_timer_get_time() / 1000 - xc.updated_ms) / 1000));
    else
        cli_printf(s, "xcheck     %s\n", !CFG_I(PTP_XCHECK) ? "off (ptp.xcheck)"
                                      : (g_i_am_master ? "this unit is the active grandmaster (a passive unit measures it)"
                                                       : "no result yet"));
    return 0;
}

static int cmd_net(cli_session_t *s, int argc, char **argv)
{
    cli_printf(s, "link       %s\n", atomic_load(&g_link_up) ? "up" : "down");
    cli_printf(s, "mac        %02X:%02X:%02X:%02X:%02X:%02X\n", g_src_mac[0], g_src_mac[1], g_src_mac[2],
               g_src_mac[3], g_src_mac[4], g_src_mac[5]);
    cli_printf(s, "hostname   %s\n", g_hostname[0] ? g_hostname : "-");
    esp_netif_ip_info_t ii = {0};
    if (g_eth_netif)
        esp_netif_get_ip_info(g_eth_netif, &ii);
    cli_printf(s, "address    " IPSTR " / " IPSTR ", gateway " IPSTR " (%s)\n", IP2STR(&ii.ip), IP2STR(&ii.netmask),
               IP2STR(&ii.gw), g_static_applied ? (NET_STATIC_MODE ? "static" : "static fallback") : "DHCP");
    char v6[4][48];
    int n6 = netsvc_ipv6_addrs(g_eth_netif, v6, 4);
    for (int i = 0; i < n6; i++)
        cli_printf(s, "%s %s\n", i ? "          " : "ipv6      ", v6[i]);
    if (!n6)
        cli_printf(s, "ipv6       %s\n", CFG_I(NET_IPV6) == 2 ? "off (net.ipv6)" : "no address yet");
    cli_printf(s, "mdns       %s\n", CFG_I(NET_MDNS) && g_hostname[0] ? g_hostname : "off");
    esp_netif_dns_info_t dns = {0};
    if (g_eth_netif && esp_netif_get_dns_info(g_eth_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK &&
        dns.ip.u_addr.ip4.addr)
        cli_printf(s, "dns        " IPSTR "\n", IP2STR(&dns.ip.u_addr.ip4));
    if (settings_net_guard_active())
        cli_printf(s, "note       new network settings, confirmed by this session\n");
    return 0;
}

static int cmd_sys(cli_session_t *s, int argc, char **argv)
{
    const esp_app_desc_t *app = esp_app_get_description();
    cli_printf(s, "firmware   %s %s, built %s %s, IDF %s\n", app->project_name, app->version, app->date, app->time,
               app->idf_ver);
    cli_printf(s, "heap       %u free, %u minimum, %u largest block (internal)\n",
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
               (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    cli_printf(s, "emac       %" PRIu32 " restarts\n", g_emac_restart_count);
    cli_printf(s, "reset      %s\n", reset_reason_str(esp_reset_reason()));
    cli_printf(s, "https      %s%s%s\n", CFG_I(WEB_HTTPS) == 1 ? "off" : (g_https_server ? "port 443" : "not running yet"),
               https_cert_fingerprint()[0] ? ", certificate " : "", https_cert_fingerprint());
    const esp_partition_t *rp = esp_ota_get_running_partition();
    cli_printf(s, "partition  %s, image %s%s\n", rp ? rp->label : "?", g_ota_img_state,
               esp_ota_check_rollback_is_possible() ? ", previous firmware available for rollback" : "");
    return 0;
}

static int cmd_holdover(cli_session_t *s, int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "reset"))
    {
        hm_reset();
        cli_printf(s, "temperature model cleared; it is learned again while locked\n");
        return 0;
    }
    hm_info_t hm;
    hm_get(&hm);
    cli_printf(s, "state      %s\n", g_holdover ? "IN HOLDOVER" : "not in holdover");
    cli_printf(s, "temp comp  %s (holdover.temp_comp), chip at %.1f degC\n", CFG_I(HOLD_TEMPCOMP) ? "on" : "off",
               hm.temp_c);
    if (hm.bins)
        cli_printf(s, "model      %d bins, %.0f..%.0f degC\n", hm.bins, hm.t_min, hm.t_max);
    else
        cli_printf(s, "model      no data yet (learned while locked, 5 min per 1 degC bin)\n");
    if (isfinite(hm.slope_ppb_c))
        cli_printf(s, "slope      %+.2f ppb/degC\n", hm.slope_ppb_c);
    else
        cli_printf(s, "slope      unknown (needs at least 3 degC of range)\n");
    cli_printf(s, "samples    %" PRIu32 " since boot\n", hm.samples);
    return 0;
}

static void cli_reboot_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

static int cmd_reboot(cli_session_t *s, int argc, char **argv)
{
    if (atomic_load(&g_ota_in_progress))
    {
        cli_printf(s, "a firmware update is in progress, not rebooting\n");
        return 1;
    }
    ESP_LOGW("CLI", "%s: reboot", s->origin);
    cli_printf(s, "rebooting...\n");
    s->exit = true;
    xTaskCreate(cli_reboot_task, "cli_reboot", 2048, NULL, 5, NULL);
    return 0;
}

static const cli_cmd_t k_main_cmds[] = {
    {"status", "\tclock, GNSS, network and PTP overview", cmd_status},
    {"gnss",
     "\tGNSS receiver: module, survey, fix\n"
     "sats\tadditionally the satellites in view",
     cmd_gnss},
    {"ptp", "\tPTP ports, clients and counters", cmd_ptp},
    {"net", "\tnetwork: link, address, gateway, DNS", cmd_net},
    {"sys", "\tfirmware version, memory, reset reason", cmd_sys},
    {"ssh",
     "\tSSH server: host key, login methods, open sessions\n"
     "keys\tlist the authorized public keys\n"
     "key add <type> <key> [<comment>]\tauthorize a public key: one line of\n"
     "\t~/.ssh/id_ed25519.pub (Ed25519 or ECDSA)\n"
     "key del <n>\tremove key number <n> (as listed by 'ssh keys')",
     cmd_ssh},
    {"holdover",
     "\tholdover state and the temperature model of the crystal\n"
     "reset\tforget the temperature model (e.g. after a hardware change)",
     cmd_holdover},
    {"reboot", "\trestart the unit", cmd_reboot},
};

static void cli_cmds_register(void)
{
    cli_register(k_main_cmds, sizeof(k_main_cmds) / sizeof(k_main_cmds[0]));
}

#endif /* CLI_CMDS_H */
