// Gateway watchdog (1.3.23 behaviour, reimplemented for 1.3.25):
// probe the voice gateway /health every 60 s; on failure send a WoL magic
// packet to the gaming laptop (rate-limited to one burst per 2 min).
// Only active when the configured gateway URL is a private LAN address.
#pragma once
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
void gw_watch_start(void);
// Called by the voice pipeline when a turn cannot reach the gateway:
// send WoL immediately (subject to the same rate limit).
void gw_watch_notify_unreachable(void);
bool gw_watch_gateway_ok(void);
#ifdef __cplusplus
}
#endif
