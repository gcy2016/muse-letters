// Gateway reachability watcher — unified with wg_tunnel 3-tier routing
// (LAN -> WireGuard UDP hole-punch -> Singapore backup + WoL wake).
#include "gw_watch.h"
#include "wg_tunnel.h"

void gw_watch_notify_unreachable(void) { wg_tunnel_notify_unreachable(); }

bool gw_watch_gateway_ok(void) { return wg_tunnel_gateway_ok(); }

void gw_watch_start(void) { wg_tunnel_start(); }
