// Plain HTTP/80 status + reboot endpoints (1.3.24 feature, rebuilt into
// 1.3.25 as a proper module instead of a constructor-injected object).
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
void http_extra_start(void);
#ifdef __cplusplus
}
#endif
