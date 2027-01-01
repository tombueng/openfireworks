#!/usr/bin/env python3
# Puts the fleet web page source firmware/openfireworks_node_v2/webui_src/webui_fleet.html into
# firmware/openfireworks_node_v2/webui.h as WEBUI_HTML (the shared CSS macro WEBUI_CSS_COMMON spliced in at @@CSS@@).
# Edit the .html; webui.h is generated (firmware/build.sh runs this first) and is what the firmware and the mock
# preview (firmware/ui_preview/mock_server.py) serve. Writes webui.h only when its content changes.
import os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
H = os.path.join(ROOT, 'openfireworks_node_v2', 'webui.h')
SRC = os.path.join(ROOT, 'openfireworks_node_v2', 'webui_src', 'webui_fleet.html')

src = open(SRC).read()

# phase 7: the head LED pattern table (ledpat.h) -> JavaScript at @@LEDPAT@@, so the UI mirror uses the very rows the
# firmware uses (codes reported by the node + the same table = same colour and rhythm).
LEDPAT = os.path.join(ROOT, 'openfireworks_node_v2', 'ledpat.h')
lp = open(LEDPAT).read()
def enum_vals(name):
    body = re.search(r'enum\s+(?:' + name + r'\s*)?(?::\s*\w+\s*)?\{([^}]*)\}', lp).group(1)
    out, v = {}, -1
    for item in re.sub(r'//[^\n]*', '', body).split(','):
        item = item.strip()
        if not item:
            continue
        if '=' in item:
            k, x = [t.strip() for t in item.split('=')]
            v = int(x, 0)
        else:
            k, v = item, v + 1
        out[k] = v
    return out
shapes = enum_vals('LedShape')
flags = {}
for m in re.finditer(r'\b(LF_\w+)\s*=\s*(\d+)', lp):
    flags[m.group(1)] = int(m.group(2))
rows = re.findall(r'^\s*X\((LP_\w+),\s*"([^"]*)",\s*(LS_\w+),\s*([\d,\s]+)\)', lp, re.M)
flash = re.findall(r'^\s*F\(([\d,\s]+),\s*(LF_\w+)\)', lp, re.M)
if not rows or not flash or 'LP_NUMBER' not in [r[0] for r in rows]:
    sys.exit('gen_webui: cannot parse ledpat.h')
js_rows, lpi = [], {}
for i, (pid, name, shape, nums) in enumerate(rows):
    n = [int(x) for x in nums.replace(' ', '').split(',')]
    if len(n) != 8:
        sys.exit('gen_webui: bad ledpat row ' + pid)
    lpi[pid] = i
    js_rows.append('[%d,%d,%d,[%d,%d,%d],[%d,%d,%d],"%s"]' % (shapes[shape], n[0], n[1], *n[2:8], name))
js_fl = []
for nums, fl in flash:
    n = [int(x) for x in nums.replace(' ', '').split(',')]
    js_fl.append('[%d,%d,[%d,%d,%d],%d]' % (n[0], n[1], n[2], n[3], n[4], flags[fl]))
grid = int(re.search(r'LED_GRID_MS\s*=\s*(\d+)', lp).group(1))
ih = int(re.search(r'LED_IDENT_HALF_MS\s*=\s*(\d+)', lp).group(1))
ledjs = ('const LP=[' + ','.join(js_rows) + '],LFL=[' + ','.join(js_fl) + '],LGRID=%d,LIH=%d,' % (grid, ih) +
         'LPI={' + ','.join('%s:%d' % kv for kv in lpi.items()) + '},LF={' + ','.join('%s:%d' % kv for kv in flags.items()) + '};')
if src.count('@@LEDPAT@@') != 1:
    sys.exit('gen_webui: the page must contain @@LEDPAT@@ exactly once')
