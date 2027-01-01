// Phone-size test of a local web UI build against the live node: GET / is answered with the local page,
// all /api and WebSocket traffic goes to the real node. Usage: node phone_local.mjs NODE_URL PAGE.html OUTPREFIX [actions]
// actions: comma list of  shot:NAME | tap:CSS | wait:MS | eval:JS
import puppeteer from 'puppeteer';
import fs from 'fs';
const [url, pagef, out, acts = 'shot:main'] = process.argv.slice(2);
const html = fs.readFileSync(pagef);
const b = await puppeteer.launch({ acceptInsecureCerts: true, args: ['--ignore-certificate-errors'] });
const p = await b.newPage();
await p.emulate({ viewport: { width: 390, height: 844, deviceScaleFactor: 2, isMobile: true, hasTouch: true },
  userAgent: 'Mozilla/5.0 (Linux; Android 14) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/130 Mobile Safari/537.36' });
await p.setRequestInterception(true);
p.on('request', (r) => { const u = new URL(r.url()); if (r.isNavigationRequest() && u.pathname === '/') r.respond({ status: 200, contentType: 'text/html', body: html }); else r.continue(); });
p.on('pageerror', (e) => console.log('pageerror', e.message));
p.on('console', (m) => { if (m.type() === 'error') console.log('console', m.text()); });
await p.goto(url, { waitUntil: 'networkidle2', timeout: 30000 });
await new Promise((x) => setTimeout(x, 4000));
for (const a of acts.split(',')) {
  const [k, ...v] = a.split(':'); const arg = v.join(':');
  if (k === 'shot') { await p.screenshot({ path: `${out}_${arg}.png` }); console.log('shot', `${out}_${arg}.png`); }
  else if (k === 'full') { await p.screenshot({ path: `${out}_${arg}.png`, fullPage: true }); console.log('full', `${out}_${arg}.png`); }
  else if (k === 'tap') { await p.click(arg); }
  else if (k === 'wait') { await new Promise((x) => setTimeout(x, +arg)); }
  else if (k === 'eval') { console.log('eval', JSON.stringify(await p.evaluate(arg))); }
}
await b.close();
