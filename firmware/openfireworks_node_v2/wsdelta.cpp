// Delta encoding of the WebSocket push record: see wsdelta.h (format) and docs/FLEET_DESIGN.md section 12h.
#ifndef WSD_HOST
#include "board.h"
#endif
#if defined(WSD_HOST) || OFW_SHOW
#include <stdlib.h>
#include <string.h>
#include "wsdelta.h"

namespace {

const uint32_t FNV0 = 2166136261u;
inline uint32_t fnv(uint32_t h, const char *p, size_t n)
{
    for (size_t i = 0; i < n; ++i) h = (h ^ (uint8_t)p[i]) * 16777619u;
    return h;
}
inline uint32_t fnvc(uint32_t h, char c) { return (h ^ (uint8_t)c) * 16777619u; }

enum Kind : uint8_t { K_ROOT, K_OBJ, K_KARR, K_ELEM };
struct Lv {
    Kind kind;
    bool opened, any;
    const char *k;  // member key (K_OBJ / K_KARR) or the element's id key (K_ELEM)
    size_t kn;
    const char *v;  // K_ELEM: the id value
    size_t vn;
};
const int MAXD = 10;

const int MAXSEG = 64;  // root members (the fleet record has ~27)

struct W {
    const char *s;
    size_t i, n;
    bool err;
    // pass 1 (measure: segs only) or pass 2 (hashes into nh, compare with the base + emit when cmp)
    bool pass2, cmp;
    uint32_t shape;  // of the current root member
    int leaf;        // leaf index (into nh)
    WsdSeg *seg;     // this record's root members (pass 1 fills, pass 2 uses)
    int nseg;
    const WsdBase *b;  // the base (pass 2)
    uint32_t *nh;      // the new leaf hashes (pass 2)
    int cur;           // root member being walked
    bool cur_cmp;      // ... compared with the base (same shape), else sent whole (cmp) / just filled
    bool slow, in_slow;
    uint32_t replaced;
    char *o;
    size_t on, ocap;
    bool ovf;
    Lv st[MAXD];
    int d;  // index of the current level

