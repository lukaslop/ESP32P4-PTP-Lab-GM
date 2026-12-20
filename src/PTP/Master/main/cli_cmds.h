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
    if (gp_running)
        cli_printf(s, " | gPTP %s", gp_as_capable ? (gp_role == GP_ROLE_PASSIVE ? "passive" : "master") : "not asCapable");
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
    if (gp_running)
    {
        cli_printf(s, "gPTP       802.1AS, %s\n", gp_role_name());
        if (!gp_as_capable)
            cli_printf(s, "           %s\n", gp_why);
        if (gp_link_delay_ns >= 0 || gp_peer_ms)
            cli_printf(s,
                       "           neighbour %02x%02x%02x.%02x%02x.%02x%02x%02x port %u, link delay %ld ns, rate "
                       "ratio %+.3f ppm\n",
                       gp_peer_id[0], gp_peer_id[1], gp_peer_id[2], gp_peer_id[3], gp_peer_id[4], gp_peer_id[5],
                       gp_peer_id[6], gp_peer_id[7], (unsigned)gp_peer_port, (long)gp_link_delay_ns,
                       (gp_nrr - 1.0) * 1e6);
        cli_printf(s,
                   "           Pdelay_Req %" PRIu32 " sent / %" PRIu32 " answered, %" PRIu32 " lost; %" PRIu32
                   " received / %" PRIu32 " answered; Sync %" PRIu32 ", Announce %" PRIu32 " sent\n",
                   atomic_load(&gp_pdreq_tx), atomic_load(&gp_pdresp_rx), atomic_load(&gp_lost),
                   atomic_load(&gp_pdreq_rx), atomic_load(&gp_pdresp_tx), atomic_load(&gp_sync_tx),
                   atomic_load(&gp_ann_tx));
        if (gp_role == GP_ROLE_PASSIVE)
            cli_printf(s, "           better grandmaster %02x%02x%02x.%02x%02x.%02x%02x%02x\n", gp_foreign_gm[0],
                       gp_foreign_gm[1], gp_foreign_gm[2], gp_foreign_gm[3], gp_foreign_gm[4], gp_foreign_gm[5],
                       gp_foreign_gm[6], gp_foreign_gm[7]);
    }
    else
        cli_printf(s, "gPTP       off (ptp.gptp)\n");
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

/* ── list-valued settings (net.routes, acl.allow, acl.deny) ──────────────── */
#define LIST_MAX 16
typedef struct
{
    char buf[256];
    char *it[LIST_MAX];
    int n;
} cli_list_t;

static void list_split(cli_list_t *l, const char *text)
{
    snprintf(l->buf, sizeof(l->buf), "%s", text ? text : "");
    l->n = 0;
    char *save = NULL;
    for (char *t = strtok_r(l->buf, ",;\n", &save); t && l->n < LIST_MAX; t = strtok_r(NULL, ",;\n", &save))
    {
        while (*t == ' ' || *t == '\t')
            t++;
        char *e = t + strlen(t);
        while (e > t && (e[-1] == ' ' || e[-1] == '\t'))
            *--e = '\0';
        if (*t)
            l->it[l->n++] = t;
    }
}

static void list_join(const cli_list_t *l, char *out, size_t n)
{
    size_t o = 0;
    out[0] = '\0';
    for (int i = 0; i < l->n && o < n; i++)
        o += snprintf(out + o, n - o, "%s%s", i ? ", " : "", l->it[i]);
}

/* first word of an item (the prefix of "<prefix> via <gw>") */
static bool item_key_eq(const char *item, const char *key)
{
    size_t kl = strlen(key);
    return !strncasecmp(item, key, kl) && (item[kl] == '\0' || item[kl] == ' ');
}

/* index from "<n>" (1-based) or from a prefix; -1 if not found */
static int list_find(const cli_list_t *l, const char *arg)
{
    char *e;
    long v = strtol(arg, &e, 10);
    if (!*e && v >= 1 && v <= l->n)
        return (int)v - 1;
    for (int i = 0; i < l->n; i++)
        if (item_key_eq(l->it[i], arg))
            return i;
    return -1;
}

static bool list_save(cli_session_t *s, cfg_id_t id, const cli_list_t *l)
{
    char val[300], err[200];
    list_join(l, val, sizeof(val));
    const char *k = settings_key(id), *v = val;
    struct sockaddr_storage ss;
    if (settings_set_batch_from(&k, &v, 1, cli_peer_sa(s, &ss), err, sizeof(err)) != ESP_OK)
    {
        cli_printf(s, "not saved: %s\n", err);
        return false;
    }
    ESP_LOGW("CLI", "%s: %s = '%s'", s->origin, k, val);
    return true;
}

