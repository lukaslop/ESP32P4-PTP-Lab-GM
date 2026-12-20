/* ============================================================================
 *  access.c  --  see access.h
 * ============================================================================ */
#include "access.h"
#include "settings.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "lwip/ip4_addr.h"
#include "lwip/ip6_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"

static const char *TAG = "ACCESS";

#define ACL_MAX 16
#define ROUTES_MAX 8

typedef struct
{
    uint8_t v6;    /* 0 IPv4, 1 IPv6 */
    uint8_t plen;  /* prefix length */
    uint8_t a[16]; /* address, network order (IPv4 in a[0..3]) */
} pfx_t;

typedef struct
{
    pfx_t dst;
    ip4_addr_t gw4;
    ip6_addr_t gw6;
} route_t;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static pfx_t s_allow[ACL_MAX], s_deny[ACL_MAX];
static int s_nallow, s_ndeny;
static route_t s_routes[ROUTES_MAX];
static int s_nroutes;
static volatile uint32_t s_refused;

/* "a.b.c.d[/n]" or "v6[/n]" -> prefix; false on syntax error */
static bool parse_pfx(const char *s, pfx_t *p)
{
    char buf[64];
    size_t l = strlen(s);
    if (l == 0 || l >= sizeof(buf))
        return false;
    memcpy(buf, s, l + 1);
    char *slash = strchr(buf, '/');
    int plen = -1;
    if (slash)
    {
        *slash = '\0';
        char *e;
        plen = strtol(slash + 1, &e, 10);
        if (*e || e == slash + 1)
            return false;
    }
    memset(p, 0, sizeof(*p));
    ip4_addr_t a4;
    ip6_addr_t a6;
    if (ip4addr_aton(buf, &a4) && strchr(buf, '.') && !strchr(buf, ':'))
    {
        if (plen < 0)
            plen = 32;
        if (plen > 32)
            return false;
        p->v6 = 0;
        memcpy(p->a, &a4.addr, 4);
    }
    else if (ip6addr_aton(buf, &a6))
    {
        if (plen < 0)
            plen = 128;
        if (plen > 128)
            return false;
        p->v6 = 1;
        memcpy(p->a, a6.addr, 16);
    }
    else
        return false;
    p->plen = (uint8_t)plen;
    return true;
}

static bool pfx_match(const pfx_t *p, bool v6, const uint8_t *a)
{
    if (p->v6 != v6)
        return false;
    int bits = p->plen;
    for (int i = 0; bits > 0; i++, bits -= 8)
    {
        uint8_t m = bits >= 8 ? 0xFF : (uint8_t)(0xFF << (8 - bits));
        if ((a[i] & m) != (p->a[i] & m))
            return false;
    }
    return true;
}

/* Split a comma/space separated list; calls fn for each item. */
static bool for_each_item(const char *text, bool (*fn)(const char *item, void *ctx), void *ctx)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", text ? text : "");
    char *save = NULL;
    for (char *t = strtok_r(buf, ",;\n", &save); t; t = strtok_r(NULL, ",;\n", &save))
    {
        while (isspace((unsigned char)*t))
            t++;
        char *e = t + strlen(t);
        while (e > t && isspace((unsigned char)e[-1]))
            *--e = '\0';
        if (*t && !fn(t, ctx))
            return false;
    }
    return true;
}

typedef struct
{
    pfx_t *out;
    int n, max;
    const char *bad;
    char badbuf[64];
} list_ctx_t;

static bool add_pfx(const char *item, void *vctx)
{
    list_ctx_t *c = vctx;
    pfx_t p;
    if (!parse_pfx(item, &p))
    {
        snprintf(c->badbuf, sizeof(c->badbuf), "%s", item);
        c->bad = c->badbuf;
        return false;
    }
    if (c->n >= c->max)
    {
        c->bad = "too many entries";
        return false;
    }
    if (c->out)
        c->out[c->n] = p;
    c->n++;
    return true;
}

static int parse_list(const char *text, pfx_t *out, int max, const char **bad, char *badbuf, size_t bl)
{
    list_ctx_t c = {.out = out, .max = max};
    if (!for_each_item(text, add_pfx, &c))
    {
        if (bad)
        {
            snprintf(badbuf, bl, "%s", c.bad);
            *bad = badbuf;
        }
        return -1;
    }
    return c.n;
}

typedef struct
{
    route_t *out;
    int n;
    char bad[160];
} route_ctx_t;

