/* ============================================================================
 *  settings.h  --  runtime configuration (NVS), set by the end user
 *
 *  Every user-settable value is described once in SETTINGS_TABLE below: key,
 *  type, range, default (from Kconfig, so a build still carries sensible
 *  factory defaults) and whether it applies live or after a reboot. The web
 *  settings page renders itself from settings_schema_json(); a future CLI
 *  uses the same string API (settings_get / settings_set_batch /
 *  settings_reset), so there is exactly one place for parsing and
 *  validation.
 *
 *  Values:
 *    - "stored"  = what is in NVS (or the default), shown and edited by the UI
 *    - "active"  = what this boot runs with (CFG_I / CFG_S). Live settings
 *                  update it immediately, the others at the next boot.
 *  Only values that differ from the default are kept in NVS.
 *
 *  Safety nets:
 *    - Network changes are guarded: after the reboot the unit must be
 *      reached over HTTP within SETTINGS_NET_GUARD_S, otherwise the previous
 *      network settings are restored and it reboots again.
 *    - Holding the button (pin.button) for 5 s during boot erases all
 *      settings (factory defaults).
 * ============================================================================ */
#ifndef SETTINGS_H
#define SETTINGS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    ST_BOOL,   /* 0/1, JSON true/false */
    ST_INT,    /* min..max */
    ST_ENUM,   /* index into opts "a|b|c", JSON string */
    ST_STR,    /* max = max length, validated per key */
    ST_IP4,    /* dotted quad; min = 1: required, 0: may be empty */
    ST_GPIO,   /* header GPIO; min = 1: optional (-1 = not connected) */
    ST_SECRET, /* write-only string, never reported back */
} setting_type_t;

#define SF_REBOOT 0x01 /* takes effect after a reboot */
#define SF_NET 0x02    /* network setting: guarded by the rollback timer */

