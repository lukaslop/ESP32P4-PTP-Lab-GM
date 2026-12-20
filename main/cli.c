/* ============================================================================
 *  cli.c  --  command dispatcher, generic commands, serial console REPL
 * ============================================================================ */
#include "cli.h"
#include "settings.h"
#include "lwip/sockets.h"

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_console.h"
#include "esp_stdio_cli_config.h"

static const char *TAG = "CLI";

#define CLI_MAX_CMDS 48
#define CLI_MAX_ARGS 24

static const cli_cmd_t *s_cmds[CLI_MAX_CMDS];
static size_t s_ncmds;

void cli_register(const cli_cmd_t *cmds, size_t n)
{
    for (size_t i = 0; i < n && s_ncmds < CLI_MAX_CMDS; i++)
        s_cmds[s_ncmds++] = &cmds[i];
}

void cli_puts(cli_session_t *s, const char *str)
{
    /* \n -> \r\n for terminals (SSH sessions have no line discipline) */
    const char *p = str;
    while (*p)
    {
        const char *nl = strchr(p, '\n');
        if (!nl)
        {
            s->write(s, p, strlen(p));
            break;
        }
        if (nl > p)
            s->write(s, p, nl - p);
        s->write(s, "\r\n", 2);
        p = nl + 1;
    }
}

void cli_printf(cli_session_t *s, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < (int)sizeof(buf))
    {
        cli_puts(s, buf);
        return;
    }
    char *big = malloc(n + 1);
    if (!big)
        return;
    va_start(ap, fmt);
    vsnprintf(big, n + 1, fmt, ap);
    va_end(ap);
    cli_puts(s, big);
    free(big);
}

/* Shell-like split: whitespace separates, '...' and "..." group, \ escapes.
 * In place. Returns argc. */
static int split_args(char *line, char **argv, int max)
{
    int argc = 0;
    char *r = line, *w = line;
    while (*r)
    {
        while (isspace((unsigned char)*r))
            r++;
        if (!*r)
            break;
        if (argc >= max)
            break;
        argv[argc++] = w;
        char q = 0;
        while (*r && (q || !isspace((unsigned char)*r)))
        {
            if (!q && (*r == '"' || *r == '\''))
                q = *r++;
            else if (q && *r == q)
            {
                q = 0;
                r++;
            }
            else if (*r == '\\' && r[1] && q != '\'')
            {
                r++;
                *w++ = *r++;
            }
            else
                *w++ = *r++;
        }
        if (*r)
            r++;
        *w++ = '\0';
    }
    return argc;
}

static const cli_cmd_t *find_cmd(const char *name)
{
    for (size_t i = 0; i < s_ncmds; i++)
        if (!strcmp(s_cmds[i]->name, name))
            return s_cmds[i];
    return NULL;
}

void cli_exec(cli_session_t *s, char *line)
{
    char *argv[CLI_MAX_ARGS];
    int argc = split_args(line, argv, CLI_MAX_ARGS);
    if (argc == 0)
        return;
    const cli_cmd_t *c = find_cmd(argv[0]);
    if (!c)
    {
        cli_printf(s, "unknown command '%s' (try 'help')\n", argv[0]);
        return;
    }
    c->fn(s, argc, argv);
}

void cli_banner(cli_session_t *s)
{
    cli_printf(s, "PTP grandmaster CLI. 'help' lists the commands.\n");
}

/* ── Generic commands ───────────────────────────────────────────────────── */
/* Print every form of one command, aligned: "  config set <key> <value>...   change ..." */
static void print_usage(cli_session_t *s, const cli_cmd_t *c)
{
    const char *p = c->usage;
    bool first = true;
    while (p && *p)
    {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        const char *tab = memchr(p, '\t', len);
        size_t alen = tab ? (size_t)(tab - p) : len;
        char form[64] = "";
        /* an empty argument field after the first line continues the
         * previous description */
        if (first || alen)
            snprintf(form, sizeof(form), "%s%s%.*s", c->name, alen ? " " : "", (int)alen, p);
        first = false;
        if (tab)
            cli_printf(s, "  %-38s %.*s\n", form, (int)(len - alen - 1), tab + 1);
        else
            cli_printf(s, "  %s\n", form);
        p = nl ? nl + 1 : NULL;
    }
}

