/**
 * @file ubx_timing.c
 *
 * u-blox ZED-F9P configurator. See ubx_timing.h. References are to the
 * u-blox F9 HPG 1.32 Interface Description (UBX-22008968):
 *   UBX frame / checksum 3.2, ACK-ACK/NAK 3.9, CFG-VALGET 3.10.25,
 *   CFG-VALSET 3.10.26, MON-VER 3.14, NAV-SVIN 3.15, TIM-TP 3.19.2,
 *   configuration keys chapter 6.9.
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

#include "ubx_timing.h"
#include "gnss_module.h"
#include "settings.h"

static const char *TAG = "UBX";

#define UBX_UART UART_NUM_1 /* = GNSS_UART_NUM in main.c */

/* ---- configuration keys (HPG 1.32, chapter 6.9) ---- */
#define K_UART1_BAUDRATE 0x40520001u
#define K_UART1INPROT_UBX 0x10730001u
#define K_UART1INPROT_NMEA 0x10730002u
#define K_UART1OUTPROT_UBX 0x10740001u
#define K_UART1OUTPROT_NMEA 0x10740002u
#define K_UART1OUTPROT_RTCM3X 0x10740004u
#define K_TMODE_MODE 0x20030001u     /* 0 disabled, 1 survey-in, 2 fixed */
#define K_TMODE_POS_TYPE 0x20030002u /* 0 ECEF */
#define K_TMODE_ECEF_X 0x40030003u   /* I4 cm */
#define K_TMODE_ECEF_Y 0x40030004u
#define K_TMODE_ECEF_Z 0x40030005u
#define K_TMODE_ECEF_X_HP 0x20030006u /* I1 0.1 mm */
#define K_TMODE_ECEF_Y_HP 0x20030007u
#define K_TMODE_ECEF_Z_HP 0x20030008u
#define K_TMODE_SVIN_MIN_DUR 0x40030010u   /* U4 s */
#define K_TMODE_SVIN_ACC_LIMIT 0x40030011u /* U4 0.1 mm */
#define K_NAVSPG_DYNMODEL 0x20110021u      /* 2 = stationary */
#define K_NAVSPG_INFIL_MINELEV 0x201100a4u /* I1 deg */
#define K_TP_PULSE_DEF 0x20050023u         /* 0 period, 1 frequency */
#define K_TP_PULSE_LENGTH_DEF 0x20050030u  /* 0 ratio, 1 length */
#define K_TP_PERIOD_TP1 0x40050002u        /* U4 us */
#define K_TP_PERIOD_LOCK_TP1 0x40050003u
#define K_TP_LEN_TP1 0x40050004u /* U4 us */
#define K_TP_LEN_LOCK_TP1 0x40050005u
#define K_TP_TP1_ENA 0x10050007u
#define K_TP_SYNC_GNSS_TP1 0x10050008u
#define K_TP_USE_LOCKED_TP1 0x10050009u
#define K_TP_ALIGN_TO_TOW_TP1 0x1005000au
#define K_TP_POL_TP1 0x1005000bu      /* 1 = rising edge at top of second */
#define K_TP_TIMEGRID_TP1 0x2005000cu /* 1 = GPS */
#define K_MSG_NMEA_GGA 0x209100bbu
#define K_MSG_NMEA_RMC 0x209100acu
#define K_MSG_NMEA_GSV 0x209100c5u
#define K_MSG_NMEA_GSA 0x209100c0u
#define K_MSG_NMEA_ZDA 0x209100d9u
#define K_MSG_NMEA_GLL 0x209100cau
#define K_MSG_NMEA_VTG 0x209100b1u
#define K_MSG_NMEA_GST 0x209100d4u
#define K_MSG_NMEA_GNS 0x209100b6u
#define K_MSG_NMEA_GBS 0x209100deu
#define K_MSG_NMEA_VLW 0x209100e8u
#define K_MSG_UBX_TIM_TP 0x2091017eu
#define K_MSG_UBX_NAV_SVIN 0x20910089u
#define K_MSG_UBX_NAV_PVT 0x20910007u
#define K_MSG_UBX_NAV_SAT 0x20910016u
#define K_MSG_UBX_NAV_DOP 0x20910039u
#define K_MSG_UBX_NAV_TIMEGPS 0x20910048u
#define K_MSG_UBX_NAV_STATUS 0x2091001bu /* flags2: spoofing detection state */
#define K_MSG_UBX_MON_RF 0x2091035au     /* antenna status, jamming indicator */
#define K_ITFM_ENABLE 0x1041000du        /* interference (jamming) detection on */