static void list_print(cli_session_t *s, const char *title, const cli_list_t *l, const char *empty)
{
    cli_printf(s, "%s\n", title);
    if (!l->n)
        cli_printf(s, "  %s\n", empty);
    for (int i = 0; i < l->n; i++)
        cli_printf(s, "  %d  %s\n", i + 1, l->it[i]);
}

static int cmd_net_route(cli_session_t *s, int argc, char **argv)
{
    /* the saved value (a reboot setting: CFG_S is the one in use) */
    char saved[256];
    settings_get(CFG_NET_ROUTES, saved, sizeof(saved));
    cli_list_t l;
    list_split(&l, saved);
    const char *sub = argc > 2 ? argv[2] : "list";
    if (!strcmp(sub, "list") || !strcmp(sub, "show"))
    {
        list_print(s, "static routes (net.routes):", &l, "none: everything off-link goes to the default gateway");
        if (strcmp(saved, CFG_S(NET_ROUTES)))
        {
            cli_list_t act;
            list_split(&act, CFG_S(NET_ROUTES));
            list_print(s, "in use until the next 'reboot':", &act, "none");
        }
        return 0;
    }
    if (!strcmp(sub, "add"))
    {
        if (argc != 6 || strcasecmp(argv[4], "via"))
        {
            cli_printf(s, "usage: net route add <prefix> via <gateway>\n");
            return 1;
        }
        int i = list_find(&l, argv[3]);
        char item[120];
        snprintf(item, sizeof(item), "%s via %s", argv[3], argv[5]);
        if (i >= 0)
            l.it[i] = item; /* replace the gateway of an existing prefix */
        else if (l.n < LIST_MAX)
            l.it[l.n++] = item;
        else
        {
            cli_printf(s, "too many routes\n");
            return 1;
        }
    }
    else if (!strcmp(sub, "del") || !strcmp(sub, "delete") || !strcmp(sub, "rm"))
    {
        int i = argc == 4 ? list_find(&l, argv[3]) : -1;
        if (i < 0)
        {
            cli_printf(s, "usage: net route del <n>|<prefix>  (see 'net route')\n");
            return 1;
        }
        for (int k = i; k < l.n - 1; k++) /* keep the order */
            l.it[k] = l.it[k + 1];
        l.n--;
    }
    else if (!strcmp(sub, "clear"))
        l.n = 0;
    else
    {
        cli_printf(s, "usage: net route [list | add <prefix> via <gateway> | del <n>|<prefix> | clear]\n");
        return 1;
    }
    if (!list_save(s, CFG_NET_ROUTES, &l))
        return 1;
    list_print(s, "static routes (net.routes):", &l, "none");
    cli_printf(s, "saved; takes effect after 'reboot'. After the reboot, log in again (SSH or web) within %d "
                  "minutes, otherwise the previous network settings come back.\n",
               SETTINGS_NET_GUARD_S / 60);
    return 0;
}

static int cmd_acl(cli_session_t *s, int argc, char **argv)
{
    cli_list_t al, dl;
    list_split(&al, CFG_S(ACL_ALLOW));
    list_split(&dl, CFG_S(ACL_DENY));
    const char *sub = argc > 1 ? argv[1] : "list";
    if (!strcmp(sub, "list") || !strcmp(sub, "show"))
    {
        list_print(s, "allow (acl.allow):", &al, "empty: every client (minus deny)");
        list_print(s, "deny (acl.deny):", &dl, "empty");
        cli_printf(s, "dropped    %" PRIu32 " packets since boot\n", acl_refused());
        return 0;
    }
    bool clear = !strcmp(sub, "clear");
    bool add = !strcmp(sub, "add");
    bool del = !strcmp(sub, "del") || !strcmp(sub, "delete") || !strcmp(sub, "rm");
    if ((!add && !del && !clear) || argc < (clear ? 3 : 4) ||
        (strcmp(argv[2], "allow") && strcmp(argv[2], "deny")))
    {
        cli_printf(s, "usage: acl [list | add allow|deny <prefix>... | del allow|deny <n>|<prefix> | "
                      "clear allow|deny]\n");
        return 1;
    }
    bool is_allow = !strcmp(argv[2], "allow");
    cli_list_t *l = is_allow ? &al : &dl;
    if (clear)
        l->n = 0;
    else if (add)
    {
        for (int a = 3; a < argc; a++)
        {
            if (list_find(l, argv[a]) >= 0 && strspn(argv[a], "0123456789") != strlen(argv[a]))
            {
                cli_printf(s, "%s is already in the list\n", argv[a]);
                continue;
            }
            if (l->n >= LIST_MAX)
            {
                cli_printf(s, "too many entries\n");
                return 1;
            }
            l->it[l->n++] = argv[a];
        }
    }
    else
    {
        int i = list_find(l, argv[3]);
        if (i < 0)
        {
            cli_printf(s, "%s is not in the %s list (see 'acl')\n", argv[3], argv[2]);
            return 1;
        }
        for (int k = i; k < l->n - 1; k++)
            l->it[k] = l->it[k + 1];
        l->n--;
    }
    if (!list_save(s, is_allow ? CFG_ACL_ALLOW : CFG_ACL_DENY, l))
        return 1;
    list_print(s, is_allow ? "allow (acl.allow):" : "deny (acl.deny):", l, "empty");
    cli_printf(s, "active now.\n");
    return 0;
}