/* Overview order; commands not listed here follow at the end. */
static const char *const k_help_order[] = {"status", "gnss", "ptp", "holdover", "net", "acl", "sys", "config", "ssh",
                                           "log",    "reboot", "help", "exit"};

static bool help_listed(const char *name)
{
    for (size_t i = 0; i < sizeof(k_help_order) / sizeof(k_help_order[0]); i++)
        if (!strcmp(k_help_order[i], name))
            return true;
    return false;
}

static int cmd_help(cli_session_t *s, int argc, char **argv)
{
    if (argc > 1)
    {
        const cli_cmd_t *c = find_cmd(argv[1]);
        if (!c)
        {
            cli_printf(s, "unknown command '%s'\n", argv[1]);
            return 1;
        }
        print_usage(s, c);
        return 0;
    }
    cli_printf(s, "Commands (values with spaces in quotes, 'help <command>' for one command):\n");
    for (size_t i = 0; i < sizeof(k_help_order) / sizeof(k_help_order[0]); i++)
    {
        const cli_cmd_t *c = find_cmd(k_help_order[i]);
        if (!c || (!s->remote && !strcmp(c->name, "exit")))
            continue;
        print_usage(s, c);
    }
    for (size_t i = 0; i < s_ncmds; i++)
        if (!help_listed(s_cmds[i]->name))
            print_usage(s, s_cmds[i]);
    return 0;
}

static int cmd_exit(cli_session_t *s, int argc, char **argv)
{
    s->exit = true;
    return 0;
}

static void print_setting(cli_session_t *s, int i, bool verbose)
{
    char v[160];
    settings_get(i, v, sizeof(v));
    if (!verbose)
    {
        cli_printf(s, "  %-24s %s\n", settings_key(i), v[0] ? v : "\"\"");
        return;
    }
    /* full details from the schema of that one key */
    cli_printf(s, "%s = %s\n", settings_key(i), v[0] ? v : "\"\"");
}

/* The SSH client's address (origin "ssh <ip>") for the ACL lockout check;
 * NULL on the serial console. */
const struct sockaddr *cli_peer_sa(cli_session_t *s, struct sockaddr_storage *ssp)
{
    struct sockaddr_storage *const ss_ = ssp;
#define ss (*ss_)
    if (!s->remote || !s->origin || strncmp(s->origin, "ssh ", 4))
        return NULL;
    memset(&ss, 0, sizeof(ss));
    struct sockaddr_in *a4 = (struct sockaddr_in *)&ss;
    struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&ss;
    if (inet_pton(AF_INET, s->origin + 4, &a4->sin_addr) == 1)
        a4->sin_family = AF_INET;
    else if (inet_pton(AF_INET6, s->origin + 4, &a6->sin6_addr) == 1)
        a6->sin6_family = AF_INET6;
    else
        return NULL;
    return (struct sockaddr *)&ss;
#undef ss
}
#define cli_peer(s) cli_peer_sa(s, &(struct sockaddr_storage){0})

