/* ============================================================================
 *  lwip_hooks.h  --  extra lwIP hooks (compiled into the lwIP component via
 *  ESP_IDF_LWIP_HOOK_FILENAME, see main/CMakeLists.txt). Implemented in
 *  access.c: static IPv4 routes and the client ACL (IPv4 input).
 * ============================================================================ */
#ifndef APP_LWIP_HOOKS_H
#define APP_LWIP_HOOKS_H

struct netif;
struct pbuf;
struct ip4_addr;

const struct ip4_addr *app_etharp_get_gw(struct netif *netif, const struct ip4_addr *dest);
int app_ip4_input(struct pbuf *p, struct netif *inp);

#define LWIP_HOOK_ETHARP_GET_GW(netif, dest) app_etharp_get_gw(netif, dest)
#define LWIP_HOOK_IP4_INPUT(p, inp) app_ip4_input(p, inp)

#endif
