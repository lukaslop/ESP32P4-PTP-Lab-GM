/**
 * @file lg290p_timing.c
 *
 * Quectel LG290P configurator. See lg290p_timing.h for the sequence and the
 * protocol reference. Command syntax below is taken from the LG290P (03) &
 * LGx80P (03) GNSS Protocol Specification V1.1:
 *   PQTMCFGRCVRMODE  2.3.25   PQTMCFGSVIN     2.3.22   PQTMSVINSTATUS 2.3.23
 *   PQTMCFGPPS       2.3.11   PQTMCFGMSGRATE  2.3.15   PQTMCFGPROT    2.3.12
 *   PQTMCFGUART      2.3.10   PQTMCFGELETHD   2.3.52   PQTMSAVEPAR    2.3.7
 *   PQTMSRR          2.3.5    PQTMVERNO       2.3.9    PQTMVER        2.3.1
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "lg290p_timing.h"
#include "gnss_module.h"
#include "settings.h"

static const char *TAG = "LG290P";

#define LG_UART UART_NUM_1 /* = GNSS_UART_NUM in main.c */
#define RESP_TIMEOUT_MS 500
#define RESP_TRIES 3

/* ---- configuration (settings gnss.*), decided when the task starts ---- */
static int s_rcvr_mode = 2;     /* 1 rover, 2 base station (survey / fixed) */
static int s_svin_mode = 1;     /* 0 off, 1 survey-in, 2 fixed */
static int s_pps_mode = 2;      /* 1 PPS always, 2 only with a 2D/3D fix */
static double s_fx, s_fy, s_fz; /* fixed position, metres ECEF */
#define WANT_RCVR_MODE s_rcvr_mode
#define WANT_SVIN_MODE s_svin_mode
#define WANT_PPS_MODE s_pps_mode

/* initialization_sequence_done, g_timing_error_step, g_timing_config_ok:
 * gnss_module.c */

/* ---- module state ---- */
static lg290p_timing_error_cb_t s_err_cb = NULL;
static TaskHandle_t s_task = NULL;
static SemaphoreHandle_t s_resp_sem = NULL;
static SemaphoreHandle_t s_cmd_mtx = NULL; /* one command/response exchange at a time */

/* Ring of the most recent valid sentences (diagnostics: /api/gnss/raw) */
#define RAW_RING_N 48
#define RAW_LINE_MAX 120
static char s_raw[RAW_RING_N][RAW_LINE_MAX];
static uint16_t s_raw_head = 0, s_raw_count = 0; /* s_lock */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_wait_prefix[24]; /* response we are waiting for, "" = none (s_lock) */
static char s_resp[200];       /* matched response line (s_lock) */
static volatile uint32_t s_valid_lines = 0; /* NMEA lines with a valid checksum */
static volatile uint32_t s_banner_seen = 0; /* $PQTMVER startup banners */
static const char *volatile s_state = "detect";
static char s_version[48] = "";
static volatile uint32_t s_baud = 0;
static lg290p_survey_t s_survey = {.valid = -1, .age_ms = -1};
static int64_t s_survey_ms = 0;

/* line assembler, gnss_task context only */
static char s_line[200];
static size_t s_line_len = 0;
static bool s_in_line = false;

/* ======================================================================== */

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

static bool checksum_ok(const char *l)
{
    const char *star = strrchr(l, '*');
    if (star == NULL || star[1] == 0 || star[2] == 0)
        return false;
    uint8_t x = 0;
    for (const char *p = l + 1; p < star; p++)
        x ^= (uint8_t)*p;
    int h = hexval(star[1]), lo = hexval(star[2]);
    return h >= 0 && lo >= 0 && x == (uint8_t)((h << 4) | lo);
}

/* Split a sentence (checksum stripped) at ',' keeping empty fields. */
static int split_fields(char *s, char **f, int max)
{
    int n = 0;
    char *star = strchr(s, '*');
    if (star)
        *star = 0;
    while (n < max)
    {
        f[n++] = s;
        char *c = strchr(s, ',');
        if (c == NULL)
            break;
        *c = 0;
        s = c + 1;
    }
    return n;
}

