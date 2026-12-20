/* ============================================================================
 *  netsvc.h  --  IPv6 and mDNS
 *
 *  IPv6 (setting net.ipv6):
 *    auto    link-local + SLAAC addresses from router advertisements (DNS
 *            from RDNSS)
 *    static  link-local + net.ipv6_addr/net.ipv6_prefix, default route via
 *            net.ipv6_gateway (lwIP LWIP_HOOK_ND6_GET_GW), DNS net.ipv6_dns
 *    off     no IPv6 address at all
 *  Web/HTTPS, SSH and NTP listen dual-stack; the PTP ports stay IPv4/L2.
 *
 *  mDNS (setting net.mdns): <hostname>.local with A/AAAA records and the
 *  services _http._tcp, _https._tcp, _ssh._tcp, _ntp._udp.
 * ============================================================================ */
#ifndef NETSVC_H
#define NETSVC_H

#include <stdbool.h>
#include "esp_netif.h"

void netsvc_mdns_start(const char *hostname);
/* After every link-up (task context). */
void netsvc_ipv6_link_up(esp_netif_t *netif);
/* Current IPv6 addresses as text; returns the count. */
int netsvc_ipv6_addrs(esp_netif_t *netif, char out[][48], int max);
/* IPv6 default gateway(s) in use, as text ("fe80::1 (static)", "fe80::1
 * (router advertisement, 1795 s)"); returns the count. */
int netsvc_ipv6_gateways(char out[][96], int max);

#endif /* NETSVC_H */
