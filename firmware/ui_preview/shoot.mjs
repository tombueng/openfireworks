// Screenshots of the firmware web UI mock (desktop 1100 px + phone 400 px wide), headless (no preview tab stays open;
// the mock is plain HTTP, so the alarm sound is off). Start first:
//   python3 firmware/ui_preview/mock_server.py 8022 FLEET; ... 8020 SAFE; ... 8021 ARMED
// Writes into firmware/openfireworks_node_v2/: ui_<page>_<desktop|phone>.png for the pages fleet, mesh, show, alarms,
// log (black box), set (settings) from the FLEET mock and ui_node_safe_* / ui_node_armed_* (the "Fire" page, with J1, J2,
// J4 selected as a 1 s chain; armed: that plan loaded at arming).
import {createRequire} from 'module';
const ROOT = new URL('../../', import.meta.url).pathname;
const puppeteer = createRequire(ROOT + 'tools/render/package.json')('puppeteer');
const out = ROOT + 'firmware/openfireworks_node_v2/';
const shots = [[8022, 'fleet', 'fleet'], [8022, 'mesh', 'mesh'], [8022, 'show', 'show'], [8022, 'alarms', 'alarms'],
               [8022, 'log', 'log'], [8022, 'set', 'set'], [8020, 'node', 'node_safe'], [8021, 'node', 'node_armed']];
const b = await puppeteer.launch({headless: 'new', args: ['--no-sandbox']});
const errors = [];
for (const [port, tab, name] of shots) {
  for (const [w, tag] of [[1100, 'desktop'], [400, 'phone']]) {
    const p = await b.newPage();
    p.on('pageerror', e => errors.push(name + ': ' + e.message));
    p.on('console', m => { if (m.type() === 'error' && !m.text().includes('navigator.vibrate')) errors.push(name + ': ' + m.text()); });
    await p.setViewport({width: w, height: 900, deviceScaleFactor: 1});
    if (tab === 'node') await p.evaluateOnNewDocument(armed => {
      const sel = {sel: [0, 1, 3], m: 1, d: 1, u: 1000};
      localStorage.setItem('ofw_sel', JSON.stringify(sel));
      if (armed) localStorage.setItem('ofw_plan', JSON.stringify(Object.assign({sig: '0,1,3|1000', n: 3, serial: 'OF1-94A9904AA2C0', up: 0, name: 'J1 \u2192 J2 \u2192 J4'}, sel)));
      else localStorage.removeItem('ofw_plan');
    }, port === 8021);
    await p.goto('http://127.0.0.1:' + port + '/', {waitUntil: 'domcontentloaded'});
    await new Promise(r => setTimeout(r, 2500));  // session, first push
    await p.evaluate(t => { const x = document.querySelector('#tabs button[data-t="' + t + '"]'); if (x) x.click(); }, tab);
    if (tab === 'log') {  // collect the black box (150 per node; other nodes answer "pending" first, as over the mesh)
      await p.evaluate(() => { document.getElementById('lmax').value = '150'; document.getElementById('lget').click(); });
      await p.waitForFunction(() => /^collected/.test(document.getElementById('lmsg').textContent), {timeout: 60000});
    }
    await new Promise(r => setTimeout(r, 2500));  // the page's own fetches for that tab
    // the viewport as tall as the page (not fullPage): sticky / fixed parts (STOP bar, the Fire page's action card) then
    // sit where they belong instead of being stamped into the middle of a stitched image
    const h = await p.evaluate(() => document.documentElement.scrollHeight);
    await p.setViewport({width: w, height: Math.max(900, h), deviceScaleFactor: 1});
    await new Promise(r => setTimeout(r, 400));
    await p.screenshot({path: out + 'ui_' + name + '_' + tag + '.png'});
    await p.close();
  }
}
await b.close();
console.log(errors.length ? 'page errors:\n' + [...new Set(errors)].join('\n') : 'ok, no page errors');