static int cmd_config(cli_session_t *s, int argc, char **argv)
{
    char err[200];
    const char *sub = argc > 1 ? argv[1] : "";

    if (argc == 1 || (argc == 2 && strcmp(sub, "export") && strcmp(sub, "list") && strcmp(sub, "help") &&
                      strcmp(sub, "set") && strcmp(sub, "get") && strcmp(sub, "reset") && strcmp(sub, "import")))
    {
        /* config [<group or key prefix>] */
        const char *pfx = argc > 1 ? sub : "";
        size_t pl = strlen(pfx);
        int shown = 0;
        for (int i = 0; i < settings_count(); i++)
        {
            const char *k = settings_key(i);
            if (pl && strncmp(k, pfx, pl) != 0)
                continue;
            print_setting(s, i, false);
            shown++;
        }
        if (!shown)
            cli_printf(s, "no setting matches '%s'\n", pfx);
        else if (settings_reboot_required())
            cli_printf(s, "(saved changes are waiting for a reboot)\n");
        return 0;
    }
    if (!strcmp(sub, "list"))
    {
        for (int i = 0; i < settings_count(); i++)
            print_setting(s, i, false);
        return 0;
    }
    if (!strcmp(sub, "get"))
    {
        if (argc < 3)
        {
            cli_printf(s, "usage: config get <key>...\n");
            return 1;
        }
        for (int a = 2; a < argc; a++)
        {
            int i = settings_find(argv[a]);
            if (i < 0)
                cli_printf(s, "unknown setting '%s'\n", argv[a]);
            else
                print_setting(s, i, true);
        }
        return 0;
    }
    if (!strcmp(sub, "set"))
    {
        if (argc < 4 || (argc - 2) % 2)
        {
            cli_printf(s, "usage: config set <key> <value> [<key> <value>...]\n");
            return 1;
        }
        int n = (argc - 2) / 2;
        const char *keys[CLI_MAX_ARGS], *vals[CLI_MAX_ARGS];
        for (int k = 0; k < n; k++)
        {
            keys[k] = argv[2 + 2 * k];
            vals[k] = argv[3 + 2 * k];
        }
        if (settings_set_batch_from(keys, vals, n, cli_peer(s), err, sizeof(err)) != ESP_OK)
        {
            cli_printf(s, "not saved: %s\n", err);
            return 1;
        }
        ESP_LOGW(TAG, "%s: %d setting(s) changed", s->origin, n);
        cli_printf(s, "saved.%s\n", settings_reboot_required() ? " Some changes take effect after 'reboot'." : "");
        for (int k = 0; k < n; k++)
            if (!strncmp(keys[k], "net.", 4))
            {
                cli_printf(s, "network settings changed: after the reboot the unit must be reached (web page or "
                              "SSH) within %d minutes, otherwise it restores the previous ones.\n",
                           SETTINGS_NET_GUARD_S / 60);
                break;
            }
        return 0;
    }
    if (!strcmp(sub, "reset"))
    {
        if (argc != 3)
        {
            cli_printf(s, "usage: config reset <key>|all\n");
            return 1;
        }
        esp_err_t e = settings_reset(strcmp(argv[2], "all") ? argv[2] : NULL);
        if (e != ESP_OK)
        {
            cli_printf(s, "unknown setting '%s'\n", argv[2]);
            return 1;
        }
        ESP_LOGW(TAG, "%s: config reset %s", s->origin, argv[2]);
        cli_printf(s, "reset.%s\n", settings_reboot_required() ? " Some changes take effect after 'reboot'." : "");
        return 0;
    }
    if (!strcmp(sub, "export"))
    {
        size_t cap = 12288;
        char *buf = malloc(cap);
        if (!buf)
            return 1;
        extern size_t cli_export_json(char *out, size_t n);
        size_t len = cli_export_json(buf, cap);
        if (len < cap)
            cli_puts(s, buf);
        free(buf);
        return 0;
    }
    if (!strcmp(sub, "import"))
    {
        /* config import {"key":value,...}   (the JSON may be split across
         * arguments by the tokenizer, so join them back) */
        if (argc < 3)
        {
            cli_printf(s, "usage: config import '{\"key\": value, ...}'\n");
            return 1;
        }
        size_t len = 0;
        for (int a = 2; a < argc; a++)
            len += strlen(argv[a]) + 1;
        char *json = malloc(len + 1);
        if (!json)
            return 1;
        json[0] = '\0';
        for (int a = 2; a < argc; a++)
        {
            strcat(json, argv[a]);
            strcat(json, " ");
        }
        const char *keys[64], *vals[64];
        int n = settings_parse_flat_json(json, keys, vals, 64);
        for (int i = 0; n > 0 && i < n; i++)
            if (!strcmp(keys[i], "ssh.authorized_keys"))
            {
                extern int cli_ssh_keys_import(const char *text, char *err, size_t errlen);
                int a = cli_ssh_keys_import(vals[i], err, sizeof(err));
                if (a < 0)
                    cli_printf(s, "SSH keys not imported: %s\n", err);
                else if (a > 0)
                    cli_printf(s, "%d SSH key(s) added\n", a);
                keys[i] = keys[n - 1];
                vals[i] = vals[n - 1];
                n--;
                i--;
            }
        if (n < 0)
            cli_printf(s, "not a flat JSON object\n");
        else if (settings_set_batch_from(keys, vals, n, cli_peer(s), err, sizeof(err)) != ESP_OK)
            cli_printf(s, "not imported: %s\n", err);
        else
            cli_printf(s, "imported %d setting(s).%s\n", n,
                       settings_reboot_required() ? " Some take effect after 'reboot'." : "");
        free(json);
        return 0;
    }
    cli_printf(s, "unknown subcommand, see 'help config'\n");
    return 1;
}