/* Time mode from the setting gnss.position (gnss_effective_position):
 * 0 off, 1 survey-in, 2 fixed. Decided once per configuration run. */
static int s_tmode = 1;
static double s_fx, s_fy, s_fz; /* fixed position, metres ECEF */

/* initialization_sequence_done, g_timing_error_step, g_timing_config_ok:
 * gnss_module.c */

/* ---- state ---- */
static ubx_timing_error_cb_t s_err_cb;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_resp_sem;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static const char *volatile s_state = "detect";
static char s_version[24] = "";
static volatile uint32_t s_baud = 0;

/* pending request (s_lock): wait for (cls,id) or an ACK/NAK for (cls,id) */
static volatile bool s_wait = false;
static uint8_t s_wait_cls, s_wait_id;
static bool s_wait_ack; /* true: ACK/NAK expected, false: response frame */
static int s_resp_kind; /* 1 ACK / response, 0 NAK */
static uint8_t s_resp[320];
static uint16_t s_resp_len;

static ubx_survey_t s_survey = {.valid = -1, .age_ms = -1};
static volatile ubx_nav_cb_t s_nav_cb = NULL;
static int64_t s_survey_ms = 0;

typedef struct
{
    uint32_t tow_ms;
    int32_t qerr_ps;
    bool valid;
    int64_t rx_ms;
} tp_entry_t;
static tp_entry_t s_tp[4];
static int s_tp_idx = 0;
static volatile uint32_t s_tp_rx = 0, s_tp_last_tow = 0;
static volatile uint8_t s_tp_last_flags = 0;
static volatile int32_t s_tp_last_qerr = 0; /* raw, even if flagged invalid */

/* ======================================================================== */

static void ubx_checksum(const uint8_t *p, size_t n, uint8_t *a, uint8_t *b)
{
    uint8_t ca = 0, cb = 0;
    for (size_t i = 0; i < n; i++)
    {
        ca = (uint8_t)(ca + p[i]);
        cb = (uint8_t)(cb + ca);
    }
    *a = ca;
    *b = cb;
}

static void ubx_send(uint8_t cls, uint8_t id, const uint8_t *payload, uint16_t len)
{
    uint8_t buf[8 + 300];
    if (len > 300)
        return;
    buf[0] = 0xB5;
    buf[1] = 0x62;
    buf[2] = cls;
    buf[3] = id;
    buf[4] = (uint8_t)(len & 0xFF);
    buf[5] = (uint8_t)(len >> 8);
    if (len)
        memcpy(buf + 6, payload, len);
    ubx_checksum(buf + 2, 4 + len, &buf[6 + len], &buf[7 + len]);
    uart_write_bytes(UBX_UART, (const char *)buf, 8 + len);
}