    void ws()
    {
        while (i < n && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) ++i;
    }
    bool str(size_t *a, size_t *len)  // at '"': the string's content span (escapes kept), i behind it
    {
        if (i >= n || s[i] != '"') return false;
        size_t st0 = ++i;
        while (i < n && s[i] != '"') i += s[i] == '\\' ? 2 : 1;
        if (i >= n) return false;
        *a = st0;
        *len = i - st0;
        ++i;
        return true;
    }
    bool skip_value()  // any value, i behind it
    {
        ws();
        if (i >= n) return false;
        char c = s[i];
        if (c == '"') {
            size_t a, l;
            return str(&a, &l);
        }
        if (c == '{' || c == '[') {
            int depth = 0;
            while (i < n) {
                char x = s[i];
                if (x == '"') {
                    size_t a, l;
                    if (!str(&a, &l)) return false;
                    continue;
                }
                if (x == '{' || x == '[') depth++;
                if (x == '}' || x == ']') {
                    if (--depth == 0) {
                        ++i;
                        return true;
                    }
                }
                ++i;
            }
            return false;
        }
        size_t a = i;
        while (i < n && s[i] != ',' && s[i] != '}' && s[i] != ']' && s[i] != ' ') ++i;
        return i > a;
    }
    // ---- output ----
    void put(const char *p, size_t len)
    {
        if (!o) return;
        if (on + len > ocap) {
            ovf = true;
            return;
        }
        memcpy(o + on, p, len);
        on += len;
    }
    void putc_(char c) { put(&c, 1); }
    void open(int k)
    {
        Lv &l = st[k];
        if (l.opened) return;
        if (k > 0) {
            open(k - 1);
            Lv &p = st[k - 1];
            if (p.any) putc_(',');
            p.any = true;
        }
        switch (l.kind) {
        case K_ROOT:
            break;  // the caller's prefix is already out
        case K_OBJ:
            putc_('"'), put(l.k, l.kn), put("\":{", 3);
            break;
        case K_KARR:
            putc_('"'), put(l.k, l.kn), put("\":{\"@\":[", 8);
            break;
        case K_ELEM:
            put("{\"", 2), put(l.k, l.kn), put("\":", 2), put(l.v, l.vn);
            break;
        }
        l.opened = true;
        l.any = l.kind == K_ELEM || l.kind == K_ROOT;
    }
    void close(int k)
    {
        Lv &l = st[k];
        if (!l.opened) return;
        if (l.kind == K_KARR) put("]}", 2);
        else if (l.kind != K_ROOT) putc_('}');
    }
    // ---- walk ----
    void leaf_value(const char *key, size_t kn)  // a leaf at member `key` of level d; i at its value
    {
        ws();
        size_t a = i;
        if (!skip_value()) {
            err = true;
            return;
        }
        int li = leaf++;
        if (!pass2) return;
        uint32_t h = fnv(FNV0, s + a, i - a);
        if (!cur_cmp) {  // filled (whole member sent / full record)
            nh[li] = h;
            return;
        }
        uint32_t old = b->h[b->seg[cur].off + (li - seg[cur].off)];
        if (in_slow && !slow) {  // not compared now: keeps the old hash, goes out with the next slow delta
            nh[li] = old;
            return;
        }
        nh[li] = h;
        if (old == h) return;
        open(d);
        if (st[d].any) putc_(',');
        putc_('"'), put(key, kn), put("\":", 2), put(s + a, i - a);
        st[d].any = true;
    }
    bool push(Kind kind, const char *k, size_t kn, const char *v = nullptr, size_t vn = 0)
    {
        if (d + 1 >= MAXD) {
            err = true;
            return false;
        }
        Lv &l = st[++d];
        l.kind = kind;
        l.opened = l.any = false;
        l.k = k;
        l.kn = kn;
        l.v = v;
        l.vn = vn;
        return true;
    }
    void pop()
    {
        close(d);
        --d;
    }
    // keyed array: '[' then ws then '{' then ws then "num" or "id"
    bool keyed_at()
    {
        size_t p = i + 1;
        while (p < n && (s[p] == ' ' || s[p] == '\n')) ++p;
        if (p >= n || s[p] != '{') return false;
        ++p;
        while (p < n && s[p] == ' ') ++p;
        return (p + 5 <= n && !memcmp(s + p, "\"num\"", 5)) || (p + 4 <= n && !memcmp(s + p, "\"id\"", 4));
    }
    void root_member(const char *key, size_t kn)  // i at the value of root member `key`
    {
        if (!pass2) {
            if (nseg >= MAXSEG) {
                err = true;
                return;
            }
            WsdSeg &g = seg[nseg];
            g.key = fnv(FNV0, key, kn);
            g.off = (uint16_t)leaf;
            shape = FNV0;
            value(key, kn);
            g.shape = shape;
            g.n = (uint16_t)(leaf - g.off);
            nseg++;
            return;
        }
        cur = nseg++;
        const WsdSeg &g = seg[cur];
        cur_cmp = cmp && g.shape == b->seg[cur].shape && g.n == b->seg[cur].n;
        if (cmp && !cur_cmp) {  // another shape: the whole member ("~" = replace)
            ws();
            size_t a = i;
            cur_cmp = false;
            value(key, kn);  // (fills its hashes)
            if (err) return;
            if (st[0].any) putc_(',');
            putc_('"'), put(key, kn), put("\":{\"~\":", 7), put(s + a, i - a), putc_('}');
            st[0].any = true;
            replaced++;
            return;
        }
        value(key, kn);
    }
    void members(bool elem)  // i behind '{'; level d is the object; for an element its first member is the id
    {
        bool first = true;
        for (;;) {
            ws();
            if (i >= n) {
                err = true;
                return;
            }
            if (s[i] == '}') {
                ++i;
                shape = fnvc(shape, '}');
                return;
            }
            if (!first) {
                if (s[i] != ',') {
                    err = true;
                    return;
                }
                ++i;
                ws();
            }
            size_t ka, kl;
            if (!str(&ka, &kl)) {
                err = true;
                return;
            }
            ws();
            if (i >= n || s[i] != ':') {
                err = true;
                return;
            }
            ++i;
            if (elem && first) {  // the id: part of the shape (its value too), not a leaf
                shape = fnv(fnvc(shape, '"'), s + ka, kl);
                ws();
                size_t a = i;
                if (!skip_value()) {
                    err = true;
                    return;
                }
                shape = fnv(fnvc(shape, '='), s + a, i - a);
                st[d].k = s + ka;
                st[d].kn = kl;
                st[d].v = s + a;
                st[d].vn = i - a;
                first = false;
                continue;
            }
            first = false;
            if (d == 0) {
                root_member(s + ka, kl);
            } else {
                shape = fnv(fnvc(shape, '"'), s + ka, kl);
                value(s + ka, kl);
            }
            if (err) return;
        }
    }
    void value(const char *key, size_t kn)  // the value of member `key` of level d
    {
        ws();
        if (i >= n) {
            err = true;
            return;
        }
        bool slow_here = d == 0 && kn == 8 && !memcmp(key, "alarmLog", 8);
        if (slow_here) in_slow = true;
        if (s[i] == '{') {
            ++i;
            shape = fnvc(shape, '{');
            if (push(K_OBJ, key, kn)) {
                members(false);
                pop();
            }
        } else if (s[i] == '[' && keyed_at()) {
            ++i;
            shape = fnvc(shape, '[');
            if (push(K_KARR, key, kn)) {
                bool first = true;
                for (;;) {
                    ws();
                    if (i >= n) {
                        err = true;
                        break;
                    }
                    if (s[i] == ']') {
                        ++i;
                        shape = fnvc(shape, ']');
                        break;
                    }
                    if (!first) {
                        if (s[i] != ',') {
                            err = true;
                            break;
                        }
                        ++i;
                        ws();
                    }
                    first = false;
                    if (i >= n || s[i] != '{') {  // every element must be an object with the id first
                        err = true;
                        break;
                    }
                    ++i;
                    shape = fnvc(shape, '<');
                    if (!push(K_ELEM, nullptr, 0)) break;
                    members(true);
                    if (!err && !st[d].v) err = true;  // empty object: no id
                    pop();
                    if (err) break;
                }
                pop();
            }
        } else {
            shape = fnvc(shape, '.');
            leaf_value(key, kn);
        }
        if (slow_here) in_slow = false;
    }
    void walk()
    {
        i = 0;
        d = 0;
        st[0] = Lv{K_ROOT, true, true, nullptr, 0, nullptr, 0};
        leaf = 0;
        nseg = 0;
        in_slow = false;
        ws();
        if (i >= n || s[i] != '{') {
            err = true;
            return;
        }
        ++i;
        members(false);
        ws();
        if (i != n) err = true;  // trailing text
    }
};

}  // namespace

