/* ============================================================================
 *  access.h  --  client ACLs and static routes
 *
 *  ACL (settings acl.allow / acl.deny, comma-separated IPv4/IPv6 addresses or
 *  prefixes, e.g. "10.20.111.0/24, 2001:db8::/32, 192.0.2.7"): a client
 *  matching acl.deny is refused; with a non-empty acl.allow only matching
 *  clients are let in. Applies to every unicast IP service: web/HTTPS, SSH,
 *  NTP, G.8275.2 (TCP 22/80/443, UDP 123/319/320). Enforced in lwIP's IPv4/IPv6
 *  input hooks, so refused clients get no answer at all (not even a TLS or
 *  SSH handshake). Layer-2 PTP, multicast, ICMP, DHCP/DNS/ND are not affected.
 *
 *  Static routes (net.routes: "10.1.0.0/16 via 10.20.111.5, 2001:db8::/32 via
 *  fe80::1"): next hop for destinations outside the local subnet, before the
 *  default gateway. IPv4 through lwIP's LWIP_HOOK_ETHARP_GET_GW (injected into
 *  the lwIP build, see CMakeLists.txt), IPv6 through LWIP_HOOK_ND6_GET_GW.
 *
 *  acl.* are live (access_reload() after a change); net.routes applies after a
 *  reboot under the network rollback guard.
 * ============================================================================ */
#ifndef ACCESS_H
#define ACCESS_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

struct sockaddr;

void access_reload(void);

/* Syntax check for the settings (err filled on failure). */
bool access_check_list(const char *text, char *err, size_t errlen);
bool access_check_routes(const char *text, char *err, size_t errlen);

/* Would the given (new) lists still let this client in? IPv4-mapped IPv6
 * addresses count as IPv4. NULL sa (serial console): always true. */
bool acl_would_permit(const char *allow, const char *deny, const struct sockaddr *sa);
/* Packets dropped by the ACL since boot. */
uint32_t acl_refused(void);
/* Are ACL entries active? */
bool acl_active(void);

/* For lwIP (IPv6 route lookup; the IPv4 hook is in access.c) */
struct netif;
struct ip6_addr;
const struct ip6_addr *access_route6(const struct ip6_addr *dest);

#endif /* ACCESS_H */