static uint32_t rd_u32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static void on_frame(uint8_t cls, uint8_t id, const uint8_t *p, uint16_t len)
{
    int64_t now = esp_timer_get_time() / 1000;
    if (cls == 0x0D && id == 0x01 && len >= 16) /* TIM-TP */
    {
        tp_entry_t e = {
            .tow_ms = rd_u32(p),
            .qerr_ps = (int32_t)rd_u32(p + 8),
            .valid = !(p[14] & 0x10) && !(p[14] & 0x01), /* qErr valid, time base GNSS */
            .rx_ms = now,
        };
        s_tp_rx++;
        s_tp_last_tow = e.tow_ms;
        s_tp_last_flags = p[14];
        s_tp_last_qerr = e.qerr_ps;
        portENTER_CRITICAL(&s_lock);
        s_tp[s_tp_idx] = e;
        s_tp_idx = (s_tp_idx + 1) % 4;
        portEXIT_CRITICAL(&s_lock);
        return;
    }
    if (cls == 0x01 && id == 0x03 && len >= 16) /* NAV-STATUS */
    {
        gnss_integrity_spoof((p[7] >> 3) & 0x03); /* flags2.spoofDetState */
        return;
    }
    if (cls == 0x0A && id == 0x38 && len >= 4) /* MON-RF: one block per RF band */
    {
        int nb = p[1], ant = -1, pwr = -1, jam_state = -1, jam_ind = -1;
        for (int b = 0; b < nb && 4 + 24 * (b + 1) <= len; b++)
        {
            const uint8_t *k = p + 4 + 24 * b;
            int js = k[1] & 0x03, as = k[2], ap = k[3], ji = k[16];
            /* worst band wins */
            if (js > jam_state)
                jam_state = js;
            if (ji > jam_ind)
                jam_ind = ji;
            if (ant < 0 || as > ant)
                ant = as;
            if (pwr < 0)
                pwr = ap;
        }
        if (nb > 0)
            gnss_integrity_rf(ant, pwr, jam_state, jam_ind);
        return;
    }
    if (cls == 0x01 && (id == 0x07 || id == 0x35 || id == 0x04 || id == 0x20))
    {
        ubx_nav_cb_t cb = s_nav_cb;
        if (cb)
            cb(id, p, len);
        return;
    }
    if (cls == 0x01 && id == 0x3B && len >= 40) /* NAV-SVIN */
    {
        ubx_survey_t s = {
            /* meanX/Y/Z: I4 cm at 12/16/20, meanXHP..: I1 0.1 mm at 24..26 */
            .x = (int32_t)rd_u32(p + 12) / 100.0 + (int8_t)p[24] / 10000.0,
            .y = (int32_t)rd_u32(p + 16) / 100.0 + (int8_t)p[25] / 10000.0,
            .z = (int32_t)rd_u32(p + 20) / 100.0 + (int8_t)p[26] / 10000.0,
            .dur_s = rd_u32(p + 8),
            .mean_acc_m = rd_u32(p + 28) / 10000.0f,
            .obs = rd_u32(p + 32),
            .valid = p[36] ? 2 : (p[37] ? 1 : 0),
            .min_dur_s = 0,
        };
        portENTER_CRITICAL(&s_lock);
        s.min_dur_s = s_survey.min_dur_s;
        s_survey = s;
        s_survey_ms = now;
        portEXIT_CRITICAL(&s_lock);
        return;
    }
    bool give = false;
    portENTER_CRITICAL(&s_lock);
    if (s_wait)
    {
        if (s_wait_ack && cls == 0x05 && len >= 2 && p[0] == s_wait_cls && p[1] == s_wait_id)
        {
            s_resp_kind = (id == 0x01);
            s_resp_len = 0;
            give = true;
        }
        else if (!s_wait_ack && cls == s_wait_cls && id == s_wait_id)
        {
            s_resp_kind = 1;
            s_resp_len = len > sizeof(s_resp) ? sizeof(s_resp) : len;
            memcpy(s_resp, p, s_resp_len);
            give = true;
        }
        else if (!s_wait_ack && cls == 0x05 && id == 0x00 && len >= 2 && p[0] == s_wait_cls && p[1] == s_wait_id)
        {
            s_resp_kind = 0; /* polled request rejected */
            s_resp_len = 0;
            give = true;
        }
        if (give)
            s_wait = false;
    }
    portEXIT_CRITICAL(&s_lock);
    if (give)
        xSemaphoreGive(s_resp_sem);
}

/* UBX frame parser (gnss_task context). NMEA bytes are skipped here; main.c
 * parses NMEA from the same stream itself. */
