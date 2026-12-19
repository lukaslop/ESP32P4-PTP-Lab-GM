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