/* X(id, key, nvs_key, type, int_default, str_default, min, max, opts, flags, group, label, help) */
#define SETTINGS_TABLE(X)                                                                                         \
    X(NET_MODE, "net.mode", "n_mode", ST_ENUM, SETTINGS_DEF_NET_MODE, NULL, 0, 1, "dhcp|static",                  \
      SF_REBOOT | SF_NET, "network", "Address configuration",                                                      \
      "dhcp: DHCP, with the static address as fallback if no server answers. static: always the static address.") \
    X(NET_DHCP_TIMEOUT, "net.dhcp_fallback_s", "n_dhto", ST_INT, CONFIG_PTP_DHCP_FALLBACK_TIMEOUT_MS / 1000, NULL, \
      0, 600, NULL, SF_REBOOT | SF_NET, "network", "DHCP fallback after (s)",                                      \
      "Use the static address if DHCP does not answer within this time after link-up. 0 = never.")                \
    X(NET_IP, "net.ip", "n_ip", ST_IP4, 0, CONFIG_PTP_STATIC_IP, 1, 0, NULL, SF_REBOOT | SF_NET, "network",       \
      "Static IP address", "Static address, also the DHCP fallback.")                                             \
    X(NET_MASK, "net.netmask", "n_mask", ST_IP4, 0, CONFIG_PTP_STATIC_NETMASK, 1, 0, NULL, SF_REBOOT | SF_NET,    \
      "network", "Netmask", NULL)                                                                                  \
    X(NET_GW, "net.gateway", "n_gw", ST_IP4, 0, CONFIG_PTP_STATIC_GW, 0, 0, NULL, SF_REBOOT | SF_NET, "network",  \
      "Default gateway", "Router for other subnets. Empty: only the local subnet is reachable.")                  \
    X(NET_DNS, "net.dns", "n_dns", ST_IP4, 0, CONFIG_PTP_STATIC_DNS, 0, 0, NULL, SF_REBOOT | SF_NET, "network",   \
      "DNS server", "Optional, static mode only.")                                                                \
    X(NET_HOSTNAME, "net.hostname", "n_host", ST_STR, 0, "", 0, 31, NULL, SF_REBOOT | SF_NET, "network",          \
      "Hostname", "Empty: derived from the MAC address.")                                                         \
    X(NET_MDNS, "net.mdns", "n_mdns", ST_BOOL, 1, NULL, 0, 1, NULL, SF_REBOOT, "network", "mDNS",                 \
      "Announce <hostname>.local and the web, SSH and NTP services in the local network.")                        \
    X(NET_IPV6, "net.ipv6", "n_v6", ST_ENUM, 0, NULL, 0, 2, "auto|static|off", SF_REBOOT | SF_NET, "network", "IPv6",  \
      "auto: link-local + addresses from router advertisements (SLAAC). static: net.ipv6_addr. off: IPv4 only. "  \
      "Web, SSH and NTP answer on IPv6; the PTP ports stay IPv4 / Layer 2.")                                      \
    X(NET_IPV6_ADDR, "net.ipv6_addr", "n_v6a", ST_STR, 0, "", 0, 45, NULL, SF_REBOOT | SF_NET, "network",            \
      "Static IPv6 address", "e.g. 2001:db8::10")                                                                  \
    X(NET_IPV6_PREFIX, "net.ipv6_prefix", "n_v6p", ST_INT, 64, NULL, 1, 128, NULL, SF_REBOOT | SF_NET, "network",      \
      "IPv6 prefix length", NULL)                                                                                  \
    X(NET_IPV6_GW, "net.ipv6_gateway", "n_v6g", ST_STR, 0, "", 0, 45, NULL, SF_REBOOT | SF_NET, "network",            \
      "IPv6 gateway", "Router for other prefixes (usually its fe80:: link-local address). Empty: only on-link.")  \
    X(NET_IPV6_DNS, "net.ipv6_dns", "n_v6d", ST_STR, 0, "", 0, 45, NULL, SF_REBOOT | SF_NET, "network",              \
      "IPv6 DNS server", "Optional, static mode.")                                                                \
    X(NET_ROUTES, "net.routes", "n_rt", ST_STR, 0, "", 0, 250, NULL, SF_REBOOT | SF_NET, "network", "Static routes",                 \
      "Comma-separated '<prefix> via <gateway>', IPv4 or IPv6, e.g. '10.1.0.0/16 via 10.20.111.5, "               \
      "2001:db8:1::/48 via fe80::1'. Used before the default gateway.")                                           \
    X(TIME_TZ, "time.tz", "t_tz", ST_STR, 0, "UTC0", 1, 63, NULL, 0, "time", "Time zone",                         \
      "POSIX TZ string for the display and the web page, e.g. CET-1CEST,M3.5.0,M10.5.0/3. PTP itself is always TAI.") \
    X(PTP_PRIO1, "ptp.priority1", "p_pr1", ST_INT, 128, NULL, 0, 255, NULL, 0, "ptp", "Priority 1",               \
      "BMCA priority1 of all PTP ports (lower wins).")                                                            \
    X(PTP_PRIO2, "ptp.priority2", "p_pr2", ST_INT, 128, NULL, 0, 255, NULL, 0, "ptp", "Priority 2", NULL)          \
    X(PTP_G1_EN, "ptp.g8275_1", "p_g1", ST_BOOL, SETTINGS_DEF_G1_EN, NULL, 0, 1, NULL, SF_REBOOT, "ptp",           \
      "G.8275.1 (Layer 2)", "ITU-T G.8275.1 master port (Layer-2 multicast).")                                    \
    X(PTP_G1_DOMAIN, "ptp.g8275_1_domain", "p_g1d", ST_INT, SETTINGS_DEF_G1_DOMAIN, NULL, 24, 43, NULL, SF_REBOOT, \
      "ptp", "G.8275.1 domain", NULL)                                                                              \
    X(PTP_G1_MAC, "ptp.g8275_1_mac", "p_g1m", ST_ENUM, SETTINGS_DEF_G1_MAC, NULL, 0, 1,                            \
      "non-forwardable|forwardable", SF_REBOOT, "ptp", "G.8275.1 destination MAC",                                \
      "non-forwardable: 01-80-C2-00-00-0E (boundary clocks). forwardable: 01-1B-19-00-00-00 (also crosses "       \
      "transparent clocks and ordinary switches).")                                                               \
    X(PTP_GPTP_EN, "ptp.gptp", "p_gp", ST_BOOL, 0, NULL, 0, 1, NULL, SF_REBOOT, "ptp", "gPTP / AVB (IEEE 802.1AS)",    \
      "802.1AS grandmaster port for AVB / TSN / Milan devices: Layer 2 (01-80-C2-00-00-0E), peer delay, "          \
      "domain 0. Needs 802.1AS-capable neighbours (AVB switch or a directly connected device). Uses "             \
      "ptp.priority1/2.")                                                                                          \
    X(PTP_GPTP_DMAX, "ptp.gptp_delay_max_ns", "p_gpdm", ST_INT, 800, NULL, 10, 100000, NULL, 0, "ptp",            \
      "gPTP max. link delay (ns)",                                                                                 \
      "neighborPropDelayThresh: above it the link is not used (802.1AS default 800 ns; longer for media "         \
      "converters or long fibre).")                                                                                \
    X(PTP_G2_EN, "ptp.g8275_2", "p_g2", ST_BOOL, SETTINGS_DEF_G2_EN, NULL, 0, 1, NULL, SF_REBOOT, "ptp",           \
      "G.8275.2 (UDP unicast)", "ITU-T G.8275.2 master port (UDP/IPv4, unicast negotiation).")                    \
    X(PTP_G2_DOMAIN, "ptp.g8275_2_domain", "p_g2d", ST_INT, SETTINGS_DEF_G2_DOMAIN, NULL, 44, 63, NULL, SF_REBOOT, \
      "ptp", "G.8275.2 domain", NULL)                                                                              \
    X(DISP_EN, "display.enable", "d_en", ST_BOOL, SETTINGS_DEF_DISP_EN, NULL, 0, 1, NULL, SF_REBOOT, "display",    \
      "OLED display", "128x64 I2C OLED and the screen button.")                                                   \
    X(DISP_CTRL, "display.controller", "d_ctl", ST_ENUM, SETTINGS_DEF_DISP_CTRL, NULL, 0, 2,                       \
      "sh1106|ssd1306|ssd1315", SF_REBOOT, "display", "Controller", "SH1106: 1.3\" modules, SSD1306/SSD1315: 0.96\".") \
    X(DISP_CYCLE, "display.cycle_s", "d_cyc", ST_INT, SETTINGS_DEF_DISP_CYCLE, NULL, 0, 3600, NULL, 0, "display",  \
      "Cycle screens every (s)", "0 = only with the button.")                                                     \
    X(PTP_XCHECK, "ptp.xcheck", "p_xc", ST_BOOL, 1, NULL, 0, 1, NULL, 0, "ptp", "Cross-check other grandmaster",     \
      "While another grandmaster is active (this unit passive), measure its offset to this clock.")               \
    X(HOLD_TEMPCOMP, "holdover.temp_comp", "h_tc", ST_BOOL, 1, NULL, 0, 1, NULL, 0, "ptp",                           \
      "Temperature-compensated holdover",                                                                          \
      "Correct the held frequency for the chip temperature, with a model learned while locked.")                 \
    X(CAL_CABLE, "cal.antenna_cable_ns", "c_cab", ST_INT, 0, NULL, -100000, 100000, NULL, 0, "calibration",      \
      "Antenna cable delay (ns)",                                                                                  \
      "Signal delay from the antenna to the receiver: cable (about 4-5 ns per metre of coax), splitters, "        \
      "amplifiers. Moves the clock earlier by this amount.")                                                       \
    X(CAL_PPS_IN, "cal.pps_input_ns", "c_pps", ST_INT, 0, NULL, -100000, 100000, NULL, 0, "calibration",           \
      "PPS input delay (ns)", "Delay from the receiver's PPS pin to the capture (wiring, level shifter).")        \
    X(CAL_PTP_TX, "cal.ptp_tx_ns", "c_ptx", ST_INT, 0, NULL, -10000, 10000, NULL, 0, "calibration",                \
      "PTP transmit latency (ns)", "From the MAC timestamp to the wire (PHY). Added to Sync origin timestamps.")  \
    X(CAL_PTP_RX, "cal.ptp_rx_ns", "c_prx", ST_INT, 0, NULL, -10000, 10000, NULL, 0, "calibration",                \
      "PTP receive latency (ns)", "From the wire to the MAC timestamp (PHY). Subtracted from Delay_Req receive "   \
      "timestamps.")                                                                                               \
    X(PIN_PPS_OUT, "pin.pps_out", "g_ppso", ST_GPIO, -1, NULL, 1, 0, NULL, SF_REBOOT, "pins", "PPS output",           \
      "Pulse from the PTP hardware clock (pps_out.freq), for measuring the unit with an oscilloscope or "         \
      "time interval counter. none: off.")                                                                         \
    X(PPS_OUT_FREQ, "pps_out.freq", "p_ofrq", ST_ENUM, 0, NULL, 0, 14,                                              \
      "1pps|2|4|8|16|32|64|128|256|512|1024|2048|4096|8192|16384", SF_REBOOT, "calibration", "PPS output frequency", \
      "1pps: a short pulse at each full second. Other values (Hz): square wave locked to the clock.")             \
    X(WEB_HTTPS, "web.https", "w_tls", ST_ENUM, 0, NULL, 0, 2, "on|off|only", SF_REBOOT, "system", "HTTPS",            \
      "on: web UI also on https:// (self-signed certificate, check its fingerprint). only: http:// redirects to "  \
      "https://. off: HTTP only.")                                                                                 \
    X(WEB_AUTH, "web.auth", "w_auth", ST_BOOL, 0, NULL, 0, 1, NULL, 0, "security", "Password for the whole web UI",  \
      "On: the status page, its APIs and /metrics also need the admin login (Prometheus: basic_auth). "           \
      "Off: only settings, OTA and reboot need it.")                                                               \
    X(ACL_ALLOW, "acl.allow", "a_allow", ST_STR, 0, "", 0, 250, NULL, 0, "security", "Allowed clients",              \
      "Comma-separated IPv4/IPv6 addresses or prefixes (e.g. '10.20.111.0/24, 2001:db8::/32'). If set, only "     \
      "these clients reach web, HTTPS, SSH, NTP and G.8275.2. Empty: everyone (minus acl.deny).")                 \
    X(ACL_DENY, "acl.deny", "a_deny", ST_STR, 0, "", 0, 250, NULL, 0, "security", "Denied clients",                  \
      "Comma-separated addresses or prefixes that never get an answer from these services. Checked first.")      \
    X(LOG_LEVEL, "log.level", "l_lvl", ST_ENUM, 1, NULL, 0, CONFIG_LOG_MAXIMUM_LEVEL, "none|error|warn|info|debug", \
      0, "system", "Console log level", "Messages on the serial console. error: only problems.")                \
    X(SSH_EN, "ssh.enable", "s_en", ST_BOOL, 1, NULL, 0, 1, NULL, SF_REBOOT, "system", "SSH CLI",                   \
      "Command line over SSH (port 22), same login as the web settings and OTA.")                                  \
    X(SSH_PWAUTH, "ssh.password_auth", "s_pw", ST_BOOL, 1, NULL, 0, 1, NULL, 0, "system", "SSH password login",   \
      "Off: only the authorized public keys (SSH section below) can log in. Needs at least one key.")              \
    X(GNSS_MODULE, "gnss.module", "gn_mod", ST_ENUM, 0, NULL, 0, 4, "auto|zed-f9p|lg290p|tau1201|nmea", SF_REBOOT,  \
      "gnss", "Receiver",                                                                                          \
      "auto: detected at every start (u-blox, Quectel LG290P, Allystar TAU1201, otherwise plain NMEA).")          \
    X(GNSS_BAUD, "gnss.baud", "gn_baud", ST_ENUM, 0, NULL, 0, 6, "auto|115200|230400|460800|921600|38400|9600",     \
      SF_REBOOT, "gnss", "UART speed",                                                                             \
      "Rate the receiver is switched to. auto: 921600 (u-blox, LG290P), 460800 (TAU1201).")                       \
    X(GNSS_POS, "gnss.position", "gn_pos", ST_ENUM, 0, NULL, 0, 3, "auto|survey|fixed|none", SF_REBOOT, "gnss",      \
      "Antenna position",                                                                                          \
      "auto: survey once, then use the result (gnss.fixed_ecef) as fixed position. survey: at every start. "      \
      "fixed: gnss.fixed_ecef. none: navigation mode (moving antenna).")                                           \
    X(GNSS_SVIN_S, "gnss.survey_min_s", "gn_svs", ST_INT, 1800, NULL, 60, 86400, NULL, SF_REBOOT, "gnss",          \
      "Survey minimum duration (s)", NULL)                                                                         \
    X(GNSS_SVIN_ACC, "gnss.survey_acc_cm", "gn_sva", ST_INT, 200, NULL, 0, 100000, NULL, SF_REBOOT, "gnss",        \
      "Survey accuracy limit (cm)", "The survey ends once the mean position is better than this. 0: no limit.")  \
    X(GNSS_ECEF, "gnss.fixed_ecef", "gn_ecef", ST_STR, 0, "", 0, 63, NULL, SF_REBOOT, "gnss", "Fixed position",    \
      "ECEF X,Y,Z in metres. Filled in by a finished survey when the position mode is auto; empty it to "         \
      "survey again.")                                                                                             \
    X(GNSS_ELEV, "gnss.elev_mask", "gn_elev", ST_INT, 10, NULL, 0, 60, NULL, SF_REBOOT, "gnss",                    \
      "Elevation mask (deg)", "Satellites below this elevation are not used.")                                    \
    X(GNSS_QERR, "gnss.qerr", "gn_qerr", ST_ENUM, 0, NULL, 0, 3, "auto|plus|minus|off", 0, "gnss",                 \
      "PPS sawtooth correction", "u-blox only: apply the qErr of UBX-TIM-TP to each PPS edge.")                   \
    X(GNSS_PPS_FIXONLY, "gnss.pps_fix_only", "gn_ppsf", ST_BOOL, 1, NULL, 0, 1, NULL, SF_REBOOT, "gnss",            \
      "PPS only with a fix", "LG290P only.")                                                                       \
    X(GNSS_INTEGRITY, "gnss.integrity", "gn_int", ST_ENUM, 0, NULL, 0, 2, "holdover|warn|off", 0, "gnss",            \
      "Integrity checks",                                                                                          \
      "Spoofing reported by the receiver, position far from the known one, PPS time step while locked. "          \
      "holdover: don't follow GNSS meanwhile. warn: only report.")                                                \
    X(GNSS_POS_TOL, "gnss.pos_tolerance_m", "gn_ptol", ST_INT, 200, NULL, 10, 100000, NULL, 0, "gnss",             \
      "Position tolerance (m)", "Reported position vs gnss.fixed_ecef (only checked without fixed-position mode).") \
    X(GNSS_STEP_HOLD_S, "gnss.step_hold_s", "gn_shold", ST_INT, 600, NULL, 0, 86400, NULL, 0, "gnss",               \
      "Hold over after a time step (s)",                                                                          \
      "A PPS time step while locked is only accepted after this long. 0: re-acquire at once (as before).")        \
    X(PIN_GNSS_RX, "pin.gnss_rx", "g_rx", ST_GPIO, CONFIG_PTP_GNSS_RX_GPIO, NULL, 0, 0, NULL, SF_REBOOT, "pins",    \
      "GNSS RX (module TX)", NULL)                                                                                 \
    X(PIN_GNSS_TX, "pin.gnss_tx", "g_tx", ST_GPIO, CONFIG_PTP_GNSS_TX_GPIO, NULL, 0, 0, NULL, SF_REBOOT, "pins",    \
      "GNSS TX (module RX)", NULL)                                                                                 \
    X(PIN_PPS, "pin.pps", "g_pps", ST_GPIO, 20, NULL, 0, 0, NULL, SF_REBOOT, "pins", "GNSS PPS", NULL)             \
    X(PIN_LED, "pin.status_led", "g_led", ST_GPIO, 2, NULL, 1, 0, NULL, SF_REBOOT, "pins", "Status LED", NULL)      \
    X(PIN_PPS_LED, "pin.pps_led", "g_pled", ST_GPIO, 3, NULL, 1, 0, NULL, SF_REBOOT, "pins", "PPS LED", NULL)       \
    X(PIN_BUTTON, "pin.button", "g_btn", ST_GPIO, 4, NULL, 1, 0, NULL, SF_REBOOT, "pins", "Button",                \
      "Display screens; held for 5 s at power-up: factory reset of all settings.")                                \
    X(PIN_SDA, "pin.i2c_sda", "g_sda", ST_GPIO, 7, NULL, 1, 0, NULL, SF_REBOOT, "pins", "Display I2C SDA", NULL)    \
    X(PIN_SCL, "pin.i2c_scl", "g_scl", ST_GPIO, 8, NULL, 1, 0, NULL, SF_REBOOT, "pins", "Display I2C SCL", NULL)    \
    X(AUTH_PASS, "auth.password", "a_cred", ST_SECRET, 0, "", 0, 96, NULL, 0, "security",                          \
      "Admin password", "\"password\" (user admin) or \"user:password\". Protects settings, OTA and reboot. "     \
      "Empty: keep the current one.")