size_t wsd_delta(WsdBase *b, const char *j, size_t jn, bool slow, const char *root_prefix, char *out, size_t cap)
{
    WsdSeg *seg = (WsdSeg *)malloc(MAXSEG * sizeof(WsdSeg));
    if (!seg) {
        b->valid = false;
        return 0;
    }
    // pass 1: the root members (key, shape, leaves)
    W w = {};
    w.s = j;
    w.n = jn;
    w.seg = seg;
    w.walk();
    int nseg = w.nseg, leaves = w.leaf;
    if (w.err || leaves > 0xFFFF || !leaves) {
        free(seg);
        b->valid = false;
        return 0;
    }
    uint32_t *nh = (uint32_t *)malloc((size_t)leaves * sizeof(uint32_t));
    if (!nh) {
        free(seg);
        b->valid = false;
        return 0;
    }
    bool cmp = b->valid && b->nseg == nseg && out && cap;
    for (int k = 0; cmp && k < nseg; ++k) cmp = seg[k].key == b->seg[k].key;
    // pass 2: the new hashes (+ compare and emit)
    W v = {};
    v.s = j;
    v.n = jn;
    v.seg = seg;
    v.pass2 = true;
    v.cmp = cmp;
    v.b = b;
    v.nh = nh;
    v.slow = slow;
    if (cmp) {
        v.o = out;
        v.ocap = cap;
        v.put(root_prefix, strlen(root_prefix));
    }
    v.walk();
    if (cmp) v.putc_('}');
    bool ok = !v.err && v.leaf == leaves && v.nseg == nseg;
    free(b->h);
    free(b->seg);
    b->h = nh;
    b->n = (uint16_t)leaves;
    // keep only the members used (the walk allocated room for MAXSEG)
    WsdSeg *s2 = (WsdSeg *)realloc(seg, (size_t)nseg * sizeof(WsdSeg));
    b->seg = s2 ? s2 : seg;
    b->nseg = (uint16_t)nseg;
    b->valid = ok;
    b->replaced += v.replaced;
    if (!ok || !cmp || v.ovf) {
        // the record goes out in full: the base must hold all of it (a skipped slow leaf would keep an old hash)
        if (ok && cmp && v.ovf && !slow) return wsd_delta(b, j, jn, true, root_prefix, nullptr, 0);
        return 0;
    }
    return v.on;
}

void wsd_reset(WsdBase *b)
{
    free(b->h);
    free(b->seg);
    *b = WsdBase{};
}
#endif