static struct
{
    uint8_t st, cls, id;
    uint16_t len, idx;
    uint8_t ca;
    uint8_t buf[1024]; /* NAV-SAT: 8 + 12 bytes per satellite */
} P;

void ubx_timing_feed_data(const uint8_t *buffer, size_t length)
{
    for (size_t i = 0; i < length; i++)
    {
        uint8_t c = buffer[i];
        switch (P.st)
        {
        case 0:
            P.st = (c == 0xB5) ? 1 : 0;
            break;
        case 1:
            P.st = (c == 0x62) ? 2 : (c == 0xB5 ? 1 : 0);
            break;
        case 2:
            P.cls = c;
            P.buf[0] = c;
            P.st = 3;
            break;
        case 3:
            P.id = c;
            P.buf[1] = c;
            P.st = 4;
            break;
        case 4:
            P.len = c;
            P.buf[2] = c;
            P.st = 5;
            break;
        case 5:
            P.len |= (uint16_t)c << 8;
            P.buf[3] = c;
            P.idx = 0;
            P.st = (P.len + 4 <= sizeof(P.buf)) ? (P.len ? 6 : 7) : 0;
            break;
        case 6:
            P.buf[4 + P.idx++] = c;
            if (P.idx >= P.len)
                P.st = 7;
            break;
        case 7:
            P.ca = c;
            P.st = 8;
            break;
        case 8:
        {
            uint8_t a, b;
            ubx_checksum(P.buf, 4 + P.len, &a, &b);
            if (a == P.ca && b == c)
                on_frame(P.cls, P.id, P.buf + 4, P.len);
            P.st = 0;
            break;
        }
        default:
            P.st = 0;
        }
    }
}

/* ======================================================================== */

/* Send and wait. want_ack: wait for ACK/NAK of (cls,id); otherwise wait for
 * a (cls,id) response frame. Returns 1 ACK/response, 0 NAK, -1 timeout. */