typedef enum
{
#define SETTINGS_ENUM_ID(id, ...) CFG_##id,
    SETTINGS_TABLE(SETTINGS_ENUM_ID)
#undef SETTINGS_ENUM_ID
        CFG_COUNT
} cfg_id_t;

/* Kconfig-derived defaults used in the table. */
#if CONFIG_PTP_IP_STATIC
#define SETTINGS_DEF_NET_MODE 1
#else
#define SETTINGS_DEF_NET_MODE 0
#endif
#ifndef CONFIG_PTP_DHCP_FALLBACK_TIMEOUT_MS
#define CONFIG_PTP_DHCP_FALLBACK_TIMEOUT_MS 0
#endif
#ifndef CONFIG_PTP_STATIC_GW
#define CONFIG_PTP_STATIC_GW ""
#endif
#ifndef CONFIG_PTP_STATIC_DNS
#define CONFIG_PTP_STATIC_DNS ""
#endif
#if CONFIG_PTP_G8275_1_ENABLE
#define SETTINGS_DEF_G1_EN 1
#define SETTINGS_DEF_G1_DOMAIN CONFIG_PTP_G8275_1_DOMAIN
#else
#define SETTINGS_DEF_G1_EN 0
#define SETTINGS_DEF_G1_DOMAIN 24
#endif
#if CONFIG_PTP_G8275_1_MAC_FORWARDABLE
#define SETTINGS_DEF_G1_MAC 1
#else
#define SETTINGS_DEF_G1_MAC 0
#endif
#if CONFIG_PTP_G8275_2_ENABLE
#define SETTINGS_DEF_G2_EN 1
#define SETTINGS_DEF_G2_DOMAIN CONFIG_PTP_G8275_2_DOMAIN
#else
#define SETTINGS_DEF_G2_EN 0
#define SETTINGS_DEF_G2_DOMAIN 44
#endif
#if CONFIG_PTP_DISPLAY_ENABLE
#define SETTINGS_DEF_DISP_EN 1
#else
#define SETTINGS_DEF_DISP_EN 0
#endif
#if CONFIG_PTP_DISPLAY_SSD1306
#define SETTINGS_DEF_DISP_CTRL 1
#elif CONFIG_PTP_DISPLAY_SSD1315
#define SETTINGS_DEF_DISP_CTRL 2
#else
#define SETTINGS_DEF_DISP_CTRL 0
#endif
#ifdef CONFIG_PTP_DISPLAY_CYCLE_S
#define SETTINGS_DEF_DISP_CYCLE CONFIG_PTP_DISPLAY_CYCLE_S
#else
#define SETTINGS_DEF_DISP_CYCLE 5
#endif

