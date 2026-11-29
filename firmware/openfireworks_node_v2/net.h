// SoftAP + HTTPS web UI (show and bench builds only). Setup mode (unconfigured node): open AP
// "node-XXXX-setup" + captive portal + setup page. Configured: visible WPA2 fleet AP "nodes-XXXX".
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "board.h"

#if OFW_SHOW
void net_start(void);                 // after safety_boot()
void net_armed_txpower(bool armed);   // rule 6/firing 4: WiFi TX power at minimum while armed
int  net_clients(void);
bool net_has_session(void);           // any web session not expired (mesh LED, HELLO flag)
void net_print_credentials(void);     // USB "wifi": mode, SSID, password
void net_revoke_sessions(void);       // after a USB password reset: every web session ends
void net_tls_pem(const char **cert, size_t *cert_len, const char **key, size_t *key_len);  // loaded TLS PEMs
void net_keys_changed(void);          // the fleet secret was rotated: session token key K_tok again
int  net_tls_health(void);            // 1 = a TLS handshake succeeded, 0 = none tried yet, -1 = >= 3 failed, none ok
#if OFW_BENCH
void net_bench_tls_stack(void);       // console "tlstest": stack depth of the certificate generation / derivation
#endif
#else
static inline void net_start(void) {}
static inline void net_armed_txpower(bool) {}
static inline int net_clients(void) { return 0; }
static inline bool net_has_session(void) { return false; }
static inline void net_print_credentials(void) {}
static inline void net_revoke_sessions(void) {}
static inline int net_tls_health(void) { return 0; }
#endif