static const char *k_levels[] = {"none", "error", "warn", "info", "debug", "verbose"};

static int level_from_name(const char *n)
{
    for (int i = 0; i < 6; i++)
        if (!strcasecmp(n, k_levels[i]))
            return i;
    return -1;
}

/* Global log level; OTA progress always stays visible (info). */
static void log_level_all(esp_log_level_t l)
{
    esp_log_level_set("*", l);
    esp_log_level_set("OTA", l > ESP_LOG_INFO ? l : ESP_LOG_INFO);
}

void cli_apply_log_level(void)
{
    log_level_all((esp_log_level_t)CFG_I(LOG_LEVEL));
}

/* ── Log ring buffer ────────────────────────────────────────────────────── *
 * The ESP-IDF log output function is wrapped: every line still goes to the
 * serial console and is also copied into s_ring. Positions are byte counts
 * since boot, so a reader can tell when it was overtaken. */
#define LOG_RING_SIZE 8192
static char s_ring[LOG_RING_SIZE];
static uint32_t s_ring_head; /* bytes ever written */
static portMUX_TYPE s_ring_lock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_log_out;
/* Formatting buffer: static (not on the stack of whatever task logs, some
 * system tasks have little headroom), guarded by a mutex. */
static char s_cap_buf[200];
static SemaphoreHandle_t s_cap_mtx;

static int log_capture(const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    int r = s_log_out ? s_log_out(fmt, ap) : vprintf(fmt, ap);
    /* Busy (another task is logging right now): the line still reached the
     * console, it just isn't kept for 'log show'. Never block the logger. */
    if (s_cap_mtx && xSemaphoreTake(s_cap_mtx, pdMS_TO_TICKS(5)) == pdTRUE)
    {
        int n = vsnprintf(s_cap_buf, sizeof(s_cap_buf), fmt, ap2);
        if (n > (int)sizeof(s_cap_buf) - 1)
        {
            n = sizeof(s_cap_buf) - 1;
            s_cap_buf[n - 1] = '\n'; /* cut long lines, keep the line structure */
        }
        if (n > 0)
        {
            portENTER_CRITICAL(&s_ring_lock);
            for (int i = 0; i < n; i++)
                s_ring[(s_ring_head + i) % LOG_RING_SIZE] = s_cap_buf[i];
            s_ring_head += n;
            portEXIT_CRITICAL(&s_ring_lock);
        }
        xSemaphoreGive(s_cap_mtx);
    }
    va_end(ap2);
    return r;
}

void cli_log_capture_start(void)
{
    if (s_log_out)
        return;
    s_cap_mtx = xSemaphoreCreateMutex();
    s_log_out = esp_log_set_vprintf(log_capture);
}

/* Copy up to n-1 bytes from *pos on, NUL-terminate. *lost = bytes that were
 * overwritten before they could be read. */
