/* ============================================================================
 *  gnss_module.c  --  GNSS receiver detection and dispatch, see gnss_module.h
 * ============================================================================ */
#include "gnss_module.h"
#include "settings.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "driver/uart.h"

static const char *TAG = "GNSS";
#define GNSS_UART UART_NUM_1 /* = GNSS_UART_NUM in main.c */

/* ---- interface shared by the configurators ---- */
volatile bool initialization_sequence_done = false;
const char *volatile g_timing_error_step = NULL;
volatile bool g_timing_config_ok = false;

static volatile gnss_mod_t s_mod = GNSS_MOD_NONE;  /* selected module */
static volatile gnss_mod_t s_feed = GNSS_MOD_NONE; /* who gets the UART data */
static volatile uint32_t s_first_baud;             /* detected / remembered rate */
static const char *volatile s_state = "detect";
static gnss_error_cb_t s_err_cb;

static const char *const k_names[] = {"detecting", "ZED-F9P", "LG290P", "TAU1201", "NMEA"};

/* gnss.baud enum: auto|115200|230400|460800|921600|38400|9600 */
static const uint32_t k_baud_opts[] = {0, 115200, 230400, 460800, 921600, 38400, 9600};

gnss_mod_t gnss_module(void) { return s_mod; }
const char *gnss_module_name(void) { return k_names[s_mod]; }
uint32_t gnss_first_baud(void) { return s_first_baud; }

uint32_t gnss_target_baud(gnss_mod_t m)
{
    int i = CFG_I(GNSS_BAUD);
    if (i > 0 && i < (int)(sizeof(k_baud_opts) / sizeof(k_baud_opts[0])))
        return k_baud_opts[i];
    switch (m)
    {
    case GNSS_MOD_ZEDF9P:
    case GNSS_MOD_LG290P:
        return 921600;
    case GNSS_MOD_TAU1201:
        return 460800;
    default:
        return s_first_baud ? s_first_baud : 115200;
    }
}

const char *gnss_state(void)
{
    if (g_timing_error_step && s_mod != GNSS_MOD_NONE)
        return "error";
    switch (s_mod)
    {
    case GNSS_MOD_ZEDF9P:
        return ubx_state();
    case GNSS_MOD_LG290P:
        return lg290p_state();
    case GNSS_MOD_TAU1201:
        return g_timing_config_ok ? "ready" : (initialization_sequence_done ? "done" : "configure");
    default:
        return s_state;
    }
}

uint32_t gnss_baud(void)
{
    switch (s_mod)
    {
    case GNSS_MOD_ZEDF9P:
        return ubx_baud();
    case GNSS_MOD_LG290P:
        return lg290p_baud();
    case GNSS_MOD_TAU1201:
        return allystar_timing_baud();
    default:
        return s_first_baud;
    }
}

const char *gnss_version(void)
{
    switch (s_mod)
    {
    case GNSS_MOD_ZEDF9P:
        return ubx_version();
    case GNSS_MOD_LG290P:
        return lg290p_version();
    default:
        return "";
    }
}

bool gnss_feed_always(void)
{
    /* u-blox: TIM-TP / NAV data keep coming; LG290P: survey status lines.
     * Allystar is only needed during its configuration. */
    return s_feed == GNSS_MOD_ZEDF9P || s_feed == GNSS_MOD_LG290P;
}

void gnss_feed(const uint8_t *buf, size_t len)
{
    switch (s_feed)
    {
    case GNSS_MOD_ZEDF9P:
        ubx_timing_feed_data(buf, len);
        break;
    case GNSS_MOD_LG290P:
        lg290p_timing_feed_data(buf, len);
        break;
    case GNSS_MOD_TAU1201:
        allystar_timing_feed_data(buf, len);
        break;
    default:
        break;
    }
}

/* ---- position ---- */
bool gnss_parse_ecef(const char *s, double *x, double *y, double *z)
{
    char *e;
    if (!s || !*s)
        return false;
    *x = strtod(s, &e);
    if (*e != ',')
        return false;
    *y = strtod(e + 1, &e);
    if (*e != ',')
        return false;
    *z = strtod(e + 1, &e);
    if (*e != '\0')
        return false;
    /* a plausible ECEF point lies near the earth's surface */
    double r = sqrt(*x * *x + *y * *y + *z * *z);
    return r > 6300000.0 && r < 6450000.0;
}