static int cmd_net(cli_session_t *s, int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "route"))
        return cmd_net_route(s, argc, argv);
    if (argc > 1)
    {
        cli_printf(s, "usage: net [route ...]  (see 'help net')\n");
        return 1;
    }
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
    if (CFG_I(NET_IPV6) != 2)
    {
        char gw6[3][96];
        int ng = netsvc_ipv6_gateways(gw6, 3);
        for (int i = 0; i < ng; i++)
            cli_printf(s, "%s %s\n", i ? "          " : "ipv6 gw   ", gw6[i]);
        if (!ng)
            cli_printf(s, "ipv6 gw    none (no router advertisement, net.ipv6_gateway empty)\n");
    }
    {
        cli_list_t rl;
        list_split(&rl, CFG_S(NET_ROUTES));
        for (int i = 0; i < rl.n; i++)
            cli_printf(s, "%s %s\n", i ? "          " : "routes    ", rl.it[i]);
    }
    cli_printf(s, "mdns       %s%s\n", CFG_I(NET_MDNS) && g_hostname[0] ? g_hostname : "off",
               CFG_I(NET_MDNS) && g_hostname[0] ? ".local" : "");
    for (int k = ESP_NETIF_DNS_MAIN; k <= ESP_NETIF_DNS_BACKUP; k++)
    {
        esp_netif_dns_info_t dns = {0};
        char t[48] = "";
        if (!g_eth_netif || esp_netif_get_dns_info(g_eth_netif, k, &dns) != ESP_OK)
            continue;
        if (dns.ip.type == ESP_IPADDR_TYPE_V6)
        {
            ip6_addr_t a6;
            memcpy(a6.addr, dns.ip.u_addr.ip6.addr, sizeof(a6.addr));
            if (!ip6_addr_isany(&a6))
                ip6addr_ntoa_r(&a6, t, sizeof(t));
        }
        else if (dns.ip.u_addr.ip4.addr)
            snprintf(t, sizeof(t), IPSTR, IP2STR(&dns.ip.u_addr.ip4));
        if (t[0])
            cli_printf(s, "dns        %s\n", t);
    }
    if (acl_active())
        cli_printf(s, "acl        active, %" PRIu32 " packets dropped (see 'acl')\n", acl_refused());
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
    {"net",
     "\tnetwork: link, addresses, gateways (IPv4/IPv6), routes, DNS\n"
     "route\tlist the static routes\n"
     "route add <prefix> via <gateway>\tadd a route (or change its gateway),\n"
     "\te.g. 'net route add 10.1.0.0/16 via 10.20.111.5' or\n"
     "\t'net route add 2001:db8:1::/48 via fe80::1'\n"
     "route del <n>|<prefix>\tremove a route\n"
     "route clear\tremove all routes\n"
     "\troutes take effect after 'reboot' (rolled back unless someone logs in\n"
     "\twithin 5 minutes); other addressing: 'config list net.'",
     cmd_net},
    {"acl",
     "\tclient access lists for web, HTTPS, SSH, NTP, G.8275.2\n"
     "add allow <prefix>...\tonly listed clients get in (once the list is non-empty),\n"
     "\te.g. 'acl add allow 10.20.111.0/24 2001:db8::/32'\n"
     "add deny <prefix>...\tthese clients never get an answer (checked first)\n"
     "del allow|deny <n>|<prefix>\tremove an entry\n"
     "clear allow|deny\tempty a list\n"
     "\tchanges apply at once; a change that would lock you out is refused",
     cmd_acl},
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