src = src.replace('@@LEDPAT@@', ledjs)
if ')HTML"' in src or src.count('@@CSS@@') != 1:
    sys.exit('gen_webui: the page must contain @@CSS@@ exactly once and never )HTML"')
a, b = src.split('@@CSS@@')
body = 'static const char WEBUI_HTML[] = R"HTML(' + a + ')HTML" WEBUI_CSS_COMMON R"HTML(' + b.rstrip('\n') + ')HTML";'
h = open(H).read()
i = h.index('static const char WEBUI_HTML[] = R"HTML(')
j = h.index(')HTML";', h.index('WEBUI_CSS_COMMON R"HTML(', i)) + len(')HTML";')
new = h[:i] + body + h[j:]
# 2026-12-30: the page as served: CSS spliced in, gzip (level 9, no time stamp), the CSP with the SHA-256 of its one
# <style> and one <script> block instead of a per-request nonce (as strict, but the bytes never change), and an ETag:
# the browser revalidates (304) instead of fetching 96 kB again, and a load sends ~25 kB instead of 96 kB.
import gzip, hashlib, base64
mc = re.search(r'#define WEBUI_CSS_COMMON R"CSS\((.*?)\)CSS"', new, re.S)
if not mc:
    sys.exit('gen_webui: WEBUI_CSS_COMMON not found')
page = (a + mc.group(1) + b.rstrip('\n'))
if page.count('nonce="%N%"') != 2 or page.count('%N%') != 2 or '%D%' in page or '%K%' in page:
    sys.exit('gen_webui: the page must have exactly one <style nonce="%N%"> and one <script nonce="%N%"> and no other placeholder')
page = page.replace(' nonce="%N%"', '')
def block(tag):
    m = re.findall(r'<' + tag + r'>(.*?)</' + tag + r'>', page, re.S)
    if len(m) != 1:
        sys.exit('gen_webui: expected exactly one <%s> block' % tag)
    return "'sha256-" + base64.b64encode(hashlib.sha256(m[0].encode()).digest()).decode() + "'"
csp = ("default-src 'none'; script-src %s; style-src %s; connect-src 'self'; img-src 'self'; form-action 'self'; "
       "base-uri 'none'; frame-ancestors 'none'") % (block('script'), block('style'))
gz = gzip.compress(page.encode(), compresslevel=9, mtime=0)
if os.environ.get('OFW_PAGE_OUT'):                 # served page as a file, for browser tests without flashing
    open(os.environ['OFW_PAGE_OUT'], 'w').write(page)
etag = '"' + hashlib.sha256(gz).hexdigest()[:16] + '"'
rows = ['    ' + ','.join('0x%02x' % x for x in gz[i:i + 24]) + ',' for i in range(0, len(gz), 24)]
gen = ('// ---- generated by tools/gen_webui.py: the fleet page as served (gzip), its CSP and ETag ----\n'
       'static const char WEBUI_CSP[] = "' + csp + '";\n'
       'static const char WEBUI_ETAG[] = "' + etag.replace('"', '\\"') + '";\n'
       'static const size_t WEBUI_GZ_LEN = %d;  // %d bytes before gzip\n' % (len(gz), len(page.encode())) +
       'static const uint8_t WEBUI_GZ[] = {\n' + '\n'.join(rows) + '\n};\n'
       '// ---- end generated ----\n')
gs, ge = '// ---- generated by tools/gen_webui.py', '// ---- end generated ----\n'
if gs in new:
    i0 = new.index(gs); i1 = new.index(ge, i0) + len(ge)
    new = new[:i0] + gen + new[i1:]
else:
    new = new.rstrip('\n') + '\n\n' + gen
if new != h:
    open(H, 'w').write(new)
    print('gen_webui: webui.h updated, WEBUI_HTML %d bytes, served gzip %d bytes' % (len(a) + len(b), len(gz)))
else:
    print('gen_webui: webui.h up to date (WEBUI_HTML %d bytes)' % (len(a) + len(b)))