gnss_pos_mode_t gnss_effective_position(double *x, double *y, double *z)
{
    int mode = CFG_I(GNSS_POS);
    switch (mode)
    {
    case GNSS_POS_NONE:
        return GNSS_POS_NONE;
    case GNSS_POS_SURVEY:
        return GNSS_POS_SURVEY;
    case GNSS_POS_FIXED:
        if (gnss_parse_ecef(CFG_S(GNSS_ECEF), x, y, z))
            return GNSS_POS_FIXED;
        ESP_LOGE(TAG, "gnss.position fixed, but gnss.fixed_ecef '%s' is not a valid position: surveying",
                 CFG_S(GNSS_ECEF));
        return GNSS_POS_SURVEY;
    default: /* auto: fixed once a survey result is stored */
        return gnss_parse_ecef(CFG_S(GNSS_ECEF), x, y, z) ? GNSS_POS_FIXED : GNSS_POS_SURVEY;
    }
}

void gnss_survey_result(double x, double y, double z, float acc_m)
{
    ESP_LOGW(TAG, "survey done: ECEF %.4f,%.4f,%.4f (mean accuracy %.3f m)", x, y, z, acc_m);
    if (CFG_I(GNSS_POS) != GNSS_POS_AUTO)
        return;
    char v[64], err[160];
    snprintf(v, sizeof(v), "%.4f,%.4f,%.4f", x, y, z);
    const char *k = "gnss.fixed_ecef", *val = v;
    if (settings_set_batch(&k, &val, 1, err, sizeof(err)) == ESP_OK)
        ESP_LOGW(TAG, "position stored (gnss.fixed_ecef): used as fixed position from the next start on");
    else
        ESP_LOGE(TAG, "could not store the position: %s", err);
}

int gnss_survey_seconds(void)
{
    if (s_mod == GNSS_MOD_TAU1201)
        return ALLYSTAR_SURVEY_MAX_SECONDS; /* its own survey logic */
    double x, y, z;
    return gnss_effective_position(&x, &y, &z) == GNSS_POS_SURVEY ? CFG_I(GNSS_SVIN_S) : 0;
}

/* ---- detection ---- */
static void remember(gnss_mod_t m, uint32_t baud)
{
    nvs_handle_t h;
    if (nvs_open("gnss", NVS_READWRITE, &h) != ESP_OK)
        return;
    nvs_set_u8(h, "mod", (uint8_t)m);
    nvs_set_u32(h, "baud", baud);
    nvs_commit(h);
    nvs_close(h);
}

static void recall(gnss_mod_t *m, uint32_t *baud)
{
    nvs_handle_t h;
    uint8_t v = 0;
    *m = GNSS_MOD_NONE;
    *baud = 0;
    if (nvs_open("gnss", NVS_READONLY, &h) != ESP_OK)
        return;
    if (nvs_get_u8(h, "mod", &v) == ESP_OK && v <= GNSS_MOD_NMEA)
        *m = (gnss_mod_t)v;
    nvs_get_u32(h, "baud", baud);
    nvs_close(h);
}

/* Probe one module at the current UART rate. 2 = found, 1 = only NMEA seen
 * (Allystar probe), 0 = nothing. */
static int probe(gnss_mod_t m)
{
    s_feed = m;
    int r = 0;
    switch (m)
    {
    case GNSS_MOD_ZEDF9P:
        r = ubx_probe() ? 2 : 0;
        break;
    case GNSS_MOD_LG290P:
        r = lg290p_probe() ? 2 : 0;
        break;
    case GNSS_MOD_TAU1201:
        r = allystar_probe();
        break;
    default:
        break;
    }
    s_feed = GNSS_MOD_NONE;
    return r;
}

static void start_driver(gnss_mod_t m)
{
    s_mod = m;
    s_feed = m;
    switch (m)
    {
    case GNSS_MOD_ZEDF9P:
        initialize_ubx_timing_service(s_err_cb);
        break;
    case GNSS_MOD_LG290P:
        initialize_lg290p_timing_service(s_err_cb);
        break;
    case GNSS_MOD_TAU1201:
        initialize_allystar_timing_service(s_err_cb);
        break;
    default: /* plain NMEA: nothing to configure */
        uart_set_baudrate(GNSS_UART, s_first_baud ? s_first_baud : 115200);
        s_state = "nmea";
        initialization_sequence_done = true;
        break;
    }
}

