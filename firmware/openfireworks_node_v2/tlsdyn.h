// TLS record buffers on demand (tlsdyn.cpp): statistics for /api/diag.
#pragma once
#include <stdint.h>
#include <stddef.h>

struct TlsDynStats {
    uint32_t sessions;     // contexts set up (TLS connections accepted)
    uint32_t hs_ok, hs_fail;
    uint32_t reads, writes;
    uint32_t alloc_fail;   // a record buffer could not be allocated (the session then fails)
    uint32_t table_full;   // a context could not be tracked (it keeps the full library buffers)
    uint32_t freed;
    uint32_t heap_min_op;  // lowest free heap seen right after a record buffer was allocated
    uint32_t open;         // contexts open now
    uint32_t sized_reads;  // reads with an input buffer of the record's size (peeked header)
    uint32_t untracked;    // sessions kept on full library buffers (TLS 1.3 / renegotiation / big certificate)
    uint32_t grown;        // header-only input buffers grown to the record size
    uint32_t refused;      // new sessions refused: free heap below the admission limit
    uint32_t hdr_eof, hdr_none;  // ... of them: end of stream / nothing at all
    uint32_t hdr_only;     // reads without a complete record header in the socket (end of stream, error, timeout)
    uint32_t guard;        // socket reads refused: they would have ended behind our buffer
    // phase 6a
    uint32_t refused_count;  // ... of them: too many sessions open
    uint32_t hs_use_max;     // most heap one handshake took (setup -> lowest point)
    uint32_t hs_ms_max;      // longest handshake
    uint32_t tickets, resumed, ticket_bad;  // session tickets issued / sessions resumed / tickets refused
    uint32_t hs_use_last;    // heap the last handshake took
    uint32_t hs_low_min;     // lowest free heap seen inside any handshake
    uint32_t own_freed, own_freed_bytes;  // sessions whose parsed own certificate + key were freed (+ bytes, last)
};
void tlsdyn_stats(TlsDynStats *out);
void tlsdyn_low_reset(void);  // USB "tls clear": the lowest-heap marks start again
void tlsdyn_reset_min(void);
void tlsdyn_cert_len(size_t pem_len);
// phase 6a: lowest free heap since boot per activity (other / request / push / WebSocket frame / handshake /
// connection set-up before the TLS setup)
enum { TLM_OTHER = 0, TLM_REQ, TLM_PUSH, TLM_WS, TLM_HS, TLM_PRE, TLM_N };
void tlsdyn_lm_begin(void);
void tlsdyn_lm_end(int cat);
void tlsdyn_lm(uint32_t out[TLM_N]);
// phase 6a: free heap a new TLS session needs (learned handshake peak + reserve)
uint32_t tlsdyn_admit_free(void);
// phase 6a: session ticket key (4-byte name + 32-byte AES-256 key, random; httpd task)
void tlsdyn_ticket_key(const uint8_t key[36]);  // net.cpp, before the server starts: small handshake buffers only for a small cert
