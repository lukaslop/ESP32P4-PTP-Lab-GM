/* ============================================================================
 *  holdover_model.c  --  see holdover_model.h
 * ============================================================================ */
#include "holdover_model.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "driver/temperature_sensor.h"

static const char *TAG = "HOLDOVER";

#define HM_T_MIN (-20)
#define HM_BINS 110            /* -20 .. +89 degC */
#define HM_SAMPLE_MS 10000     /* one sample per 10 s */
#define HM_BIN_MIN_SAMPLES 30  /* 5 min in a bin before it counts */
#define HM_MIN_SPAN_C 3.0f     /* need this much range for a slope */
#define HM_SAVE_MS (30 * 60 * 1000)

typedef struct
{
    float ppb;      /* moving average of the learned correction */
    uint16_t count; /* samples (saturates) */
} hm_bin_t;

static hm_bin_t s_bins[HM_BINS];
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static temperature_sensor_handle_t s_tsens;
static bool s_tsens_tried;
static float s_last_temp = NAN;
static float s_slope = NAN;
static int s_fit_bins;
static float s_tmin = NAN, s_tmax = NAN;
static uint32_t s_samples;
static int64_t s_last_sample_ms, s_last_save_ms;
static bool s_dirty;

bool hm_temp(float *c)
{
    if (!s_tsens_tried)
    {
        s_tsens_tried = true;
        temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
        if (temperature_sensor_install(&cfg, &s_tsens) != ESP_OK || temperature_sensor_enable(s_tsens) != ESP_OK)
            s_tsens = NULL;
    }
    if (!s_tsens || temperature_sensor_get_celsius(s_tsens, c) != ESP_OK)
        return false;
    s_last_temp = *c;
    return true;
}

/* weighted least squares over the bins with enough samples (s_lock held) */
static void fit(void)
{
    double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    int n = 0;
    float tmin = NAN, tmax = NAN;
    for (int i = 0; i < HM_BINS; i++)
    {
        if (s_bins[i].count < HM_BIN_MIN_SAMPLES)
            continue;
        double x = HM_T_MIN + i, y = s_bins[i].ppb, w = s_bins[i].count > 360 ? 360 : s_bins[i].count;
        sw += w;
        sx += w * x;
        sy += w * y;
        sxx += w * x * x;
        sxy += w * x * y;
        if (n == 0 || x < tmin)
            tmin = x;
        if (n == 0 || x > tmax)
            tmax = x;
        n++;
    }
    s_fit_bins = n;
    s_tmin = tmin;
    s_tmax = tmax;
    double den = sw * sxx - sx * sx;
    if (n >= 2 && (tmax - tmin) >= HM_MIN_SPAN_C && fabs(den) > 1e-9)
        s_slope = (float)((sw * sxy - sx * sy) / den);
    else
        s_slope = NAN;
}

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("holdover", NVS_READWRITE, &h) != ESP_OK)
        return;
    hm_bin_t copy[HM_BINS];
    portENTER_CRITICAL(&s_lock);
    memcpy(copy, s_bins, sizeof(copy));
    s_dirty = false;
    portEXIT_CRITICAL(&s_lock);
    nvs_set_blob(h, "bins", copy, sizeof(copy));
    nvs_commit(h);
    nvs_close(h);
}

static void save_task(void *arg)
{
    for (;;)
    {
        vTaskDelay(pdMS_TO_TICKS(60000));
        int64_t now = esp_timer_get_time() / 1000;
        if (s_dirty && now - s_last_save_ms >= HM_SAVE_MS)
        {
            s_last_save_ms = now;
            save();
        }
    }
}

void hm_init(void)
{
    nvs_handle_t h;
    size_t len = sizeof(s_bins);
    if (nvs_open("holdover", NVS_READONLY, &h) == ESP_OK)
    {
        if (nvs_get_blob(h, "bins", s_bins, &len) != ESP_OK || len != sizeof(s_bins))
            memset(s_bins, 0, sizeof(s_bins));
        nvs_close(h);
    }
    portENTER_CRITICAL(&s_lock);
    fit();
    portEXIT_CRITICAL(&s_lock);
    s_last_save_ms = esp_timer_get_time() / 1000;
    float t;
    hm_temp(&t);
    if (s_fit_bins)
        ESP_LOGI(TAG, "temperature model: %d bins, %.1f..%.1f degC, slope %.2f ppb/degC", s_fit_bins, s_tmin, s_tmax,
                 s_slope);
    xTaskCreate(save_task, "hm_save", 3072, NULL, 1, NULL);
}

void hm_learn(double freq_ppb, bool locked_good)
{
    int64_t now = esp_timer_get_time() / 1000;
    if (!locked_good || now - s_last_sample_ms < HM_SAMPLE_MS || !isfinite(freq_ppb))
        return;
    float t;
    if (!hm_temp(&t))
        return;
    s_last_sample_ms = now;
    int i = (int)lroundf(t) - HM_T_MIN;
    if (i < 0 || i >= HM_BINS)
        return;
    portENTER_CRITICAL(&s_lock);
    hm_bin_t *b = &s_bins[i];
    /* moving average: plain mean for the first 64 samples, then 1/64 */
    float k = b->count < 64 ? 1.0f / (b->count + 1) : 1.0f / 64;
    b->ppb += (float)(freq_ppb - b->ppb) * k;
    if (b->count < 65535)
        b->count++;
    s_samples++;
    s_dirty = true;
    fit();
    portEXIT_CRITICAL(&s_lock);
}

double hm_comp_ppb(float t_from, float t_to)
{
    float s = s_slope;
    if (!isfinite(s) || !isfinite(t_from) || !isfinite(t_to))
        return 0;
    /* don't extrapolate far beyond what has been seen */
    float lo = s_tmin - 5, hi = s_tmax + 5;
    if (t_to < lo)
        t_to = lo;
    if (t_to > hi)
        t_to = hi;
    return (double)s * (t_to - t_from);
}

void hm_get(hm_info_t *o)
{
    portENTER_CRITICAL(&s_lock);
    o->bins = s_fit_bins;
    o->t_min = s_tmin;
    o->t_max = s_tmax;
    o->slope_ppb_c = s_slope;
    o->samples = s_samples;
    portEXIT_CRITICAL(&s_lock);
    o->temp_c = s_last_temp;
}

void hm_reset(void)
{
    portENTER_CRITICAL(&s_lock);
    memset(s_bins, 0, sizeof(s_bins));
    fit();
    s_dirty = true;
    portEXIT_CRITICAL(&s_lock);
    save();
    ESP_LOGW(TAG, "temperature model cleared");
}