static void detect_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500)); /* receiver boot after power-up */

    int forced = CFG_I(GNSS_MODULE); /* 0 auto, else gnss_mod_t */
    gnss_mod_t last;
    uint32_t last_baud;
    recall(&last, &last_baud);
    s_first_baud = last_baud;

    if (forced != 0)
    {
        ESP_LOGI(TAG, "receiver set to %s (gnss.module)", k_names[forced]);
        start_driver((gnss_mod_t)forced);
        vTaskDelete(NULL);
        return;
    }

    static const uint32_t bauds[] = {921600, 460800, 115200, 38400, 230400, 9600};
    gnss_mod_t order[3] = {GNSS_MOD_ZEDF9P, GNSS_MOD_LG290P, GNSS_MOD_TAU1201};
    if (last == GNSS_MOD_LG290P)
    {
        order[0] = GNSS_MOD_LG290P;
        order[1] = GNSS_MOD_ZEDF9P;
    }
    else if (last == GNSS_MOD_TAU1201)
    {
        order[0] = GNSS_MOD_TAU1201;
        order[2] = GNSS_MOD_ZEDF9P;
    }

    for (int round = 0;; round++)
    {
        uint32_t nmea_baud = 0;
        for (int b = -1; b < (int)(sizeof(bauds) / sizeof(bauds[0])); b++)
        {
            uint32_t baud = b < 0 ? last_baud : bauds[b];
            if (baud == 0 || (b >= 0 && baud == last_baud))
                continue;
            uart_set_baudrate(GNSS_UART, baud);
            vTaskDelay(pdMS_TO_TICKS(150));
            for (int i = 0; i < 3; i++)
            {
                int r = probe(order[i]);
                if (r == 2)
                {
                    ESP_LOGW(TAG, "receiver: %s at %lu baud", k_names[order[i]], (unsigned long)baud);
                    s_first_baud = baud;
                    if (order[i] != last || baud != last_baud)
                        remember(order[i], baud);
                    g_timing_error_step = NULL;
                    start_driver(order[i]);
                    vTaskDelete(NULL);
                    return;
                }
                if (r == 1 && !nmea_baud)
                    nmea_baud = baud;
            }
        }
        if (nmea_baud)
        {
            ESP_LOGW(TAG, "unknown receiver sending NMEA at %lu baud: used without configuration",
                     (unsigned long)nmea_baud);
            s_first_baud = nmea_baud;
            remember(GNSS_MOD_NMEA, nmea_baud);
            start_driver(GNSS_MOD_NMEA);
            vTaskDelete(NULL);
            return;
        }
        if (round == 0)
        {
            ESP_LOGE(TAG, "no GNSS receiver found (check wiring: module TX -> GPIO%d, RX <- GPIO%d)",
                     (int)CFG_I(PIN_GNSS_RX), (int)CFG_I(PIN_GNSS_TX));
            g_timing_error_step = "NO-RECEIVER";
            s_state = "no-response";
            if (s_err_cb)
                s_err_cb("NO-RECEIVER");
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

void gnss_start(gnss_error_cb_t error_callback)
{
    s_err_cb = error_callback;
    xTaskCreate(detect_task, "gnss_detect", 4096, NULL, 3, NULL);
}

/* ── Integrity ──────────────────────────────────────────────────────────── */
static portMUX_TYPE s_int_lock = portMUX_INITIALIZER_UNLOCKED;
static gnss_integrity_t s_int = {.ant_status = -1, .ant_power = -1, .jam_ind = -1, .jam_state = -1,
                                 .spoof_state = -1, .pos_dev_m = -1, .trusted = true, .problem = ""};
static int64_t s_spoof_ms, s_rf_ms, s_pos_ms; /* when each input was last seen */

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

const char *gnss_ant_status_name(int s)
{
    static const char *const n[] = {"init", "unknown", "ok", "short", "open"};
    return (s >= 0 && s <= 4) ? n[s] : "-";
}

void gnss_integrity_rf(int ant_status, int ant_power, int jam_state, int jam_ind)
{
    portENTER_CRITICAL(&s_int_lock);
    s_int.ant_status = ant_status;
    s_int.ant_power = ant_power;
    s_int.jam_state = jam_state;
    s_int.jam_ind = jam_ind;
    s_rf_ms = now_ms();
    portEXIT_CRITICAL(&s_int_lock);
}

void gnss_integrity_spoof(int spoof_state)
{
    portENTER_CRITICAL(&s_int_lock);
    s_int.spoof_state = spoof_state;
    s_spoof_ms = now_ms();
    portEXIT_CRITICAL(&s_int_lock);
}

void gnss_integrity_position(double lat_deg, double lon_deg, double h_m, double hacc_m)
{
    double kx, ky, kz;
    /* A receiver in fixed-position time mode reports that position: no
     * information. Otherwise compare with the known position, if any. */
    double ex, ey, ez;
    if (gnss_effective_position(&ex, &ey, &ez) == GNSS_POS_FIXED || !gnss_parse_ecef(CFG_S(GNSS_ECEF), &kx, &ky, &kz))
        return;
    if (hacc_m <= 0 || hacc_m > CFG_I(GNSS_POS_TOL) / 2.0)
        return; /* too inaccurate to judge */
    /* WGS84 geodetic -> ECEF */
    const double a = 6378137.0, e2 = 6.69437999014e-3, d2r = M_PI / 180.0;
    double la = lat_deg * d2r, lo = lon_deg * d2r;
    double N = a / sqrt(1 - e2 * sin(la) * sin(la));
    double x = (N + h_m) * cos(la) * cos(lo), y = (N + h_m) * cos(la) * sin(lo), z = (N * (1 - e2) + h_m) * sin(la);
    double d = sqrt((x - kx) * (x - kx) + (y - ky) * (y - ky) + (z - kz) * (z - kz));
    portENTER_CRITICAL(&s_int_lock);
    s_int.pos_dev_m = d > 2e9 ? 2000000000 : (int32_t)d;
    s_pos_ms = now_ms();
    portEXIT_CRITICAL(&s_int_lock);
}

bool gnss_integrity_step_event(int64_t step_ns)
{
    int mode = CFG_I(GNSS_INTEGRITY); /* 0 holdover, 1 warn, 2 off */
    if (mode == 2 || CFG_I(GNSS_STEP_HOLD_S) == 0)
        return false;
    ESP_LOGE(TAG, "PPS time step of %lld ns while locked (spoofing or a receiver fault)%s", (long long)step_ns,
             mode == 0 ? ": holding over before accepting it" : "");
    if (mode != 0)
        return false;
    portENTER_CRITICAL(&s_int_lock);
    s_int.step_hold_until_ms = now_ms() + (int64_t)CFG_I(GNSS_STEP_HOLD_S) * 1000;
    portEXIT_CRITICAL(&s_int_lock);
    return true;
}

bool gnss_trusted(void)
{
    int mode = CFG_I(GNSS_INTEGRITY);
    int64_t t = now_ms();
    const char *problem = "";
    portENTER_CRITICAL(&s_int_lock);
    /* inputs older than 10 s don't count (receiver stopped sending them) */
    if (s_spoof_ms && t - s_spoof_ms > 10000)
        s_int.spoof_state = -1;
    if (s_rf_ms && t - s_rf_ms > 10000)
        s_int.ant_status = s_int.ant_power = s_int.jam_state = -1, s_int.jam_ind = -1;
    if (s_pos_ms && t - s_pos_ms > 10000)
        s_int.pos_dev_m = -1;
    if (s_int.spoof_state >= 2)
        problem = "spoofing indicated by the receiver";
    else if (s_int.pos_dev_m > CFG_I(GNSS_POS_TOL))
        problem = "reported position far from the known position";
    else if (t < s_int.step_hold_until_ms)
        problem = "PPS time step, holding over";
    else if (s_int.jam_state == 3)
        problem = "jamming (critical)"; /* reported; the receiver loses the fix by itself */
    else if (s_int.ant_status == 3 || s_int.ant_status == 4)
        problem = s_int.ant_status == 3 ? "antenna short circuit" : "antenna open circuit";
    bool distrust = mode == 0 && problem[0] && strncmp(problem, "jamming", 7) && strncmp(problem, "antenna", 7);
    const char *was = s_int.problem;
    bool changed = (was[0] != 0) != (problem[0] != 0) || (problem[0] && strcmp(was, problem));
    if (changed && problem[0])
        s_int.events++;
    s_int.problem = mode == 2 ? "" : problem;
    s_int.trusted = !distrust;
    portEXIT_CRITICAL(&s_int_lock);
    if (changed && mode != 2)
    {
        if (problem[0])
            ESP_LOGE(TAG, "GNSS integrity: %s%s", problem, distrust ? " -> not following GNSS (holdover)" : "");
        else
            ESP_LOGW(TAG, "GNSS integrity: ok again");
    }
    return !distrust;
}

void gnss_integrity_get(gnss_integrity_t *out)
{
    portENTER_CRITICAL(&s_int_lock);
    *out = s_int;
    portEXIT_CRITICAL(&s_int_lock);
}
