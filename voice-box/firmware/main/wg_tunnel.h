// WireGuard UDP hole-punching & 3-tier automatic gateway routing:
//   1) LAN direct (home Wi-Fi -> gaming laptop)
//   2) WireGuard UDP hole-punch direct (remote Wi-Fi -> gaming laptop 10.99.0.1)
//   3) Singapore HTTPS backup gateway (automatic fallback if punch fails)
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  GW_ROUTE_LAN = 0,
  GW_ROUTE_WG,
  GW_ROUTE_BACKUP,
} gw_route_t;

typedef enum {
  GW_MODE_AUTO = 0,
  GW_MODE_LAN,
  GW_MODE_WG,
  GW_MODE_BACKUP,
} gw_route_mode_t;

typedef struct {
  gw_route_t route;
  gw_route_mode_t mode;
  bool gateway_ok;
  bool wg_up;
  char stun_ep[32];
  char peer_ep[32];
  char active_url[192];
} wg_tunnel_diag_t;

void wg_tunnel_start(void);
void wg_tunnel_notify_unreachable(void);
void wg_tunnel_notify_net_change(void);

gw_route_t wg_tunnel_get_route(void);
const char *wg_tunnel_get_route_name(void);
const char *wg_tunnel_get_mode_name(void);
bool wg_tunnel_gateway_ok(void);
bool wg_tunnel_is_wg_up(void);
void wg_tunnel_get_diag(wg_tunnel_diag_t *out);

// Switch route selection mode ("auto", "lan", "wg", "backup"). Returns true on valid mode.
bool wg_tunnel_set_mode_str(const char *mode_str);

#ifdef __cplusplus
}
#endif