static size_t ring_read(uint32_t *pos, char *out, size_t n, uint32_t *lost)
{
    size_t got = 0;
    *lost = 0;
    portENTER_CRITICAL(&s_ring_lock);
    uint32_t head = s_ring_head;
    if (head - *pos > LOG_RING_SIZE)
    {
        *lost = head - *pos - LOG_RING_SIZE;
        *pos = head - LOG_RING_SIZE;
    }
    while (*pos != head && got < n - 1)
        out[got++] = s_ring[(*pos)++ % LOG_RING_SIZE];
    portEXIT_CRITICAL(&s_ring_lock);
    out[got] = '\0';
    return got;
}

size_t cli_log_read(uint32_t *pos, char *out, size_t n, uint32_t *lost)
{
    if (*pos == 0 && s_ring_head > LOG_RING_SIZE)
        *pos = s_ring_head - LOG_RING_SIZE;
    return ring_read(pos, out, n, lost);
}

uint32_t cli_log_head(void)
{
    portENTER_CRITICAL(&s_ring_lock);
    uint32_t h = s_ring_head;
    portEXIT_CRITICAL(&s_ring_lock);
    return h;
}

static int s_tmp_level = -1; /* temporary level from the web log page, -1 none */

bool cli_log_set_level(int level)
{
    if (level < 0)
    {
        s_tmp_level = -1;
        cli_apply_log_level();
        return true;
    }
    if (level > CONFIG_LOG_MAXIMUM_LEVEL)
        return false;
    s_tmp_level = level;
    log_level_all((esp_log_level_t)level);
    return true;
}

const char *cli_log_level_name(int level)
{
    return (level >= 0 && level < 6) ? k_levels[level] : "?";
}

static int cmd_log(cli_session_t *s, int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "show"))
    {
        uint32_t pos = s_ring_head > LOG_RING_SIZE ? s_ring_head - LOG_RING_SIZE : 0, lost;
        char buf[256];
        bool first = pos > 0;
        size_t n;
        while ((n = ring_read(&pos, buf, sizeof(buf), &lost)) > 0)
        {
            char *p = buf;
            if (first) /* the oldest line in the ring is usually cut: skip it */
            {
                char *nl = strchr(p, '\n');
                if (!nl)
                    continue;
                p = nl + 1;
                first = false;
            }
            cli_puts(s, p);
        }
        if (s_ring_head == 0)
            cli_printf(s, "(no log lines since boot at the current level; try 'log follow info')\n");
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "follow"))
    {
        if (!s->poll_input)
        {
            cli_printf(s, "the log already appears on this console\n");
            return 1;
        }
        int lvl = -1;
        if (argc > 2)
        {
            lvl = level_from_name(argv[2]);
            if (lvl < 0 || lvl > CONFIG_LOG_MAXIMUM_LEVEL)
            {
                cli_printf(s, "levels: none, error, warn, info\n");
                return 1;
            }
            log_level_all((esp_log_level_t)lvl);
        }
        cli_printf(s, "following the log at level %s, any key ends\n",
                   k_levels[lvl >= 0 ? lvl : CFG_I(LOG_LEVEL)]);
        portENTER_CRITICAL(&s_ring_lock);
        uint32_t pos = s_ring_head, lost;
        portEXIT_CRITICAL(&s_ring_lock);
        char buf[512];
        for (;;)
        {
            size_t n = ring_read(&pos, buf, sizeof(buf), &lost);
            if (lost)
                cli_printf(s, "[... %u bytes of log skipped ...]\n", (unsigned)lost);
            if (n)
                cli_puts(s, buf);
            /* short poll while lines are pending, otherwise wait a little */
            int c = s->poll_input(s, n ? 10 : 100);
            if (c == -2 || c >= 0)
                break;
        }
        if (lvl >= 0)
            cli_apply_log_level(); /* back to log.level */
        cli_printf(s, "\n");
        return 0;
    }
    if (argc == 1)
    {
        cli_printf(s, "log level: %s (setting log.level). Logs go to the serial console and\n"
                      "into a RAM buffer: 'log show' (recent lines), 'log follow [<level>]' (live).\n",
                   k_levels[CFG_I(LOG_LEVEL)]);
        return 0;
    }
    int l = level_from_name(argv[1]);
    if (l < 0 || l > CONFIG_LOG_MAXIMUM_LEVEL)
    {
        cli_printf(s, "levels: none, error, warn, info%s\n", CONFIG_LOG_MAXIMUM_LEVEL >= 4 ? ", debug" : "");
        return 1;
    }
    const char *tag = argc > 2 ? argv[2] : "*";
    esp_log_level_set(tag, (esp_log_level_t)l);
    cli_printf(s, "log level %s for %s until reboot (persistent: config set log.level %s)\n", k_levels[l],
               tag, k_levels[l]);
    return 0;
}