static bool add_route(const char *item, void *vctx)
{
    route_ctx_t *c = vctx;
    char dst[64], via[8], gw[64];
    route_t r;
    memset(&r, 0, sizeof(r));
    if (sscanf(item, "%63s %7s %63s", dst, via, gw) != 3 || strcasecmp(via, "via") || !parse_pfx(dst, &r.dst))
        goto bad;
    if (!r.dst.v6 ? !ip4addr_aton(gw, &r.gw4) || strchr(gw, ':') : !ip6addr_aton(gw, &r.gw6))
        goto bad;
    if (c->n >= ROUTES_MAX)
    {
        snprintf(c->bad, sizeof(c->bad), "at most %d routes", ROUTES_MAX);
        return false;
    }
    if (c->out)
        c->out[c->n] = r;
    c->n++;
    return true;
bad:
    snprintf(c->bad, sizeof(c->bad), "'%s' (expected <prefix> via <gateway>, same IP version)", item);
    return false;
}

bool access_check_list(const char *text, char *err, size_t errlen)
{
    const char *bad = NULL;
    char bb[64];
    if (parse_list(text, NULL, ACL_MAX, &bad, bb, sizeof(bb)) < 0)
    {
        snprintf(err, errlen, "not an address or prefix: %s", bad ? bad : "?");
        return false;
    }
    return true;
}

bool access_check_routes(const char *text, char *err, size_t errlen)
{
    route_ctx_t c = {0};
    if (!for_each_item(text, add_route, &c))
    {
        snprintf(err, errlen, "route %s", c.bad);
        return false;
    }
    return true;
}

void access_reload(void)
{
    pfx_t allow[ACL_MAX], deny[ACL_MAX];
    route_t routes[ROUTES_MAX];
    int na = parse_list(CFG_S(ACL_ALLOW), allow, ACL_MAX, NULL, NULL, 0);
    int nd = parse_list(CFG_S(ACL_DENY), deny, ACL_MAX, NULL, NULL, 0);
    route_ctx_t rc = {.out = routes};
    if (!for_each_item(CFG_S(NET_ROUTES), add_route, &rc))
        rc.n = 0;
    portENTER_CRITICAL(&s_lock);
    s_nallow = na > 0 ? na : 0;
    s_ndeny = nd > 0 ? nd : 0;
    memcpy(s_allow, allow, sizeof(pfx_t) * s_nallow);
    memcpy(s_deny, deny, sizeof(pfx_t) * s_ndeny);
    s_nroutes = rc.n;
    memcpy(s_routes, routes, sizeof(route_t) * rc.n);
    portEXIT_CRITICAL(&s_lock);
    if (s_nallow || s_ndeny || s_nroutes)
        ESP_LOGI(TAG, "ACL: %d allow, %d deny entries; %d static routes", s_nallow, s_ndeny, s_nroutes);
}

/* client address -> (v6, 16 bytes); IPv4-mapped IPv6 counts as IPv4 */
static bool sa_addr(const struct sockaddr *sa, bool *v6, uint8_t a[16])
{
    if (!sa)
        return false;
    if (sa->sa_family == AF_INET)
    {
        *v6 = false;
        memcpy(a, &((const struct sockaddr_in *)sa)->sin_addr.s_addr, 4);
        return true;
    }
    if (sa->sa_family == AF_INET6)
    {
        const uint8_t *b = ((const struct sockaddr_in6 *)sa)->sin6_addr.s6_addr;
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (!memcmp(b, mapped, 12))
        {
            *v6 = false;
            memcpy(a, b + 12, 4);
        }
        else
        {
            *v6 = true;
            memcpy(a, b, 16);
        }
        return true;
    }
    return false;
}

static bool permit(const pfx_t *allow, int na, const pfx_t *deny, int nd, bool v6, const uint8_t *a)
{
    for (int i = 0; i < nd; i++)
        if (pfx_match(&deny[i], v6, a))
            return false;
    if (na == 0)
        return true;
    for (int i = 0; i < na; i++)
        if (pfx_match(&allow[i], v6, a))
            return true;
    return false;
}

static bool permit_locked(bool v6, const uint8_t *a)
{
    portENTER_CRITICAL(&s_lock);
    bool ok = permit(s_allow, s_nallow, s_deny, s_ndeny, v6, a);
    portEXIT_CRITICAL(&s_lock);
    if (!ok)
        s_refused++;
    return ok;
}

bool acl_active(void) { return s_nallow || s_ndeny; }

/* Unicast service ports the ACL covers */
static bool service_port(uint8_t proto, uint16_t port)
{
    if (proto == 6) /* TCP: SSH, HTTP, HTTPS */
        return port == 22 || port == 80 || port == 443;
    if (proto == 17) /* UDP: NTP, PTP event/general (G.8275.2) */
        return port == 123 || port == 319 || port == 320;
    return false;
}