#define SETTINGS_NET_GUARD_S 300 /* reach the unit within 5 min after a network change */

/* Active values of this boot. Integer types (bool, int, enum, gpio) in
 * g_cfg_i, string types in g_cfg_s (never NULL). */
extern volatile int32_t g_cfg_i[CFG_COUNT];
extern const char *volatile g_cfg_s[CFG_COUNT];
#define CFG_I(id) (g_cfg_i[CFG_##id])
#define CFG_S(id) ((const char *)g_cfg_s[CFG_##id])

/* NVS init + load. Call first thing in app_main. */
void settings_init(void);

/* Factory reset if the button is held during boot (blocks up to ~5 s while
 * the button is pressed, returns at once otherwise). Call after
 * settings_init(), before the button pin is used for anything else. */
void settings_boot_button_check(void);

/* Arms the network rollback timer if the last change touched the network.
 * Call once networking is up. */
void settings_net_guard_start(void);
/* Someone reached the unit: keep the new network settings. Cheap, call from
 * every HTTP handler. */
void settings_net_confirm(void);
bool settings_net_guard_active(void);

/* Called for live settings (no SF_REBOOT) after they changed. */
typedef void (*settings_live_cb_t)(cfg_id_t id);
void settings_set_live_callback(settings_live_cb_t cb);