static const cli_cmd_t k_generic_cmds[] = {
    {"help",
     "\tthis overview\n"
     "<command>\tonly that command",
     cmd_help},
    {"config",
     "\tlist all settings with their values\n"
     "<prefix>\tsettings starting with <prefix>, e.g. 'config net.'\n"
     "get <key>...\tshow single settings\n"
     "set <key> <value>...\tchange settings (several key/value pairs at once)\n"
     "reset <key>\tone setting back to its default\n"
     "reset all\tall settings back to the defaults\n"
     "export\tchanged settings as JSON\n"
     "import '<json>'\tapply settings from JSON (format of config export)",
     cmd_config},
    {"log",
     "\tshow the console log level\n"
     "<level> [<tag>]\tset it until reboot: none, error, warn, info\n"
     "\t(permanently: config set log.level <level>)\n"
     "show\trecent log lines (last 8 KB since boot)\n"
     "follow [<level>]\tshow new log lines live until a key is pressed (SSH);\n"
     "\twith a level only while following, e.g. 'log follow info'",
     cmd_log},
    {"exit", "\tend the SSH session (also Ctrl-D)", cmd_exit},
};

__attribute__((constructor)) static void cli_register_generic(void)
{
    cli_register(k_generic_cmds, sizeof(k_generic_cmds) / sizeof(k_generic_cmds[0]));
}

/* ── Serial console (no login: physical access) ─────────────────────────── */
static void serial_write(cli_session_t *s, const char *data, size_t len)
{
    fwrite(data, 1, len, stdout);
}

static cli_session_t s_serial = {.write = serial_write, .origin = "serial", .remote = false};

/* esp_console splits the line itself; every command goes through this one
 * function and is dispatched by name. */
static int serial_dispatch(int argc, char **argv)
{
    const cli_cmd_t *c = find_cmd(argv[0]);
    if (!c)
        return 1;
    int r = c->fn(&s_serial, argc, argv);
    fflush(stdout);
    return r;
}

void cli_serial_start(void)
{
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t rc = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    rc.prompt = "ptp> ";
    rc.task_stack_size = 6144;
    rc.task_priority = 2;
    rc.max_cmdline_length = 512;
    esp_console_dev_uart_config_t uc = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    esp_err_t e = esp_console_new_repl_uart(&uc, &rc, &repl);
    if (e != ESP_OK)
    {
        ESP_LOGE(TAG, "serial console: %s", esp_err_to_name(e));
        return;
    }
    for (size_t i = 0; i < s_ncmds; i++)
    {
        if (!strcmp(s_cmds[i]->name, "exit"))
            continue;
        /* esp_console's own help isn't used (ours is 'help'); it only needs a
         * non-NULL hint */
        const esp_console_cmd_t ec = {.command = s_cmds[i]->name, .help = "", .func = serial_dispatch};
        esp_console_cmd_register(&ec);
    }
    e = esp_console_start_repl(repl);
    if (e != ESP_OK)
        ESP_LOGE(TAG, "serial console start: %s", esp_err_to_name(e));
}