/* lwIP IPv4 input (tcpip thread). Non-zero: packet eaten. */
int app_ip4_input(struct pbuf *p, struct netif *inp)
{
    (void)inp;
    if (!s_nallow && !s_ndeny)
        return 0;
    const uint8_t *b = p->payload;
    if (p->len < 20 || (b[0] >> 4) != 4)
        return 0;
    int ihl = (b[0] & 0x0F) * 4;
    if (b[16] >= 224 || (b[16] == 255) || p->len < ihl + 4)
        return 0; /* multicast/broadcast, or no transport header here */
    if (((b[6] & 0x1F) << 8 | b[7]) != 0)
        return 0; /* non-first fragment: useless without the first one */
    uint16_t dport = (uint16_t)(b[ihl + 2] << 8 | b[ihl + 3]);
    if (!service_port(b[9], dport) || permit_locked(false, b + 12))
        return 0;
    pbuf_free(p);
    return 1;
}

/* lwIP IPv6 input (CONFIG_LWIP_HOOK_IP6_INPUT_CUSTOM). Also keeps IDF's
 * default check: no link-local address yet -> drop everything. */
int lwip_hook_ip6_input(struct pbuf *p, struct netif *inp)
{
    if (ip6_addr_isany(ip_2_ip6(&inp->ip6_addr[0])))
    {
        pbuf_free(p);
        return 1;
    }
    if (!s_nallow && !s_ndeny)
        return 0;
    const uint8_t *b = p->payload;
    if (p->len < 40 || b[24] == 0xFF) /* multicast destination */
        return 0;
    uint8_t nh = b[6];
    int off = 40;
    for (int guard = 0; guard < 8; guard++)
    {
        if (nh == 0 || nh == 43 || nh == 60) /* hop-by-hop, routing, dest options */
        {
            if (p->len < off + 2)
                return 0;
            uint8_t n2 = b[off];
            off += (b[off + 1] + 1) * 8;
            nh = n2;
        }
        else if (nh == 44) /* fragment */
        {
            if (p->len < off + 8)
                return 0;
            if (((b[off + 2] << 8 | b[off + 3]) & 0xFFF8) != 0)
                return 0; /* non-first fragment */
            nh = b[off];
            off += 8;
        }
        else
            break;
    }
    if (p->len < off + 4)
        return 0;
    uint16_t dport = (uint16_t)(b[off + 2] << 8 | b[off + 3]);
    if (!service_port(nh, dport))
        return 0;
    static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    bool ok = memcmp(b + 8, mapped, 12) ? permit_locked(true, b + 8) : permit_locked(false, b + 20);
    if (ok)
        return 0;
    pbuf_free(p);
    return 1;
}

bool acl_would_permit(const char *allow, const char *deny, const struct sockaddr *sa)
{
    bool v6;
    uint8_t a[16];
    if (!sa_addr(sa, &v6, a))
        return true;
    pfx_t al[ACL_MAX], de[ACL_MAX];
    int na = parse_list(allow, al, ACL_MAX, NULL, NULL, 0);
    int nd = parse_list(deny, de, ACL_MAX, NULL, NULL, 0);
    return permit(al, na > 0 ? na : 0, de, nd > 0 ? nd : 0, v6, a);
}

uint32_t acl_refused(void) { return s_refused; }

/* ── routing hooks (lwIP tcpip thread) ──────────────────────────────────── */
const struct ip4_addr *app_etharp_get_gw(struct netif *netif, const struct ip4_addr *dest)
{
    (void)netif;
    const ip4_addr_t *gw = NULL;
    int best = -1;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < s_nroutes; i++)
        if (!s_routes[i].dst.v6 && s_routes[i].dst.plen > best &&
            pfx_match(&s_routes[i].dst, false, (const uint8_t *)&dest->addr))
        {
            best = s_routes[i].dst.plen;
            gw = &s_routes[i].gw4;
        }
    portEXIT_CRITICAL(&s_lock);
    return gw;
}

const struct ip6_addr *access_route6(const struct ip6_addr *dest)
{
    const ip6_addr_t *gw = NULL;
    int best = -1;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < s_nroutes; i++)
        if (s_routes[i].dst.v6 && s_routes[i].dst.plen > best &&
            pfx_match(&s_routes[i].dst, true, (const uint8_t *)dest->addr))
        {
            best = s_routes[i].dst.plen;
            gw = &s_routes[i].gw6;
        }
    portEXIT_CRITICAL(&s_lock);
    return gw;
}
