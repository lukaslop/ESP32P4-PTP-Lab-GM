/* ============================================================================
 *  settings.c  --  runtime configuration (NVS), see settings.h
 * ============================================================================ */
#include "settings.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "driver/gpio.h"
#include "lwip/ip6_addr.h"
#include "access.h"

static const char *TAG = "SETTINGS";
#define NVS_NS "cfg"
#define NVS_KEY_GUARD "netchk"

/* ── Board: GPIOs offered for the pin settings ─────────────────────────────
 * Waveshare ESP32-P4-ETH header (Waveshare pinout drawing): 2-8, 14-23, 26,
 * 27, 32, 33, 46-48, 54, plus 24/25 which are the USB D-/D+ of the P4's
 * USB-Serial-JTAG (flashing, console) and therefore not offered. Everything
 * else on the P4 is on-board (Ethernet RMII/MDIO/reset 28-31, 34, 35, 49-52,
 * console UART 37/38, audio, SD card) or not routed. All header pins work
 * for every function here (UART, PPS capture, LED, button and I2C all go
 * through the GPIO matrix). */
static const int8_t k_header_gpios[] = {2, 3, 4, 5, 6, 7, 8, 14, 15, 16, 17, 18, 19, 20,
                                        21, 22, 23, 26, 27, 32, 33, 46, 47, 48, 54};

bool settings_gpio_allowed(int gpio)
{
#if CONFIG_PTP_RMII_CLK_FROM_P4
    if (gpio == CONFIG_PTP_RMII_CLK_OUT_GPIO)
        return false;
#endif
#if CONFIG_PTP_RMII_CLK_GPIO50_OUT
    if (gpio == CONFIG_PTP_RMII_CLK_LOOP_OUT_GPIO || gpio == CONFIG_PTP_RMII_CLK_LOOP_IN_GPIO)
        return false;
#endif
    for (size_t i = 0; i < sizeof(k_header_gpios); i++)
        if (k_header_gpios[i] == gpio)
            return true;
    return false;
}

/* ── Table ──────────────────────────────────────────────────────────────── */
typedef struct
{
    const char *key, *nvs;
    setting_type_t type;
    int32_t idef;
    const char *sdef;
    int32_t min, max;
    const char *opts;
    uint8_t flags;
    const char *group, *label, *help;
} setting_def_t;

static const setting_def_t k_defs[CFG_COUNT] = {
#define SETTINGS_DEF_ROW(id, key, nvs, type, idef, sdef, min, max, opts, flags, group, label, help) \
    [CFG_##id] = {key, nvs, type, idef, sdef, min, max, opts, flags, group, label, help},
    SETTINGS_TABLE(SETTINGS_DEF_ROW)
#undef SETTINGS_DEF_ROW
};

static bool is_str_type(setting_type_t t) { return t == ST_STR || t == ST_IP4 || t == ST_SECRET; }

volatile int32_t g_cfg_i[CFG_COUNT];
const char *volatile g_cfg_s[CFG_COUNT];

static int32_t s_st_i[CFG_COUNT]; /* stored (NVS or default) */
static char *s_st_s[CFG_COUNT];
static SemaphoreHandle_t s_mtx;
static nvs_handle_t s_nvs;
static bool s_nvs_ok;
static settings_live_cb_t s_live_cb;

static volatile bool s_guard_armed; /* this boot runs untested network settings */
static esp_timer_handle_t s_guard_timer;

static char *xstrdup(const char *s)
{
    char *d = strdup(s ? s : "");
    if (!d)
        abort();
    return d;
}

/* ── Helpers ────────────────────────────────────────────────────────────── */
static bool parse_ip4(const char *s, uint32_t *out) /* host order a.b.c.d -> a<<24.. */
{
    unsigned v[4];
    int pos = 0;
    if (sscanf(s, "%3u.%3u.%3u.%3u%n", &v[0], &v[1], &v[2], &v[3], &pos) != 4 || s[pos] != '\0')
        return false;
    for (int i = 0; i < 4; i++)
        if (v[i] > 255)
            return false;
    *out = (v[0] << 24) | (v[1] << 16) | (v[2] << 8) | v[3];
    return true;
}

static int enum_index(const char *opts, const char *name)
{
    int idx = 0;
    const char *p = opts;
    size_t nl = strlen(name);
    while (p && *p)
    {
        const char *e = strchr(p, '|');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == nl && strncasecmp(p, name, l) == 0)
            return idx;
        idx++;
        p = e ? e + 1 : NULL;
    }
    return -1;
}

static void enum_name(const char *opts, int idx, char *out, size_t n)
{
    const char *p = opts;
    for (int i = 0; p && i < idx; i++)
    {
        p = strchr(p, '|');
        if (p)
            p++;
    }
    if (!p)
    {
        snprintf(out, n, "%d", idx);
        return;
    }
    const char *e = strchr(p, '|');
    size_t l = e ? (size_t)(e - p) : strlen(p);
    if (l >= n)
        l = n - 1;
    memcpy(out, p, l);
    out[l] = '\0';
}