/* ── String API (web, CLI) ───────────────────────────────────────────── */
int settings_count(void);
const char *settings_key(int idx);
int settings_find(const char *key); /* -1 if unknown */

/* Stored value as text (secrets: "" / "(set)"). */
void settings_get(int idx, char *out, size_t n);

/* Validate a set of changes against each other and the stored values, then
 * write them all, or none. keys/values are parallel arrays of text values
 * (bool: true/false/1/0, enum: option name, gpio: number or "none").
 * Returns ESP_OK, or ESP_ERR_INVALID_ARG with a message in err. */
struct sockaddr;
/* Like settings_set_batch, from a network client: refuses ACL changes that
 * would lock that client out. */
esp_err_t settings_set_batch_from(const char *const *keys, const char *const *values, int n,
                                  const struct sockaddr *client, char *err, size_t errlen);
esp_err_t settings_set_batch(const char *const *keys, const char *const *values, int n,
                             char *err, size_t errlen);
esp_err_t settings_reset(const char *key); /* NULL: all (factory reset, not the network guard) */
bool settings_reboot_required(void);

/* JSON: {"settings":[{key,group,type,label,help,value,default,options,
 * min,max,gpios,reboot,pending}],"reboot_required":..,"net_guard":..} */
size_t settings_schema_json(char *out, size_t n);
/* JSON object {"key":value,...} of everything that differs from the default
 * (secrets left out): the export format, accepted by settings_set_batch via
 * settings_parse_flat_json. */
size_t settings_export_json(char *out, size_t n);

/* Minimal flat JSON object parser ({"k":"v","n":1,"b":true}). Values are
 * returned as text. Modifies buf in place; returns the pair count or -1. */
int settings_parse_flat_json(char *buf, const char **keys, const char **vals, int max);

/* HTTP Basic credential check: b64 = the Base64 part of "Authorization:
 * Basic ...". The credential in force is the stored auth.password, else the
 * build-time one from password.txt. */
bool settings_auth_check(const char *b64);
bool settings_auth_configured(void); /* false: no credential at all */
/* Admin user name (user part of the credential in force, "admin" by
 * default); "" if no credential exists. */
void settings_auth_user(char *out, size_t n);
/* Same check for a user name and password (SSH). */
bool settings_auth_check_userpass(const char *user, size_t ulen, const char *pass, size_t plen);

/* GPIOs offered for the pin settings (header pins of the board, minus what
 * the firmware reserves). */
bool settings_gpio_allowed(int gpio);

#ifdef __cplusplus
}
#endif

#endif /* SETTINGS_H */