static int ubx_transact(uint8_t cls, uint8_t id, const uint8_t *payload, uint16_t len,
                        bool want_ack, uint32_t timeout_ms, int tries)
{
    for (int t = 0; t < tries; t++)
    {
        xSemaphoreTake(s_resp_sem, 0);
        portENTER_CRITICAL(&s_lock);
        s_wait_cls = cls;
        s_wait_id = id;
        s_wait_ack = want_ack;
        s_wait = true;
        portEXIT_CRITICAL(&s_lock);
        ubx_send(cls, id, payload, len);
        if (xSemaphoreTake(s_resp_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE)
            return s_resp_kind;
        portENTER_CRITICAL(&s_lock);
        s_wait = false;
        portEXIT_CRITICAL(&s_lock);
    }
    return -1;
}

static void fail(const char *step)
{
    g_timing_error_step = step;
    s_state = "error";
    ESP_LOGE(TAG, "configuration step %s failed", step);
    if (s_err_cb)
        s_err_cb(step);
}

typedef struct
{
    uint32_t key;
    int64_t want;
    bool required;
} cfg_item_t;

static int key_size(uint32_t key)
{
    switch ((key >> 28) & 7)
    {
    case 1:
    case 2:
        return 1;
    case 3:
        return 2;
    case 4:
        return 4;
    case 5:
        return 8;
    default:
        return 1;
    }
}

/* Read items from the RAM layer (VALGET), write the differing ones to
 * RAM + BBR (VALSET). Returns false if a required write was refused. */
static bool cfg_ensure(const char *step, const cfg_item_t *items, int n, int *changed)
{
    for (int base = 0; base < n; base += 16)
    {
        int cnt = n - base > 16 ? 16 : n - base;
        uint8_t req[4 + 16 * 4];
        req[0] = 0; /* version */
        req[1] = 0; /* layer: RAM */
        req[2] = req[3] = 0;
        for (int i = 0; i < cnt; i++)
        {
            uint32_t k = items[base + i].key;
            memcpy(req + 4 + 4 * i, &k, 4);
        }
        bool have[16] = {0};
        int64_t val[16] = {0};
        if (ubx_transact(0x06, 0x8B, req, (uint16_t)(4 + 4 * cnt), false, 600, 3) == 1)
        {
            /* response: version, layer, position(2), then key/value pairs */
            uint16_t off = 4;
            while (off + 4 <= s_resp_len)
            {
                uint32_t k = rd_u32(s_resp + off);
                int sz = key_size(k);
                if (off + 4 + sz > s_resp_len)
                    break;
                int64_t v = 0;
                for (int b = sz - 1; b >= 0; b--)
                    v = (v << 8) | s_resp[off + 4 + b];
                if (sz < 8 && (s_resp[off + 4 + sz - 1] & 0x80) && ((k >> 28) & 7) >= 2)
                {
                    /* sign-extend; harmless for unsigned items whose wanted
                     * values are below the sign bit */
                    v -= (int64_t)1 << (8 * sz);
                }
                for (int i = 0; i < cnt; i++)
                    if (items[base + i].key == k)
                    {
                        have[i] = true;
                        val[i] = v;
                    }
                off += 4 + sz;
            }
        }
        /* VALSET for the items that differ (or could not be read) */
        uint8_t set[4 + 16 * 12];
        uint16_t sl = 4;
        set[0] = 0;    /* version */
        set[1] = 0x03; /* layers: RAM + BBR */
        set[2] = set[3] = 0;
        int nset = 0;
        for (int i = 0; i < cnt; i++)
        {
            const cfg_item_t *it = &items[base + i];
            int64_t want = it->want;
            int sz = key_size(it->key);
            int64_t mask_want = sz < 8 ? (want & (((int64_t)1 << (8 * sz)) - 1)) : want;
            int64_t mask_have = sz < 8 ? (val[i] & (((int64_t)1 << (8 * sz)) - 1)) : val[i];
            if (have[i] && mask_have == mask_want)
                continue;
            ESP_LOGI(TAG, "%s: 0x%08lx is %lld, want %lld", step, (unsigned long)it->key,
                     have[i] ? (long long)val[i] : -1LL, (long long)want);
            memcpy(set + sl, &it->key, 4);
            for (int b = 0; b < sz; b++)
                set[sl + 4 + b] = (uint8_t)((uint64_t)want >> (8 * b));
            sl += 4 + sz;
            nset++;
        }
        if (nset == 0)
            continue;
        if (ubx_transact(0x06, 0x8A, set, sl, true, 600, 3) != 1)
        {
            /* retry one by one so an unsupported optional item doesn't block the rest */
            for (int i = 0; i < cnt; i++)
            {
                const cfg_item_t *it = &items[base + i];
                uint8_t one[4 + 12] = {0, 0x03, 0, 0};
                int sz = key_size(it->key);
                memcpy(one + 4, &it->key, 4);
                for (int b = 0; b < sz; b++)
                    one[8 + b] = (uint8_t)((uint64_t)it->want >> (8 * b));
                if (ubx_transact(0x06, 0x8A, one, (uint16_t)(8 + sz), true, 600, 2) != 1)
                {
                    if (it->required)
                    {
                        fail(step);
                        return false;
                    }
                    ESP_LOGW(TAG, "%s: 0x%08lx refused, skipped", step, (unsigned long)it->key);
                }
            }
        }
        *changed += nset;
    }
    return true;
}

static bool poll_version(void)
{
    if (ubx_transact(0x0A, 0x04, NULL, 0, false, 400, 2) != 1)
        return false;
    /* swVersion[30], hwVersion[10], extension[30]*N: pick "FWVER=..." */
    char fw[24] = "";
    for (uint16_t off = 40; off + 30 <= s_resp_len; off += 30)
    {
        char ext[31];
        memcpy(ext, s_resp + off, 30);
        ext[30] = 0;
        if (strncmp(ext, "FWVER=", 6) == 0)
        {
            strncpy(fw, ext + 6, sizeof(fw) - 1);
            fw[sizeof(fw) - 1] = 0;
        }
    }
    if (fw[0])
        strcpy(s_version, fw);
    else
    {
        memcpy(s_version, s_resp, sizeof(s_version) - 1);
        s_version[sizeof(s_version) - 1] = 0;
    }
    return true;
}

bool ubx_probe(void)
{
    if (s_resp_sem == NULL)
        s_resp_sem = xSemaphoreCreateBinary();
    return s_resp_sem && poll_version();
}

static bool detect_baud(void)
{
    const uint32_t cand[] = {gnss_first_baud(), gnss_target_baud(GNSS_MOD_ZEDF9P), 38400, 115200, 921600, 460800,
                             230400, 9600};
    for (size_t i = 0; i < sizeof(cand) / sizeof(cand[0]); i++)
    {
        bool dup = cand[i] == 0;
        for (size_t j = 0; j < i; j++)
            dup |= cand[j] == cand[i];
        if (dup)
            continue;
        uart_set_baudrate(UBX_UART, cand[i]);
        vTaskDelay(pdMS_TO_TICKS(150));
        if (poll_version())
        {
            s_baud = cand[i];
            return true;
        }
    }
    return false;
}

static void switch_baud(void)
{
    const uint32_t want = gnss_target_baud(GNSS_MOD_ZEDF9P), old = s_baud;
    if (old == want || old == 0)
        return;
    uint8_t set[4 + 8] = {0, 0x03, 0, 0};
    uint32_t k = K_UART1_BAUDRATE;
    memcpy(set + 4, &k, 4);
    memcpy(set + 8, &want, 4);
    ESP_LOGI(TAG, "switching UART1 %lu -> %lu baud", (unsigned long)old, (unsigned long)want);
    ubx_transact(0x06, 0x8A, set, sizeof(set), true, 300, 1); /* ACK may come at either rate */
    vTaskDelay(pdMS_TO_TICKS(100));
    uart_set_baudrate(UBX_UART, want);
    vTaskDelay(pdMS_TO_TICKS(150));
    for (int i = 0; i < 5; i++)
        if (poll_version())
        {
            s_baud = want;
            ESP_LOGI(TAG, "now at %lu baud (RAM + BBR)", (unsigned long)want);
            return;
        }
    ESP_LOGW(TAG, "no answer at %lu baud, staying at %lu", (unsigned long)want, (unsigned long)old);
    uart_set_baudrate(UBX_UART, old);
    vTaskDelay(pdMS_TO_TICKS(150));
    if (!poll_version() && !detect_baud())
        ESP_LOGE(TAG, "module lost after baud switch attempt");
}

static bool configure(int *changed)
{
    cfg_item_t items[64];
    int n = 0;
#define ADD(k, v, r) items[n++] = (cfg_item_t){(k), (v), (r)}
    /* UART1: UBX only out (no mixed NMEA/UBX stream), no RTCM */
    ADD(K_UART1INPROT_UBX, 1, true);
    ADD(K_UART1OUTPROT_UBX, 1, true);
    ADD(K_UART1OUTPROT_NMEA, 0, false);
    ADD(K_UART1OUTPROT_RTCM3X, 0, false);
    /* navigation: stationary platform, elevation mask */
    ADD(K_NAVSPG_DYNMODEL, 2, false);
    ADD(K_NAVSPG_INFIL_MINELEV, CFG_I(GNSS_ELEV), false);
    /* timepulse: 1 Hz, 100 ms, rising edge, no pulse until locked, GPS grid */
    ADD(K_TP_TP1_ENA, 1, true);
    ADD(K_TP_PULSE_DEF, 0, true);
    ADD(K_TP_PULSE_LENGTH_DEF, 1, true);
    ADD(K_TP_PERIOD_TP1, 1000000, true);
    ADD(K_TP_PERIOD_LOCK_TP1, 1000000, true);
    ADD(K_TP_LEN_TP1, 0, true);
    ADD(K_TP_LEN_LOCK_TP1, 100000, true);
    ADD(K_TP_SYNC_GNSS_TP1, 1, true);
    ADD(K_TP_USE_LOCKED_TP1, 1, true);
    ADD(K_TP_ALIGN_TO_TOW_TP1, 1, true);
    ADD(K_TP_POL_TP1, 1, true);
    ADD(K_TP_TIMEGRID_TP1, 1, true);
    /* output messages on UART1: UBX navigation data instead of NMEA */
    ADD(K_MSG_UBX_NAV_PVT, 1, true);
    ADD(K_MSG_UBX_NAV_SAT, 1, true);
    ADD(K_MSG_UBX_NAV_DOP, 1, false);
    ADD(K_MSG_UBX_NAV_TIMEGPS, 1, false);
    ADD(K_MSG_NMEA_RMC, 0, false);
    ADD(K_MSG_NMEA_GGA, 0, false);
    ADD(K_MSG_NMEA_GSV, 0, false);
    ADD(K_MSG_NMEA_GSA, 0, false);
    ADD(K_MSG_NMEA_ZDA, 0, false);
    ADD(K_MSG_NMEA_GLL, 0, false);
    ADD(K_MSG_NMEA_VTG, 0, false);
    ADD(K_MSG_NMEA_GST, 0, false);
    ADD(K_MSG_NMEA_GNS, 0, false);
    ADD(K_MSG_NMEA_GBS, 0, false);
    ADD(K_MSG_NMEA_VLW, 0, false);
    ADD(K_MSG_UBX_TIM_TP, 1, true);
    /* integrity (gnss_module.c): antenna / jamming, spoofing detection */
    ADD(K_ITFM_ENABLE, 1, false);
    ADD(K_MSG_UBX_NAV_STATUS, 1, false);
    ADD(K_MSG_UBX_MON_RF, 1, false);
    ADD(K_MSG_UBX_NAV_SVIN, s_tmode == 1 ? 1 : 0, false);
    /* time mode */
    if (s_tmode == 1)
    {
        ADD(K_TMODE_SVIN_MIN_DUR, CFG_I(GNSS_SVIN_S), true);
        /* 0 = no limit: the largest value the receiver takes */
        ADD(K_TMODE_SVIN_ACC_LIMIT, CFG_I(GNSS_SVIN_ACC) ? (int64_t)CFG_I(GNSS_SVIN_ACC) * 100 : 0x7FFFFFFF, true);
        ADD(K_TMODE_MODE, 1, true); /* last: starts the survey with the limits above */
    }
    else if (s_tmode == 2)
    {
    int64_t x = llround(s_fx * 10000.0), y = llround(s_fy * 10000.0), z = llround(s_fz * 10000.0); /* 0.1 mm */
    ADD(K_TMODE_POS_TYPE, 0, true);
    ADD(K_TMODE_ECEF_X, x / 100, true); /* cm */
    ADD(K_TMODE_ECEF_Y, y / 100, true);
    ADD(K_TMODE_ECEF_Z, z / 100, true);
    ADD(K_TMODE_ECEF_X_HP, x % 100, true); /* 0.1 mm */
    ADD(K_TMODE_ECEF_Y_HP, y % 100, true);
    ADD(K_TMODE_ECEF_Z_HP, z % 100, true);
    ADD(K_TMODE_MODE, 2, true);
    }
    else
        ADD(K_TMODE_MODE, 0, true);
#undef ADD
    return cfg_ensure("CFG", items, n, changed);
}

static void ubx_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1000));
    s_state = "detect";
    for (int round = 0; !detect_baud(); round++)
    {
        if (round == 0)
        {
            g_timing_error_step = "NO-RESPONSE";
            s_state = "no-response";
            ESP_LOGW(TAG, "no UBX answer at any baud rate - check wiring (module TX -> GPIO32, "
                          "RX <- GPIO33) and that UART1 is enabled (D_SEL open)");
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    g_timing_error_step = NULL;
    ESP_LOGI(TAG, "found at %lu baud, firmware %s", (unsigned long)s_baud, s_version);
    switch_baud();

    s_state = "configure";
    switch (gnss_effective_position(&s_fx, &s_fy, &s_fz))
    {
    case GNSS_POS_FIXED:
        s_tmode = 2;
        ESP_LOGI(TAG, "time mode: fixed position %.4f,%.4f,%.4f", s_fx, s_fy, s_fz);
        break;
    case GNSS_POS_NONE:
        s_tmode = 0;
        break;
    default:
        s_tmode = 1;
        break;
    }
    if (s_tmode == 1)
    {
        portENTER_CRITICAL(&s_lock);
        s_survey.min_dur_s = CFG_I(GNSS_SVIN_S);
        portEXIT_CRITICAL(&s_lock);
    }
    for (int pass = 0; pass < 2; pass++)
    {
        int changed = 0;
        if (!configure(&changed))
            goto out;
        ESP_LOGI(TAG, "configuration pass %d: %d item(s) written", pass + 1, changed);
        if (changed == 0)
            break;
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    if (s_tmode == 1)
    {
    s_state = "survey";
    int64_t last_log = 0;
    while (1)
    {
        ubx_survey_t s;
        ubx_get_survey(&s);
        if (s.valid == 2)
        {
            ESP_LOGI(TAG, "survey-in complete: %lu s, %lu obs, mean accuracy %.3f m",
                     (unsigned long)s.dur_s, (unsigned long)s.obs, s.mean_acc_m);
            gnss_survey_result(s.x, s.y, s.z, s.mean_acc_m);
            break;
        }
        int64_t now = esp_timer_get_time() / 1000;
        if (now - last_log > 60000)
        {
            last_log = now;
            ESP_LOGI(TAG, "survey-in: %lu/%lu s, mean accuracy %.3f m", (unsigned long)s.dur_s,
                     (unsigned long)s.min_dur_s, s.mean_acc_m);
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

void initialize_ubx_timing_service(ubx_timing_error_cb_t error_callback)
{
    if (s_task != NULL || initialization_sequence_done)
        return;
    s_err_cb = error_callback;
    if (s_resp_sem == NULL)
        s_resp_sem = xSemaphoreCreateBinary();
    if (s_resp_sem == NULL)
    {
        fail("ALLOC");
        initialization_sequence_done = true;
        return;
    }
    xTaskCreate(ubx_task, "ubx_cfg", 4096, NULL, 3, &s_task);
}

void ubx_set_nav_callback(ubx_nav_cb_t cb) { s_nav_cb = cb; }
const char *ubx_state(void) { return s_state; }
const char *ubx_version(void) { return s_version; }
uint32_t ubx_baud(void) { return s_baud; }

void ubx_get_survey(ubx_survey_t *out)
{
    portENTER_CRITICAL(&s_lock);
    *out = s_survey;
    int64_t t = s_survey_ms;
    portEXIT_CRITICAL(&s_lock);
    out->age_ms = t ? esp_timer_get_time() / 1000 - t : -1;
}

void ubx_tp_diag(uint32_t *rx, uint32_t *last_tow, uint8_t *last_flags)
{
    *rx = s_tp_rx;
    *last_tow = s_tp_last_tow;
    *last_flags = s_tp_last_flags;
}
int32_t ubx_tp_last_qerr_raw(void) { return s_tp_last_qerr; }

bool ubx_qerr_lookup(uint32_t tow_ms, int32_t *qerr_ps)
{
    int64_t now = esp_timer_get_time() / 1000;
    bool found = false;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < 4; i++)
        if (s_tp[i].valid && s_tp[i].tow_ms == tow_ms && now - s_tp[i].rx_ms < 3000)
        {
            *qerr_ps = s_tp[i].qerr_ps;
            found = true;
            break;
        }
    portEXIT_CRITICAL(&s_lock);
    return found;
}
