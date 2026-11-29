// Delta encoding of the WebSocket push record (web capacity, docs/FLEET_DESIGN.md section 12h).
// The push record is the fleet JSON (~6 kB); per second only a few hundred bytes of it change. The server keeps,
// per node (not per client), the 32-bit hash of every leaf value of the last record it built and the hash of the
// record's shape (keys, nesting, ids of keyed arrays). A new record is sent as a delta that only carries the changed
// leaves (and the root members whose shape changed, whole).
// Clients that missed a record get the full one (the server knows which record each client got: TCP keeps order).
//
// The shape is kept per member of the root object: a member whose shape changed (a node got a key, the scores were
// re-sorted, an alarm came) is sent whole; only a change of the root's own keys sends the whole record.
// Delta format (JSON): the root prefix given by the caller (e.g. {"t":"d","seq":12,"base":11) followed by the changed
// leaves at their place in the tree:
//   an object member that changed          "key":<new value>
//   an object containing changes            "key":{ ... its changes ... }
//   a keyed array (array of objects whose first key is "num" or "id"): "key":{"@":[{"num":3, ...changes...}, ...]}
//   a root member of another shape          "key":{"~":<its whole new value>}
// Arrays of anything else are leaves (replaced whole). The client merges: plain values replace, objects merge,
// "@" lists merge into the array element with the same first-key value, "~" replaces.
// Plain C++ (no Arduino), so the host test (build/fleet_web/deltatest) compiles the same file.
#pragma once
#include <stddef.h>
#include <stdint.h>

struct WsdSeg {      // one member of the record's root object
    uint32_t key;    // hash of its key
    uint32_t shape;  // hash of its shape
    uint16_t off, n; // its leaves in h[]
};
struct WsdBase {
    uint32_t *h;     // leaf hashes of the last record (heap; only while WebSocket clients exist)
    uint16_t n;      // leaves
    WsdSeg *seg;     // root members (heap)
    uint16_t nseg;
    bool valid;
    uint32_t replaced;  // statistics: root members sent whole because their shape changed
};

// Walks the full record j[0..jn). If the base is valid and the record has the same root keys, writes the delta into
// out (root_prefix, the changes, '}') and returns its length; leaves under the root key "alarmLog" are only compared
// when slow is set (their ages change every second; the page needs them every 10 s). Returns 0 when the record must
// be sent in full (other root keys, no base yet, out too small, not parseable, no memory). The base always describes
// the record afterwards (except the alarmLog leaves skipped by a non-slow delta, which keep their old hashes and are
// sent at the next slow one). out may be nullptr (cap 0): only the base is updated, returns 0.
size_t wsd_delta(WsdBase *b, const char *j, size_t jn, bool slow, const char *root_prefix, char *out, size_t cap);
void wsd_reset(WsdBase *b);  // frees the hashes (no clients)