static const char k_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static void b64_encode(const char *in, char *out, size_t n)
{
    size_t len = strlen(in), o = 0;
    for (size_t i = 0; i < len && o + 5 < n; i += 3)
    {
        uint32_t v = (uint8_t)in[i] << 16;
        if (i + 1 < len)
            v |= (uint8_t)in[i + 1] << 8;
        if (i + 2 < len)
            v |= (uint8_t)in[i + 2];
        out[o++] = k_b64[(v >> 18) & 63];
        out[o++] = k_b64[(v >> 12) & 63];
        out[o++] = i + 1 < len ? k_b64[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < len ? k_b64[v & 63] : '=';
    }
    out[o] = '\0';
}

/* Parse text for one setting into int / string. Single-value checks only. */
static bool parse_value(int idx, const char *txt, int32_t *iv, char *sv, size_t svn, char *err, size_t errlen)
{
    const setting_def_t *d = &k_defs[idx];
    while (isspace((unsigned char)*txt))
        txt++;
    switch (d->type)
    {
    case ST_BOOL:
        if (!strcasecmp(txt, "true") || !strcmp(txt, "1") || !strcasecmp(txt, "on") || !strcasecmp(txt, "yes"))
            *iv = 1;
        else if (!strcasecmp(txt, "false") || !strcmp(txt, "0") || !strcasecmp(txt, "off") || !strcasecmp(txt, "no"))
            *iv = 0;
        else
            goto bad;
        return true;
    case ST_INT:
    {
        char *end;
        long v = strtol(txt, &end, 10);
        if (end == txt || *end)
            goto bad;
        if (v < d->min || v > d->max)
        {
            snprintf(err, errlen, "%s: %ld outside %ld..%ld", d->key, v, (long)d->min, (long)d->max);
            return false;
        }
        *iv = (int32_t)v;
        return true;
    }
    case ST_ENUM:
    {
        int e = enum_index(d->opts, txt);
        if (e < 0)
        {
            snprintf(err, errlen, "%s: '%s' is not one of %s", d->key, txt, d->opts);
            return false;
        }
        *iv = e;
        return true;
    }
    case ST_GPIO:
    {
        if (!strcasecmp(txt, "none") || !strcmp(txt, "-1") || !*txt)
        {
            if (!d->min)
            {
                snprintf(err, errlen, "%s: a GPIO is required", d->key);
                return false;
            }
            *iv = -1;
            return true;
        }
        if (!strncasecmp(txt, "GPIO", 4))
            txt += 4;
        char *end;
        long v = strtol(txt, &end, 10);
        if (end == txt || *end)
            goto bad;
        if (!settings_gpio_allowed((int)v))
        {
            snprintf(err, errlen, "%s: GPIO%ld is not available (not on the header or used on-board)", d->key, v);
            return false;
        }
        *iv = (int32_t)v;
        return true;
    }
    case ST_IP4:
    {
        uint32_t a;
        if (!*txt)
        {
            if (d->min)
            {
                snprintf(err, errlen, "%s: an address is required", d->key);
                return false;
            }
        }
        else if (!parse_ip4(txt, &a))
            goto bad;
        snprintf(sv, svn, "%s", txt);
        return true;
    }
    case ST_STR:
    case ST_SECRET:
    {
        size_t l = strlen(txt);
        if ((int32_t)l > d->max || (d->min && l < (size_t)d->min))
        {
            snprintf(err, errlen, "%s: length must be %ld..%ld", d->key, (long)d->min, (long)d->max);
            return false;
        }
        for (size_t i = 0; i < l; i++)
            if ((unsigned char)txt[i] < 0x20 || txt[i] == 0x7f)
                goto bad;
        if (idx == CFG_NET_HOSTNAME)
        {
            for (size_t i = 0; i < l; i++)
                if (!(isalnum((unsigned char)txt[i]) || (txt[i] == '-' && i > 0 && i + 1 < l)))
                {
                    snprintf(err, errlen, "%s: letters, digits and inner '-' only", d->key);
                    return false;
                }
        }
        if ((idx == CFG_NET_IPV6_ADDR || idx == CFG_NET_IPV6_GW || idx == CFG_NET_IPV6_DNS) && l > 0)
        {
            ip6_addr_t a6;
            if (!ip6addr_aton(txt, &a6))
            {
                snprintf(err, errlen, "%s: '%s' is not an IPv6 address", d->key, txt);
                return false;
            }
        }
        if ((idx == CFG_ACL_ALLOW || idx == CFG_ACL_DENY) && !access_check_list(txt, err, errlen))
            return false;
        if (idx == CFG_NET_ROUTES && !access_check_routes(txt, err, errlen))
            return false;
        if (idx == CFG_GNSS_ECEF && l > 0)
        {
            extern bool gnss_parse_ecef(const char *s, double *x, double *y, double *z);
            double x, y, z;
            if (!gnss_parse_ecef(txt, &x, &y, &z))
            {
                snprintf(err, errlen, "%s: expected X,Y,Z in metres (ECEF, near the earth's surface)", d->key);
                return false;
            }
        }
        if (idx == CFG_TIME_TZ)
        {
            for (size_t i = 0; i < l; i++)
                if (isspace((unsigned char)txt[i]) || txt[i] == '"' || txt[i] == '\\')
                    goto bad;
            if (!isalpha((unsigned char)txt[0]) && txt[0] != '<')
                goto bad;
        }
        snprintf(sv, svn, "%s", txt);
        return true;
    }
    }
bad:
    snprintf(err, errlen, "%s: invalid value '%s'", d->key, txt);
    return false;
}

static void format_value(int idx, int32_t iv, const char *sv, char *out, size_t n)
{
    const setting_def_t *d = &k_defs[idx];
    switch (d->type)
    {
    case ST_BOOL:
        snprintf(out, n, "%s", iv ? "true" : "false");
        break;
    case ST_INT:
        snprintf(out, n, "%ld", (long)iv);
        break;
    case ST_ENUM:
        enum_name(d->opts, iv, out, n);
        break;
    case ST_GPIO:
        if (iv < 0)
            snprintf(out, n, "none");
        else
            snprintf(out, n, "%ld", (long)iv);
        break;
    case ST_SECRET:
        snprintf(out, n, "%s", (sv && *sv) ? "(set)" : "");
        break;
    default:
        snprintf(out, n, "%s", sv ? sv : "");
        break;
    }
}

static bool equals_default(int idx, int32_t iv, const char *sv)
{
    const setting_def_t *d = &k_defs[idx];
    if (is_str_type(d->type))
        return strcmp(sv ? sv : "", d->sdef ? d->sdef : "") == 0;
    return iv == d->idef;
}

/* ── NVS ────────────────────────────────────────────────────────────────── */
static void nvs_store(int idx, int32_t iv, const char *sv)
{
    if (!s_nvs_ok)
        return;
    const setting_def_t *d = &k_defs[idx];
    esp_err_t e;
    if (equals_default(idx, iv, sv))
    {
        e = nvs_erase_key(s_nvs, d->nvs);
        if (e == ESP_ERR_NVS_NOT_FOUND)
            e = ESP_OK;
    }
    else if (is_str_type(d->type))
        e = nvs_set_str(s_nvs, d->nvs, sv);
    else
        e = nvs_set_i32(s_nvs, d->nvs, iv);
    if (e != ESP_OK)
        ESP_LOGE(TAG, "store %s: %s", d->key, esp_err_to_name(e));
}

static void nvs_load(int idx, const char *nvskey, int32_t *iv, char **sv)
{
    const setting_def_t *d = &k_defs[idx];
    *iv = d->idef;
    *sv = NULL;
    if (is_str_type(d->type))
    {
        char buf[256];
        size_t len = sizeof(buf);
        if (s_nvs_ok && nvs_get_str(s_nvs, nvskey, buf, &len) == ESP_OK)
            *sv = xstrdup(buf);
        else
            *sv = xstrdup(d->sdef);
    }
    else if (s_nvs_ok)
    {
        int32_t v;
        if (nvs_get_i32(s_nvs, nvskey, &v) == ESP_OK)
        {
            /* A stored value a newer/older firmware would refuse falls back
             * to the default instead of being used blindly. */
            char t[16], err[96];
            int32_t chk;
            format_value(idx, v, NULL, t, sizeof(t));
            if (parse_value(idx, t, &chk, NULL, 0, err, sizeof(err)))
                *iv = v;
            else
                ESP_LOGW(TAG, "ignoring stored %s (%s)", d->key, err);
        }
    }
}

void settings_init(void)
{
    s_mtx = xSemaphoreCreateMutex();
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_LOGW(TAG, "NVS partition needs erasing (%s)", esp_err_to_name(e));
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    if (e == ESP_OK)
        e = nvs_open(NVS_NS, NVS_READWRITE, &s_nvs);
    s_nvs_ok = (e == ESP_OK);
    if (!s_nvs_ok)
        ESP_LOGE(TAG, "NVS unavailable (%s): running on defaults, nothing can be saved", esp_err_to_name(e));

    int changed = 0;
    for (int i = 0; i < CFG_COUNT; i++)
    {
        nvs_load(i, k_defs[i].nvs, &s_st_i[i], &s_st_s[i]);
        g_cfg_i[i] = s_st_i[i];
        g_cfg_s[i] = s_st_s[i] ? xstrdup(s_st_s[i]) : "";
        if (!equals_default(i, s_st_i[i], s_st_s[i]))
            changed++;
    }
    uint8_t g = 0;
    if (s_nvs_ok && nvs_get_u8(s_nvs, NVS_KEY_GUARD, &g) == ESP_OK && g)
        s_guard_armed = true;
    ESP_LOGI(TAG, "%d settings, %d changed from the defaults%s", CFG_COUNT, changed,
             s_guard_armed ? ", network change pending confirmation" : "");
}

void settings_set_live_callback(settings_live_cb_t cb) { s_live_cb = cb; }

/* ── Network rollback ───────────────────────────────────────────────────── */
static void backup_key(int idx, char *out) /* "b" + nvs key */
{
    snprintf(out, 16, "b%s", k_defs[idx].nvs);
}

static void guard_clear_nvs(void)
{
    if (!s_nvs_ok)
        return;
    char bk[16];
    for (int i = 0; i < CFG_COUNT; i++)
        if (k_defs[i].flags & SF_NET)
        {
            backup_key(i, bk);
            nvs_erase_key(s_nvs, bk);
        }
    nvs_erase_key(s_nvs, NVS_KEY_GUARD);
    nvs_commit(s_nvs);
}

static void guard_timeout(void *arg)
{
    (void)arg;
    if (!s_guard_armed)
        return;
    ESP_LOGE(TAG, "nobody reached the unit within %d s after the network change: "
                  "restoring the previous network settings and rebooting",
             SETTINGS_NET_GUARD_S);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    char bk[16];
    for (int i = 0; i < CFG_COUNT; i++)
    {
        if (!(k_defs[i].flags & SF_NET))
            continue;
        int32_t iv;
        char *sv;
        backup_key(i, bk);
        nvs_load(i, bk, &iv, &sv);
        nvs_store(i, iv, sv);
        free(sv);
    }
    guard_clear_nvs();
    xSemaphoreGive(s_mtx);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

void settings_net_guard_start(void)
{
    if (!s_guard_armed || s_guard_timer)
        return;
    const esp_timer_create_args_t a = {.callback = guard_timeout, .name = "net_guard"};
    if (esp_timer_create(&a, &s_guard_timer) == ESP_OK &&
        esp_timer_start_once(s_guard_timer, (uint64_t)SETTINGS_NET_GUARD_S * 1000000ULL) == ESP_OK)
        ESP_LOGW(TAG, "new network settings: open the web page within %d s or they are rolled back",
                 SETTINGS_NET_GUARD_S);
}

void settings_net_confirm(void)
{
    if (!s_guard_armed)
        return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_guard_armed)
    {
        s_guard_armed = false;
        if (s_guard_timer)
            esp_timer_stop(s_guard_timer);
        guard_clear_nvs();
        ESP_LOGI(TAG, "network settings confirmed");
    }
    xSemaphoreGive(s_mtx);
}

bool settings_net_guard_active(void) { return s_guard_armed; }

/* ── Boot button: factory reset ─────────────────────────────────────────── */
void settings_boot_button_check(void)
{
    int pin = g_cfg_i[CFG_PIN_BUTTON];
    if (pin < 0)
        return;
    gpio_config_t io = {.pin_bit_mask = 1ULL << pin, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    gpio_config(&io);
    vTaskDelay(pdMS_TO_TICKS(20));
    if (gpio_get_level(pin) != 0)
        return;
    int led = g_cfg_i[CFG_PIN_LED];
    if (led >= 0)
    {
        gpio_config_t o = {.pin_bit_mask = 1ULL << led, .mode = GPIO_MODE_OUTPUT};
        gpio_config(&o);
    }
    ESP_LOGW(TAG, "button held at boot: keep holding for 5 s to reset all settings");
    for (int t = 0; t < 50; t++)
    {
        if (led >= 0)
            gpio_set_level(led, t & 1);
        vTaskDelay(pdMS_TO_TICKS(100));
        if (gpio_get_level(pin) != 0)
        {
            ESP_LOGI(TAG, "button released, settings kept");
            if (led >= 0)
                gpio_set_level(led, 0);
            return;
        }
    }
    ESP_LOGW(TAG, "factory reset: erasing all settings");
    if (s_nvs_ok)
    {
        nvs_erase_all(s_nvs);
        nvs_commit(s_nvs);
    }
    /* wait for release so the next boot doesn't immediately ask again */
    while (gpio_get_level(pin) == 0)
        vTaskDelay(pdMS_TO_TICKS(50));
    esp_restart();
}

/* ── String API ─────────────────────────────────────────────────────────── */
int settings_count(void) { return CFG_COUNT; }
const char *settings_key(int idx) { return (idx >= 0 && idx < CFG_COUNT) ? k_defs[idx].key : NULL; }

int settings_find(const char *key)
{
    for (int i = 0; i < CFG_COUNT; i++)
        if (!strcmp(k_defs[i].key, key))
            return i;
    return -1;
}

void settings_get(int idx, char *out, size_t n)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    format_value(idx, s_st_i[idx], s_st_s[idx], out, n);
    xSemaphoreGive(s_mtx);
}

/* Checks across settings, on the complete candidate state. */
static bool validate_all(const int32_t *iv, char *const *sv, const struct sockaddr *client, char *err,
                         size_t errlen)
{
    if (client && !acl_would_permit(sv[CFG_ACL_ALLOW], sv[CFG_ACL_DENY], client))
    {
        snprintf(err, errlen, "acl.allow / acl.deny would lock out this client (you): add your address to "
                              "acl.allow or remove it from acl.deny");
        return false;
    }
    for (int a = 0; a < CFG_COUNT; a++)
    {
        if (k_defs[a].type != ST_GPIO || iv[a] < 0)
            continue;
        for (int b = a + 1; b < CFG_COUNT; b++)
            if (k_defs[b].type == ST_GPIO && iv[b] == iv[a])
            {
                snprintf(err, errlen, "GPIO%ld is assigned to both %s and %s", (long)iv[a], k_defs[a].key,
                         k_defs[b].key);
                return false;
            }
    }
    extern int cli_ssh_key_count(void);
    if (!iv[CFG_SSH_PWAUTH] && cli_ssh_key_count() == 0)
    {
        snprintf(err, errlen, "ssh.password_auth: add an SSH public key before turning password login off");
        return false;
    }
    if (iv[CFG_NET_IPV6] == 1 && !sv[CFG_NET_IPV6_ADDR][0])
    {
        snprintf(err, errlen, "net.ipv6 static needs net.ipv6_addr");
        return false;
    }
    if (iv[CFG_DISP_EN] && (iv[CFG_PIN_SDA] < 0 || iv[CFG_PIN_SCL] < 0))
    {
        snprintf(err, errlen, "display.enable needs pin.i2c_sda and pin.i2c_scl");
        return false;
    }
    uint32_t ip = 0, mask = 0, gw = 0;
    parse_ip4(sv[CFG_NET_IP], &ip);
    parse_ip4(sv[CFG_NET_MASK], &mask);
    if (mask == 0 || ((~mask + 1) & ~mask) != 0)
    {
        snprintf(err, errlen, "net.netmask: %s is not a valid netmask", sv[CFG_NET_MASK]);
        return false;
    }
    if ((ip & ~mask) == 0 || (ip & ~mask) == ~mask)
    {
        snprintf(err, errlen, "net.ip: %s is the network or broadcast address of its subnet", sv[CFG_NET_IP]);
        return false;
    }
    if (sv[CFG_NET_GW][0] && parse_ip4(sv[CFG_NET_GW], &gw))
    {
        if ((gw & mask) != (ip & mask) || gw == ip)
        {
            snprintf(err, errlen, "net.gateway: %s is not another host in %s/%s", sv[CFG_NET_GW], sv[CFG_NET_IP],
                     sv[CFG_NET_MASK]);
            return false;
        }
    }
    return true;
}

esp_err_t settings_set_batch(const char *const *keys, const char *const *values, int n, char *err, size_t errlen)
{
    return settings_set_batch_from(keys, values, n, NULL, err, errlen);
}

esp_err_t settings_set_batch_from(const char *const *keys, const char *const *values, int n,
                                  const struct sockaddr *client, char *err, size_t errlen)
{
    int32_t iv[CFG_COUNT];
    char *sv[CFG_COUNT];
    bool touched[CFG_COUNT] = {0};
    esp_err_t ret = ESP_OK;
    err[0] = '\0';

    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (int i = 0; i < CFG_COUNT; i++)
    {
        iv[i] = s_st_i[i];
        sv[i] = s_st_s[i] ? xstrdup(s_st_s[i]) : NULL;
    }
    for (int k = 0; k < n; k++)
    {
        int idx = settings_find(keys[k]);
        if (idx < 0)
        {
            snprintf(err, errlen, "unknown setting '%s'", keys[k]);
            ret = ESP_ERR_INVALID_ARG;
            goto out;
        }
        if (k_defs[idx].type == ST_SECRET && (!values[k] || !values[k][0]))
            continue; /* empty secret: keep */
        char buf[256];
        int32_t v = 0;
        if (!parse_value(idx, values[k] ? values[k] : "", &v, buf, sizeof(buf), err, errlen))
        {
            ret = ESP_ERR_INVALID_ARG;
            goto out;
        }
        if (k_defs[idx].type == ST_SECRET)
        {
            /* "password" -> admin:password, stored as the Basic-Auth Base64 */
            char cred[300], b64[400];
            snprintf(cred, sizeof(cred), "%s%s", strchr(buf, ':') ? "" : "admin:", buf);
            b64_encode(cred, b64, sizeof(b64));
            if (strlen(b64) >= sizeof(buf))
            {
                snprintf(err, errlen, "%s: too long", k_defs[idx].key);
                ret = ESP_ERR_INVALID_ARG;
                goto out;
            }
            memcpy(buf, b64, strlen(b64) + 1);
        }
        iv[idx] = v;
        if (is_str_type(k_defs[idx].type))
        {
            free(sv[idx]);
            sv[idx] = xstrdup(buf);
        }
        touched[idx] = true;
    }
    if (!validate_all(iv, sv, client, err, errlen))
    {
        ret = ESP_ERR_INVALID_ARG;
        goto out;
    }

    /* Commit. A network change arms the rollback for the next boot, with
     * the settings of THIS boot (which demonstrably work) as the backup. */
    bool net_changed = false;
    for (int i = 0; i < CFG_COUNT; i++)
    {
        if (!touched[i])
            continue;
        bool same = is_str_type(k_defs[i].type) ? !strcmp(sv[i], s_st_s[i]) : iv[i] == s_st_i[i];
        if (same)
        {
            touched[i] = false;
            continue;
        }
        if (k_defs[i].flags & SF_NET)
            net_changed = true;
    }
    if (net_changed && s_nvs_ok)
    {
        char bk[16];
        for (int i = 0; i < CFG_COUNT; i++)
            if (k_defs[i].flags & SF_NET)
            {
                backup_key(i, bk);
                const setting_def_t *d = &k_defs[i];
                if (is_str_type(d->type))
                    nvs_set_str(s_nvs, bk, (const char *)g_cfg_s[i]);
                else
                    nvs_set_i32(s_nvs, bk, g_cfg_i[i]);
            }
        nvs_set_u8(s_nvs, NVS_KEY_GUARD, 1);
    }
    for (int i = 0; i < CFG_COUNT; i++)
    {
        if (!touched[i])
            continue;
        nvs_store(i, iv[i], sv[i]);
        s_st_i[i] = iv[i];
        if (is_str_type(k_defs[i].type))
        {
            free(s_st_s[i]);
            s_st_s[i] = xstrdup(sv[i]);
        }
        char t[96];
        format_value(i, iv[i], sv[i], t, sizeof(t));
        ESP_LOGI(TAG, "%s = %s%s", k_defs[i].key, t, (k_defs[i].flags & SF_REBOOT) ? " (after reboot)" : "");
        if (!(k_defs[i].flags & SF_REBOOT))
        {
            g_cfg_i[i] = iv[i];
            if (is_str_type(k_defs[i].type))
                g_cfg_s[i] = xstrdup(sv[i]); /* old string stays allocated: readers may hold it */
        }
    }
    if (s_nvs_ok)
        nvs_commit(s_nvs);

out:
    xSemaphoreGive(s_mtx);
    if (ret == ESP_OK && s_live_cb)
        for (int i = 0; i < CFG_COUNT; i++)
            if (touched[i] && !(k_defs[i].flags & SF_REBOOT))
                s_live_cb((cfg_id_t)i);
    for (int i = 0; i < CFG_COUNT; i++)
        free(sv[i]);
    return ret;
}

esp_err_t settings_reset(const char *key)
{
    if (key)
    {
        int idx = settings_find(key);
        if (idx < 0)
            return ESP_ERR_NOT_FOUND;
        const setting_def_t *d = &k_defs[idx];
        char t[128], err[160];
        format_value(idx, d->idef, d->sdef, t, sizeof(t));
        if (d->type == ST_SECRET)
        {
            xSemaphoreTake(s_mtx, portMAX_DELAY);
            nvs_store(idx, 0, "");
            free(s_st_s[idx]);
            s_st_s[idx] = xstrdup("");
            if (s_nvs_ok)
                nvs_commit(s_nvs);
            xSemaphoreGive(s_mtx);
            return ESP_OK;
        }
        const char *k = key, *v = t;
        return settings_set_batch(&k, &v, 1, err, sizeof(err));
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_nvs_ok)
    {
        nvs_erase_all(s_nvs);
        nvs_commit(s_nvs);
    }
    for (int i = 0; i < CFG_COUNT; i++)
    {
        s_st_i[i] = k_defs[i].idef;
        if (is_str_type(k_defs[i].type))
        {
            free(s_st_s[i]);
            s_st_s[i] = xstrdup(k_defs[i].sdef);
        }
    }
    s_guard_armed = false;
    xSemaphoreGive(s_mtx);
    ESP_LOGW(TAG, "all settings reset to the defaults (effective after reboot)");
    return ESP_OK;
}

static bool differs_from_active(int i)
{
    if (k_defs[i].type == ST_SECRET)
        return false;
    if (is_str_type(k_defs[i].type))
        return strcmp(s_st_s[i] ? s_st_s[i] : "", (const char *)g_cfg_s[i]) != 0;
    return s_st_i[i] != g_cfg_i[i];
}

bool settings_reboot_required(void)
{
    bool r = false;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (int i = 0; i < CFG_COUNT && !r; i++)
        r = (k_defs[i].flags & SF_REBOOT) && differs_from_active(i);
    xSemaphoreGive(s_mtx);
    return r;
}

/* ── JSON output ────────────────────────────────────────────────────────── */
typedef struct
{
    char *p;
    size_t n, len;
} jbuf_t;

static void jputs(jbuf_t *b, const char *s)
{
    size_t l = strlen(s);
    if (b->len + l < b->n)
    {
        memcpy(b->p + b->len, s, l + 1);
    }
    b->len += l;
}

static void jprintf(jbuf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void jprintf(jbuf_t *b, const char *fmt, ...)
{
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    jputs(b, tmp);
}

static void jstr(jbuf_t *b, const char *s)
{
    char tmp[8];
    jputs(b, "\"");
    for (; s && *s; s++)
    {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
        {
            tmp[0] = '\\';
            tmp[1] = (char)c;
            tmp[2] = 0;
            jputs(b, tmp);
        }
        else if (c < 0x20)
        {
            snprintf(tmp, sizeof(tmp), "\\u%04x", c);
            jputs(b, tmp);
        }
        else
        {
            tmp[0] = (char)c;
            tmp[1] = 0;
            jputs(b, tmp);
        }
    }
    jputs(b, "\"");
}

/* value as JSON: bool -> true/false, int/gpio -> number (gpio none -> null),
 * everything else a string */
static void jvalue(jbuf_t *b, int idx, int32_t iv, const char *sv)
{
    const setting_def_t *d = &k_defs[idx];
    char t[128];
    switch (d->type)
    {
    case ST_BOOL:
        jputs(b, iv ? "true" : "false");
        break;
    case ST_INT:
        jprintf(b, "%ld", (long)iv);
        break;
    case ST_GPIO:
        if (iv < 0)
            jputs(b, "null");
        else
            jprintf(b, "%ld", (long)iv);
        break;
    default:
        format_value(idx, iv, sv, t, sizeof(t));
        jstr(b, t);
        break;
    }
}

static const char *type_name(setting_type_t t)
{
    static const char *names[] = {"bool", "int", "enum", "string", "ip4", "gpio", "secret"};
    return names[t];
}

size_t settings_schema_json(char *out, size_t n)
{
    jbuf_t b = {out, n, 0};
    out[0] = '\0';
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    jputs(&b, "{\"settings\":[");
    for (int i = 0; i < CFG_COUNT; i++)
    {
        const setting_def_t *d = &k_defs[i];
        if (i)
            jputs(&b, ",");
        jputs(&b, "{\"key\":");
        jstr(&b, d->key);
        jputs(&b, ",\"group\":");
        jstr(&b, d->group);
        jprintf(&b, ",\"type\":\"%s\",\"label\":", type_name(d->type));
        jstr(&b, d->label);
        if (d->help)
        {
            jputs(&b, ",\"help\":");
            jstr(&b, d->help);
        }
        jputs(&b, ",\"value\":");
        jvalue(&b, i, s_st_i[i], s_st_s[i]);
        if (d->type != ST_SECRET)
        {
            jputs(&b, ",\"default\":");
            jvalue(&b, i, d->idef, d->sdef);
            jputs(&b, ",\"active\":");
            jvalue(&b, i, g_cfg_i[i], (const char *)g_cfg_s[i]);
        }
        if (d->type == ST_INT || d->type == ST_STR || d->type == ST_SECRET)
            jprintf(&b, ",\"min\":%ld,\"max\":%ld", (long)d->min, (long)d->max);
        if (d->type == ST_ENUM)
        {
            jputs(&b, ",\"options\":[");
            char t[48];
            for (int o = 0; o <= d->max; o++)
            {
                enum_name(d->opts, o, t, sizeof(t));
                if (o)
                    jputs(&b, ",");
                jstr(&b, t);
            }
            jputs(&b, "]");
        }
        if (d->type == ST_GPIO)
        {
            jprintf(&b, ",\"optional\":%s,\"gpios\":[", d->min ? "true" : "false");
            bool first = true;
            for (int g = 0; g < 64; g++)
                if (settings_gpio_allowed(g))
                {
                    jprintf(&b, "%s%d", first ? "" : ",", g);
                    first = false;
                }
            jputs(&b, "]");
        }
        if (d->type == ST_IP4)
            jprintf(&b, ",\"optional\":%s", d->min ? "false" : "true");
        jprintf(&b, ",\"reboot\":%s,\"pending\":%s}", (d->flags & SF_REBOOT) ? "true" : "false",
                ((d->flags & SF_REBOOT) && differs_from_active(i)) ? "true" : "false");
    }
    bool rr = false;
    for (int i = 0; i < CFG_COUNT; i++)
        rr |= (k_defs[i].flags & SF_REBOOT) && differs_from_active(i);
    jprintf(&b, "],\"reboot_required\":%s,\"net_guard\":%s,\"net_guard_s\":%d}", rr ? "true" : "false",
            s_guard_armed ? "true" : "false", SETTINGS_NET_GUARD_S);
    xSemaphoreGive(s_mtx);
    return b.len;
}

size_t settings_export_json(char *out, size_t n)
{
    jbuf_t b = {out, n, 0};
    out[0] = '\0';
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    jputs(&b, "{");
    bool first = true;
    for (int i = 0; i < CFG_COUNT; i++)
    {
        if (k_defs[i].type == ST_SECRET || equals_default(i, s_st_i[i], s_st_s[i]))
            continue;
        jputs(&b, first ? "\n  " : ",\n  ");
        first = false;
        jstr(&b, k_defs[i].key);
        jputs(&b, ": ");
        jvalue(&b, i, s_st_i[i], s_st_s[i]);
    }
    jputs(&b, first ? "}\n" : "\n}\n");
    xSemaphoreGive(s_mtx);
    return b.len;
}

/* ── Flat JSON parser ───────────────────────────────────────────────────── */
static char *skip_ws(char *p)
{
    while (*p && isspace((unsigned char)*p))
        p++;
    return p;
}

/* Parses a JSON string at p ('"' expected), unescapes in place, returns the
 * position after the closing quote, *out = start of the unescaped text. */
static char *parse_jstr(char *p, const char **out)
{
    if (*p != '"')
        return NULL;
    char *w = ++p, *start = w;
    while (*p && *p != '"')
    {
        if (*p == '\\')
        {
            p++;
            switch (*p)
            {
            case 'n': *w++ = '\n'; break;
            case 't': *w++ = '\t'; break;
            case 'r': *w++ = '\r'; break;
            case 'b': *w++ = '\b'; break;
            case 'f': *w++ = '\f'; break;
            case 'u':
            {
                unsigned v = 0;
                for (int i = 1; i <= 4; i++)
                {
                    char c = p[i];
                    v <<= 4;
                    if (c >= '0' && c <= '9') v |= c - '0';
                    else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
                    else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
                    else return NULL;
                }
                p += 4;
                if (v < 0x80) *w++ = (char)v;
                else if (v < 0x800) { *w++ = (char)(0xC0 | (v >> 6)); *w++ = (char)(0x80 | (v & 0x3F)); }
                else { *w++ = (char)(0xE0 | (v >> 12)); *w++ = (char)(0x80 | ((v >> 6) & 0x3F)); *w++ = (char)(0x80 | (v & 0x3F)); }
                break;
            }
            case '\0': return NULL;
            default: *w++ = *p; break;
            }
            p++;
        }
        else
            *w++ = *p++;
    }
    if (*p != '"')
        return NULL;
    char *after = p + 1;
    *w = '\0';
    *out = start;
    return after;
}

int settings_parse_flat_json(char *buf, const char **keys, const char **vals, int max)
{
    char *p = skip_ws(buf);
    if (*p++ != '{')
        return -1;
    int n = 0;
    p = skip_ws(p);
    if (*p == '}')
        return 0;
    for (;;)
    {
        if (n >= max)
            return -1;
        p = skip_ws(p);
        p = parse_jstr(p, &keys[n]);
        if (!p)
            return -1;
        p = skip_ws(p);
        if (*p++ != ':')
            return -1;
        p = skip_ws(p);
        if (*p == '"')
        {
            p = parse_jstr(p, &vals[n]);
            if (!p)
                return -1;
        }
        else
        {
            /* bare token: number, true, false, null -> text (null -> "none") */
            char *s = p;
            while (*p && *p != ',' && *p != '}' && !isspace((unsigned char)*p))
                p++;
            if (p == s)
                return -1;
            char end = *p;
            *p = '\0';
            vals[n] = strcmp(s, "null") ? s : "none";
            if (end == ',' || end == '}')
            {
                n++;
                if (end == '}')
                    return n;
                p++;
                continue;
            }
            p++;
        }
        n++;
        p = skip_ws(p);
        if (*p == ',')
        {
            p++;
            continue;
        }
        if (*p == '}')
            return n;
        return -1;
    }
}

/* ── Auth ───────────────────────────────────────────────────────────────── */
#ifdef OTA_BASIC_AUTH_B64_FROM_FILE
static const char k_build_cred[] = OTA_BASIC_AUTH_B64_FROM_FILE;
#else
static const char k_build_cred[] = "";
#endif

bool settings_auth_configured(void)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    bool r = (s_st_s[CFG_AUTH_PASS] && s_st_s[CFG_AUTH_PASS][0]) || k_build_cred[0];
    xSemaphoreGive(s_mtx);
    return r;
}

static int b64_val(char c)
{
    const char *p = strchr(k_b64, c);
    return (c && p) ? (int)(p - k_b64) : -1;
}

void settings_auth_user(char *out, size_t n)
{
    out[0] = '\0';
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const char *b64 = (s_st_s[CFG_AUTH_PASS] && s_st_s[CFG_AUTH_PASS][0]) ? s_st_s[CFG_AUTH_PASS] : k_build_cred;
    size_t o = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (const char *p = b64; *p && *p != '=' && o + 1 < n; p++)
    {
        int v = b64_val(*p);
        if (v < 0)
            break;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            char c = (char)((acc >> bits) & 0xff);
            if (c == ':')
                break;
            out[o++] = c;
        }
    }
    out[o] = '\0';
    xSemaphoreGive(s_mtx);
}

bool settings_auth_check_userpass(const char *user, size_t ulen, const char *pass, size_t plen)
{
    char cred[200], b64[280];
    if (ulen + plen + 2 > sizeof(cred) || memchr(user, ':', ulen))
        return false;
    memcpy(cred, user, ulen);
    cred[ulen] = ':';
    memcpy(cred + ulen + 1, pass, plen);
    cred[ulen + 1 + plen] = '\0';
    b64_encode(cred, b64, sizeof(b64));
    bool ok = settings_auth_check(b64);
    memset(cred, 0, sizeof(cred));
    return ok;
}

bool settings_auth_check(const char *b64)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    const char *want = (s_st_s[CFG_AUTH_PASS] && s_st_s[CFG_AUTH_PASS][0]) ? s_st_s[CFG_AUTH_PASS] : k_build_cred;
    size_t la = strlen(want), lb = strlen(b64);
    int diff = (la != lb) || la == 0;
    for (size_t i = 0; i < la && i < lb; i++) /* constant time for equal lengths */
        diff |= (unsigned char)want[i] ^ (unsigned char)b64[i];
    xSemaphoreGive(s_mtx);
    return diff == 0;
}