/* $PQTMSVINSTATUS,<MsgVer>,<TOW>,<Valid>,<Res0>,<Res1>,<Obs>,<CfgDur>,
 *                 <MeanX>,<MeanY>,<MeanZ>,<MeanAcc>*hh */
static void parse_svin_status(const char *l)
{
    char buf[200];
    strncpy(buf, l, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    char *f[16];
    if (split_fields(buf, f, 16) < 12)
        return;
    lg290p_survey_t s = {
        .valid = atoi(f[3]),
        .obs = (uint32_t)strtoul(f[6], NULL, 10),
        .cfg_dur = (uint32_t)strtoul(f[7], NULL, 10),
        .x = strtod(f[8], NULL),
        .y = strtod(f[9], NULL),
        .z = strtod(f[10], NULL),
        .mean_acc_m = (float)strtod(f[11], NULL),
    };
    portENTER_CRITICAL(&s_lock);
    s_survey = s;
    s_survey_ms = esp_timer_get_time() / 1000;
    portEXIT_CRITICAL(&s_lock);
}

static void handle_line(const char *l)
{
    if (!checksum_ok(l))
        return;
    /* An echo of our own query (e.g. "$PQTMVERNO*58", seen with some wiring
     * or a module that is not powered yet) must not count as "module talks
     * at this baud rate": PQTM replies always carry fields. */
    if (!(strncmp(l, "$PQTM", 5) == 0 && strchr(l, ',') == NULL))
        s_valid_lines++;
    portENTER_CRITICAL(&s_lock);
    strncpy(s_raw[s_raw_head], l, RAW_LINE_MAX - 1);
    s_raw[s_raw_head][RAW_LINE_MAX - 1] = 0;
    s_raw_head = (s_raw_head + 1) % RAW_RING_N;
    if (s_raw_count < RAW_RING_N)
        s_raw_count++;
    portEXIT_CRITICAL(&s_lock);
    if (strncmp(l, "$PQTM", 5) != 0)
        return;
    if (strncmp(l, "$PQTMSVINSTATUS,", 16) == 0)
    {
        parse_svin_status(l);
        return;
    }
    if (strncmp(l, "$PQTMVER,", 9) == 0) /* sent first after every startup */
        s_banner_seen++;

    bool match = false;
    portENTER_CRITICAL(&s_lock);
    size_t pl = strlen(s_wait_prefix);
    if (pl && strncmp(l, s_wait_prefix, pl) == 0)
    {
        strncpy(s_resp, l, sizeof(s_resp) - 1);
        s_resp[sizeof(s_resp) - 1] = 0;
        s_wait_prefix[0] = 0;
        match = true;
    }
    portEXIT_CRITICAL(&s_lock);
    if (match)
        xSemaphoreGive(s_resp_sem);
}

void lg290p_timing_feed_data(const uint8_t *buffer, size_t length)
{
    for (size_t i = 0; i < length; i++)
    {
        char c = (char)buffer[i];
        if (c == '$')
        {
            s_in_line = true;
            s_line_len = 0;
        }
        if (!s_in_line)
            continue;
        if (c == '\r' || c == '\n')
        {
            s_line[s_line_len] = 0;
            handle_line(s_line);
            s_in_line = false;
        }
        else if (s_line_len < sizeof(s_line) - 1)
            s_line[s_line_len++] = c;
        else
            s_in_line = false; /* overlong: binary garbage (e.g. RTCM) */
    }
}

/* ======================================================================== */

static void send_body(const char *body)
{
    uint8_t x = 0;
    for (const char *p = body; *p; p++)
        x ^= (uint8_t)*p;
    char out[200];
    int n = snprintf(out, sizeof(out), "$%s*%02X\r\n", body, x);
    if (n > 0 && n < (int)sizeof(out))
        uart_write_bytes(LG_UART, out, n);
    ESP_LOGD(TAG, "> $%s*%02X", body, x);
}

/* Send a command and wait for the matching "$<CMD>," response.
 * Returns 1 = OK (or a data response such as PQTMVERNO), 0 = ERROR,
 * -1 = no response. The response line is copied to resp. */
static int transact(const char *body, char *resp, size_t rlen, uint32_t timeout_ms, int tries)
{
    char prefix[24];
    size_t k = 0;
    prefix[k++] = '$';
    for (const char *p = body; *p && *p != ',' && k < sizeof(prefix) - 2; p++)
        prefix[k++] = *p;
    prefix[k++] = ',';
    prefix[k] = 0;

    int result = -1;
    xSemaphoreTake(s_cmd_mtx, portMAX_DELAY);
    for (int t = 0; t < tries; t++)
    {
        xSemaphoreTake(s_resp_sem, 0); /* drop a stale give */
        portENTER_CRITICAL(&s_lock);
        strcpy(s_wait_prefix, prefix);
        portEXIT_CRITICAL(&s_lock);
        send_body(body);
        if (xSemaphoreTake(s_resp_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE)
        {
            portENTER_CRITICAL(&s_lock);
            strncpy(resp, s_resp, rlen - 1);
            resp[rlen - 1] = 0;
            portEXIT_CRITICAL(&s_lock);
            const char *after = resp + strlen(prefix);
            if (strncmp(after, "ERROR", 5) == 0)
            {
                ESP_LOGW(TAG, "%s -> %s", body, resp);
                result = 0;
            }
            else
                result = 1;
            break;
        }
        portENTER_CRITICAL(&s_lock);
        s_wait_prefix[0] = 0;
        portEXIT_CRITICAL(&s_lock);
    }
    xSemaphoreGive(s_cmd_mtx);
    return result;
}

/* Values of a Get response: "$CMD,OK,<values>*hh" -> "<values>" */
static bool resp_values(const char *resp, char *out, size_t n)
{
    const char *ok = strstr(resp, ",OK,");
    if (ok == NULL)
        return false;
    ok += 4;
    const char *star = strchr(ok, '*');
    size_t len = star ? (size_t)(star - ok) : strlen(ok);
    if (len >= n)
        len = n - 1;
    memcpy(out, ok, len);
    out[len] = 0;
    return true;
}

static void fail(const char *step)
{
    g_timing_error_step = step;
    s_state = "error";
    ESP_LOGE(TAG, "configuration step %s failed", step);
    if (s_err_cb)
        s_err_cb(step);
}

/* Read <get>; if its values differ from <want>, send <set>.
 * required=false: a failure is only logged (optional message types). */
static bool ensure(const char *step, const char *get, const char *want, const char *set,
                   bool required, bool *changed)
{
    char resp[200], vals[160] = "?";
    int r = transact(get, resp, sizeof(resp), RESP_TIMEOUT_MS, RESP_TRIES);
    if (r == 1 && resp_values(resp, vals, sizeof(vals)) && strcmp(vals, want) == 0)
        return true;
    ESP_LOGI(TAG, "%s: is '%s', want '%s'", step, vals, want);
    r = transact(set, resp, sizeof(resp), RESP_TIMEOUT_MS, RESP_TRIES);
    if (r != 1)
    {
        if (required)
        {
            fail(step);
            return false;
        }
        ESP_LOGW(TAG, "%s: not supported by this firmware, skipped", step);
        return true;
    }
    *changed = true;
    return true;
}

/* ======================================================================== */

bool lg290p_probe(void)
{
    if (s_resp_sem == NULL)
        s_resp_sem = xSemaphoreCreateBinary();
    if (s_cmd_mtx == NULL)
        s_cmd_mtx = xSemaphoreCreateMutex();
    char resp[200];
    return s_resp_sem && s_cmd_mtx && transact("PQTMVERNO", resp, sizeof(resp), 400, 2) == 1;
}

static bool detect_baud(void)
{
    const uint32_t cand[] = {gnss_first_baud(), gnss_target_baud(GNSS_MOD_LG290P), 460800, 115200, 921600,
                             230400, 38400, 9600};
    char resp[200];
    for (size_t i = 0; i < sizeof(cand) / sizeof(cand[0]); i++)
    {
        bool dup = cand[i] == 0;
        for (size_t j = 0; j < i; j++)
            dup |= cand[j] == cand[i];
        if (dup)
            continue;
        uart_set_baudrate(LG_UART, cand[i]);
        vTaskDelay(pdMS_TO_TICKS(150));
        uint32_t v0 = s_valid_lines;
        if (transact("PQTMVERNO", resp, sizeof(resp), 400, 2) == 1)
        {
            /* $PQTMVERNO,<VerStr>,<BuildDate>,<BuildTime>*hh */
            char buf[200], *f[6];
            strcpy(buf, resp);
            if (split_fields(buf, f, 6) >= 2)
            {
                strncpy(s_version, f[1], sizeof(s_version) - 1);
                s_version[sizeof(s_version) - 1] = 0;
            }
            s_baud = cand[i];
            return true;
        }
        if (s_valid_lines - v0 >= 2)
        {
            ESP_LOGW(TAG, "valid NMEA at %lu baud but no answer to PQTMVERNO - not an LG290P?",
                     (unsigned long)cand[i]);
            s_baud = cand[i];
            return true;
        }
    }
    return false;
}

/* Move the module (and our UART) to the gnss.baud rate if it runs at a
 * different rate. Falls back to the old rate if the module does not answer
 * at the new one, so a failed switch can never strand the link. The new
 * rate is saved to NVM so the module starts with it next time. */
static void switch_baud(void)
{
    const uint32_t want = gnss_target_baud(GNSS_MOD_LG290P), old = s_baud;
    if (old == want || old == 0)
        return;
    char set[48], resp[200];
    snprintf(set, sizeof(set), "PQTMCFGUART,W,%lu", (unsigned long)want);
    ESP_LOGI(TAG, "switching UART %lu -> %lu baud", (unsigned long)old, (unsigned long)want);
    /* The OK may arrive at the old rate or not at all once the module has
     * switched; either way the probe below decides. */
    transact(set, resp, sizeof(resp), 300, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
    uart_set_baudrate(LG_UART, want);
    vTaskDelay(pdMS_TO_TICKS(200));
    for (int i = 0; i < 5; i++)
        if (transact("PQTMVERNO", resp, sizeof(resp), 400, 1) == 1)
        {
            s_baud = want;
            if (transact("PQTMSAVEPAR", resp, sizeof(resp), 1000, RESP_TRIES) == 1)
                ESP_LOGI(TAG, "now at %lu baud (saved)", (unsigned long)want);
            else
                ESP_LOGW(TAG, "now at %lu baud, but saving failed (reverts at power-up)",
                         (unsigned long)want);
            return;
        }
    ESP_LOGW(TAG, "no answer at %lu baud, staying at %lu", (unsigned long)want, (unsigned long)old);
    uart_set_baudrate(LG_UART, old);
    vTaskDelay(pdMS_TO_TICKS(200));
    if (transact("PQTMVERNO", resp, sizeof(resp), 400, 3) != 1 && !detect_baud())
        ESP_LOGE(TAG, "module lost after baud switch attempt");
}

/* Save to NVM, reset, and wait until the module answers again. */
static bool save_and_reset(void)
{
    char resp[200];
    if (transact("PQTMSAVEPAR", resp, sizeof(resp), 1000, RESP_TRIES) != 1)
    {
        fail("SAVEPAR");
        return false;
    }
    s_state = "reset";
    uint32_t b0 = s_banner_seen;
    send_body("PQTMSRR");
    for (int i = 0; i < 100 && s_banner_seen == b0; i++)
        vTaskDelay(pdMS_TO_TICKS(100));
    vTaskDelay(pdMS_TO_TICKS(500));
    for (int i = 0; i < 20; i++)
        if (transact("PQTMVERNO", resp, sizeof(resp), 500, 1) == 1)
        {
            ESP_LOGI(TAG, "module back after reset");
            return true;
        }
    fail("RESET");
    return false;
}

static bool configure(bool *changed)
{
    char want[96], set[128], resp[200], vals[160];

    /* Elevation mask: compare numerically, the module formats it itself. */
    {
        double want_el = CFG_I(GNSS_ELEV);
        double have = NAN;
        if (transact("PQTMCFGELETHD,R", resp, sizeof(resp), RESP_TIMEOUT_MS, RESP_TRIES) == 1 &&
            resp_values(resp, vals, sizeof(vals)))
            have = strtod(vals, NULL);
        if (isnan(have) || fabs(have - want_el) > 0.05)
        {
            ESP_LOGI(TAG, "ELETHD: is %.1f, want %.1f", have, want_el);
            snprintf(set, sizeof(set), "PQTMCFGELETHD,W,%.1f", want_el);
            if (transact(set, resp, sizeof(resp), RESP_TIMEOUT_MS, RESP_TRIES) != 1)
                ESP_LOGW(TAG, "ELETHD: could not be set, continuing");
            else
                *changed = true;
        }
    }

    /* PPS1: enabled, 100 ms, mode, active high (rising edge), reserved 0 */
    snprintf(want, sizeof(want), "1,1,100,%d,1,0", WANT_PPS_MODE);
    snprintf(set, sizeof(set), "PQTMCFGPPS,W,1,1,100,%d,1,0", WANT_PPS_MODE);
    if (!ensure("PPS", "PQTMCFGPPS,R,1", want, set, true, changed))
        return false;

    /* Survey-in / fixed position. Compared numerically; newer firmware
     * appends a <Distance> field. */
    {
        int have_mode = -1, have_cnt = -1;
        double have_acc = NAN, hx = NAN, hy = NAN, hz = NAN;
        if (transact("PQTMCFGSVIN,R", resp, sizeof(resp), RESP_TIMEOUT_MS, RESP_TRIES) == 1 &&
            resp_values(resp, vals, sizeof(vals)))
        {
            char *f[10];
            int n = split_fields(vals, f, 10);
            if (n >= 6)
            {
                have_mode = atoi(f[0]);
                have_cnt = atoi(f[1]);
                have_acc = strtod(f[2], NULL);
                hx = strtod(f[3], NULL);
                hy = strtod(f[4], NULL);
                hz = strtod(f[5], NULL);
            }
        }
        bool ok;
        if (WANT_SVIN_MODE == 1)
        {
            double want_acc = CFG_I(GNSS_SVIN_ACC) / 100.0;
            int want_cnt = CFG_I(GNSS_SVIN_S);
            ok = have_mode == 1 && have_cnt == want_cnt && fabs(have_acc - want_acc) < 0.005;
            snprintf(set, sizeof(set), "PQTMCFGSVIN,W,1,%d,%.2f,0,0,0", want_cnt, want_acc);
        }
        else if (WANT_SVIN_MODE == 2)
        {
            double x = s_fx, y = s_fy, z = s_fz;
            ok = have_mode == 2 && fabs(hx - x) < 0.001 && fabs(hy - y) < 0.001 && fabs(hz - z) < 0.001;
            snprintf(set, sizeof(set), "PQTMCFGSVIN,W,2,0,0,%.4f,%.4f,%.4f", x, y, z);
        }
        else
        {
            ok = have_mode == 0;
            snprintf(set, sizeof(set), "PQTMCFGSVIN,W,0,0,0,0,0,0");
        }
        (void)hx; (void)hy; (void)hz; (void)have_cnt; (void)have_acc;
        if (!ok)
        {
            ESP_LOGI(TAG, "SVIN: is '%s', writing %s", have_mode < 0 ? "?" : vals, set);
            if (transact(set, resp, sizeof(resp), RESP_TIMEOUT_MS, RESP_TRIES) != 1)
            {
                if (WANT_SVIN_MODE != 0)
                {
                    fail("SVIN");
                    return false;
                }
                ESP_LOGW(TAG, "SVIN: could not disable (rover mode), continuing");
            }
            else
                *changed = true;
        }
    }

    /* NMEA sentences on this UART. RMC/GGA/GSV/GSA are what main.c uses;
     * ZDA is used when present. The rest only costs UART bandwidth. */
    static const struct
    {
        const char *name;
        int rate;
        bool required;
    } msgs[] = {
        {"RMC", 1, true}, {"GGA", 1, true}, {"GSV", 1, true}, {"GSA", 1, true},
        {"ZDA", 1, false}, {"VTG", 0, false}, {"GLL", 0, false}, {"GST", 0, false},
        {"GNS", 0, false}, {"GBS", 0, false},
    };
    for (size_t i = 0; i < sizeof(msgs) / sizeof(msgs[0]); i++)
    {
        char get[64];
        snprintf(get, sizeof(get), "PQTMCFGMSGRATE,R,%s", msgs[i].name);
        snprintf(want, sizeof(want), "%s,%d", msgs[i].name, msgs[i].rate);
        snprintf(set, sizeof(set), "PQTMCFGMSGRATE,W,%s,%d", msgs[i].name, msgs[i].rate);
        if (!ensure(msgs[i].name, get, want, set, msgs[i].required, changed))
            return false;
    }
    snprintf(want, sizeof(want), "PQTMSVINSTATUS,%d,1", WANT_SVIN_MODE == 1 ? 1 : 0);
    snprintf(set, sizeof(set), "PQTMCFGMSGRATE,W,PQTMSVINSTATUS,%d,1", WANT_SVIN_MODE == 1 ? 1 : 0);
    if (!ensure("SVINSTATUS", "PQTMCFGMSGRATE,R,PQTMSVINSTATUS,1", want, set, WANT_SVIN_MODE == 1, changed))
        return false;

    /* RTCM off on this UART (base mode turns RTCM3 MSM4 + 1005 on, binary
     * frames we don't need). Needs the UART index: read the current UART. */
    if (transact("PQTMCFGUART,R", resp, sizeof(resp), RESP_TIMEOUT_MS, RESP_TRIES) == 1 &&
        resp_values(resp, vals, sizeof(vals)))
    {
        int idx = atoi(vals); /* <Index>,<BaudRate>,... */
        if (idx >= 1 && idx <= 3)
        {
            char get[64];
            snprintf(get, sizeof(get), "PQTMCFGPROT,R,1,%d", idx);
            snprintf(want, sizeof(want), "1,%d,00000005,00000001", idx);
            snprintf(set, sizeof(set), "PQTMCFGPROT,W,1,%d,00000005,00000001", idx);
            if (!ensure("PROT", get, want, set, false, changed))
                return false;
        }
    }
    else
        ESP_LOGW(TAG, "could not read UART index, RTCM output left as is");
    return true;
}

static void lg290p_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500)); /* module boot after power-up */

    s_state = "detect";
    for (int round = 0; !detect_baud(); round++)
    {
        if (round == 0)
        {
            g_timing_error_step = "NO-RESPONSE";
            s_state = "no-response";
            ESP_LOGW(TAG, "no answer at any baud rate - check wiring (module TX -> GPIO32, RX <- GPIO33)");
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    g_timing_error_step = NULL;
    ESP_LOGI(TAG, "found at %lu baud, firmware %s", (unsigned long)s_baud,
             s_version[0] ? s_version : "?");
    switch_baud();

    s_state = "configure";
    switch (gnss_effective_position(&s_fx, &s_fy, &s_fz))
    {
    case GNSS_POS_FIXED:
        s_rcvr_mode = 2;
        s_svin_mode = 2;
        break;
    case GNSS_POS_NONE:
        s_rcvr_mode = 1;
        s_svin_mode = 0;
        break;
    default:
        s_rcvr_mode = 2;
        s_svin_mode = 1;
        break;
    }
    s_pps_mode = CFG_I(GNSS_PPS_FIXONLY) ? 2 : 1;
    bool changed = false;
    char want[8], set[40];
    snprintf(want, sizeof(want), "%d", WANT_RCVR_MODE);
    snprintf(set, sizeof(set), "PQTMCFGRCVRMODE,W,%d", WANT_RCVR_MODE);
    if (!ensure("RCVRMODE", "PQTMCFGRCVRMODE,R", want, set, true, &changed))
        goto out;
    if (changed)
    {
        ESP_LOGI(TAG, "receiver mode changed to %s, saving and resetting",
                 WANT_RCVR_MODE == 2 ? "base station" : "rover");
        if (!save_and_reset())
            goto out;
    }

    for (int pass = 0; pass < 2; pass++)
    {
        s_state = "configure";
        changed = false;
        if (!configure(&changed))
            goto out;
        if (!changed)
            break;
        if (pass == 1)
        {
            ESP_LOGW(TAG, "settings still differ after save + reset; continuing anyway");
            break;
        }
        ESP_LOGI(TAG, "configuration changed, saving and resetting");
        if (!save_and_reset())
            goto out;
    }

    if (WANT_SVIN_MODE == 1)
    {
    s_state = "survey";
    ESP_LOGI(TAG, "survey-in: at least %d observations%s", (int)CFG_I(GNSS_SVIN_S),
             CFG_I(GNSS_SVIN_ACC) ? " and the accuracy limit" : "");
    int64_t last_log = 0;
    while (1)
    {
        lg290p_survey_t s;
        lg290p_get_survey(&s);
        if (s.valid == 2)
        {
            ESP_LOGI(TAG, "survey-in complete: %lu obs, mean accuracy %.3f m, ECEF %.4f,%.4f,%.4f",
                     (unsigned long)s.obs, s.mean_acc_m, s.x, s.y, s.z);
            gnss_survey_result(s.x, s.y, s.z, s.mean_acc_m);
            break;
        }
        int64_t now = esp_timer_get_time() / 1000;
        if (now - last_log > 60000)
        {
            last_log = now;
            if (s.valid < 0 || s.age_ms > 10000)
                ESP_LOGW(TAG, "survey-in: no PQTMSVINSTATUS from the module yet");
            else
                ESP_LOGI(TAG, "survey-in: %lu/%lu obs, mean accuracy %.3f m",
                         (unsigned long)s.obs, (unsigned long)s.cfg_dur, s.mean_acc_m);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    }
    s_state = "ready";
    g_timing_config_ok = true;
    ESP_LOGI(TAG, "configuration complete");

out:
    initialization_sequence_done = true;
    s_task = NULL;
    vTaskDelete(NULL);
}

/* ======================================================================== */

void initialize_lg290p_timing_service(lg290p_timing_error_cb_t error_callback)
{
    if (s_task != NULL || initialization_sequence_done)
        return;
    s_err_cb = error_callback;
    if (s_resp_sem == NULL)
        s_resp_sem = xSemaphoreCreateBinary();
    if (s_cmd_mtx == NULL)
        s_cmd_mtx = xSemaphoreCreateMutex();
    if (s_resp_sem == NULL || s_cmd_mtx == NULL)
    {
        fail("ALLOC");
        initialization_sequence_done = true;
        return;
    }
    xTaskCreate(lg290p_task, "lg290p_cfg", 4096, NULL, 3, &s_task);
}

const char *lg290p_state(void) { return s_state; }
const char *lg290p_version(void) { return s_version; }
uint32_t lg290p_baud(void) { return s_baud; }

void lg290p_get_survey(lg290p_survey_t *out)
{
    portENTER_CRITICAL(&s_lock);
    *out = s_survey;
    int64_t t = s_survey_ms;
    portEXIT_CRITICAL(&s_lock);
    out->age_ms = t ? esp_timer_get_time() / 1000 - t : -1;
}

int lg290p_command(const char *body, char *resp, size_t rlen)
{
    if (s_cmd_mtx == NULL || body == NULL || strncmp(body, "PQTM", 4) != 0 || strlen(body) > 150)
        return -2;
    for (const char *p = body; *p; p++)
        if (*p < 0x20 || *p > 0x7E || *p == '$' || *p == '*')
            return -2;
    ESP_LOGI(TAG, "diagnostic command: %s", body);
    return transact(body, resp, rlen, 1000, 1);
}

size_t lg290p_raw_lines(char *out, size_t n)
{
    size_t off = 0;
    portENTER_CRITICAL(&s_lock);
    for (uint16_t i = 0; i < s_raw_count; i++)
    {
        const char *l = s_raw[(s_raw_head + RAW_RING_N - s_raw_count + i) % RAW_RING_N];
        size_t len = strlen(l);
        if (off + len + 2 > n)
            break;
        memcpy(out + off, l, len);
        off += len;
        out[off++] = '\n';
    }
    portEXIT_CRITICAL(&s_lock);
    if (off < n)
        out[off] = 0;
    return off;
}
