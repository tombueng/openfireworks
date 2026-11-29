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
if new != h:
    open(H, 'w').write(new)
    print('gen_webui: webui.h updated, WEBUI_HTML %d bytes' % (len(a) + len(b)))
else:
    print('gen_webui: webui.h up to date (WEBUI_HTML %d bytes)' % (len(a) + len(b)))
