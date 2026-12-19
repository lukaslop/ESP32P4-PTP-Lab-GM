/* ============================================================================
 *  netsvc.c  --  IPv6 and mDNS, see netsvc.h
 * ============================================================================ */
#include "netsvc.h"
#include "settings.h"

#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "mdns.h"
#include "lwip/netif.h"
#include "esp_netif_net_stack.h"
#include "lwip/ip6_addr.h"
#include "lwip/inet.h"
#include "access.h"
#include "lwip/tcpip.h"
#include "lwip/priv/nd6_priv.h"

static const char *TAG = "NET6";

/* static IPv6 routing state for the lwIP gateway hook (set at link-up) */
static volatile bool s_static_gw;
static ip6_addr_t s_gw6, s_pfx6;
static int s_plen = 64;

static bool parse6(const char *s, ip6_addr_t *a)
{
    return s && *s && ip6addr_aton(s, a);
}

static bool in_prefix(const ip6_addr_t *a, const ip6_addr_t *p, int plen)
{
    for (int w = 0; w < 4 && plen > 0; w++, plen -= 32)
    {
        uint32_t m = plen >= 32 ? 0xFFFFFFFFu : htonl(~(0xFFFFFFFFu >> plen));
        if ((a->addr[w] & m) != (p->addr[w] & m))
            return false;
    }
    return true;
}

/* lwIP: next hop for an IPv6 destination. NULL = the normal neighbour
 * discovery (on-link / routers learned from RAs). */
const ip6_addr_t *lwip_hook_nd6_get_gw(struct netif *netif, const ip6_addr_t *dest)
{
    (void)netif;
    if (ip6_addr_islinklocal(dest) || ip6_addr_ismulticast(dest))
        return NULL;
    const ip6_addr_t *r = access_route6(dest); /* net.routes */
    if (r)
        return r;
    if (!s_static_gw || in_prefix(dest, &s_pfx6, s_plen))
        return NULL;
    return &s_gw6;
}

void netsvc_ipv6_link_up(esp_netif_t *netif)
{
    int mode = CFG_I(NET_IPV6); /* 0 auto, 1 static, 2 off */
    struct netif *nif = esp_netif_get_netif_impl(netif);
    if (mode == 2)
    {
        if (nif)
            netif_set_ip6_autoconfig_enabled(nif, 0);
        return;
    }
    esp_err_t e = esp_netif_create_ip6_linklocal(netif);
    if (e != ESP_OK && e != ESP_ERR_ESP_NETIF_IF_NOT_READY)
        ESP_LOGW(TAG, "link-local address: %s", esp_err_to_name(e));
    if (nif)
        netif_set_ip6_autoconfig_enabled(nif, mode == 0 ? 1 : 0);
    if (mode != 1)
        return;

    ip6_addr_t a;
    if (!parse6(CFG_S(NET_IPV6_ADDR), &a))
    {
        ESP_LOGE(TAG, "net.ipv6 static, but net.ipv6_addr '%s' is not an IPv6 address", CFG_S(NET_IPV6_ADDR));
        return;
    }
    esp_ip6_addr_t ea;
    memcpy(ea.addr, a.addr, sizeof(ea.addr));
    ea.zone = 0;
    e = esp_netif_add_ip6_address(netif, ea, true);
    if (e != ESP_OK)
        ESP_LOGE(TAG, "adding %s: %s", CFG_S(NET_IPV6_ADDR), esp_err_to_name(e));
    s_plen = CFG_I(NET_IPV6_PREFIX);
    s_pfx6 = a;
    if (parse6(CFG_S(NET_IPV6_GW), &s_gw6))
        s_static_gw = true;
    ip6_addr_t d;
    if (parse6(CFG_S(NET_IPV6_DNS), &d))
    {
        esp_netif_dns_info_t dns = {0};
        dns.ip.type = ESP_IPADDR_TYPE_V6;
        memcpy(dns.ip.u_addr.ip6.addr, d.addr, sizeof(d.addr));
        /* backup slot: the IPv4 DNS (if any) stays the main one */
        esp_netif_set_dns_info(netif, ESP_NETIF_DNS_BACKUP, &dns);
    }
    ESP_LOGI(TAG, "static IPv6 %s/%d, gateway %s", CFG_S(NET_IPV6_ADDR), s_plen,
             s_static_gw ? CFG_S(NET_IPV6_GW) : "(none)");
}

int netsvc_ipv6_addrs(esp_netif_t *netif, char out[][48], int max)
{
    esp_ip6_addr_t a[CONFIG_LWIP_IPV6_NUM_ADDRESSES + 2];
    if (!netif)
        return 0;
    int n = esp_netif_get_all_ip6(netif, a);
    int k = 0;
    for (int i = 0; i < n && k < max; i++)
    {
        ip6_addr_t la;
        memcpy(la.addr, a[i].addr, sizeof(la.addr));
        ip6addr_ntoa_r(&la, out[k], 48);
        k++;
    }
    return k;
}

int netsvc_ipv6_gateways(char out[][96], int max)
{
    int k = 0;
    char a[48];
    if (s_static_gw && k < max)
    {
        ip6addr_ntoa_r(&s_gw6, a, sizeof(a));
        snprintf(out[k++], 96, "%s (static, net.ipv6_gateway)", a);
    }
#if LWIP_TCPIP_CORE_LOCKING
    LOCK_TCPIP_CORE();
#endif
    for (int i = 0; i < LWIP_ND6_NUM_ROUTERS && k < max; i++)
    {
        const struct nd6_router_list_entry *r = &default_router_list[i];
        if (!r->neighbor_entry || !r->invalidation_timer)
            continue;
        ip6addr_ntoa_r(&r->neighbor_entry->next_hop_address, a, sizeof(a));
        snprintf(out[k++], 96, "%s (router advertisement, valid %lu s)", a, (unsigned long)r->invalidation_timer);
    }
#if LWIP_TCPIP_CORE_LOCKING
    UNLOCK_TCPIP_CORE();
#endif
    return k;
}

void netsvc_mdns_start(const char *hostname)
{
    if (!CFG_I(NET_MDNS) || !hostname || !hostname[0])
        return;
    esp_err_t e = mdns_init();
    if (e != ESP_OK)
    {
        ESP_LOGE(TAG, "mDNS: %s", esp_err_to_name(e));
        return;
    }
    mdns_hostname_set(hostname);
    char inst[64];
    snprintf(inst, sizeof(inst), "PTP grandmaster %s", hostname);
    mdns_instance_name_set(inst);
    if (CFG_I(WEB_HTTPS) != 2)
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    if (CFG_I(WEB_HTTPS) != 1)
        mdns_service_add(NULL, "_https", "_tcp", 443, NULL, 0);
    if (CFG_I(SSH_EN))
        mdns_service_add(NULL, "_ssh", "_tcp", 22, NULL, 0);
    mdns_service_add(NULL, "_ntp", "_udp", 123, NULL, 0);
    ESP_LOGI("mDNS", "%s.local", hostname);
}
