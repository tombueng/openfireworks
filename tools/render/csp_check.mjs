// Loads a node page in headless Chrome (self-signed certificate accepted) and reports CSP / script errors.
// Usage: node csp_check.mjs https://<node-ip>/ [screenshot.png]
import puppeteer from 'puppeteer';
const url = process.argv[2], shot = process.argv[3];
const b = await puppeteer.launch({ acceptInsecureCerts: true, args: ['--ignore-certificate-errors'] });
const p = await b.newPage();
await p.setViewport({ width: 1100, height: 900 });
const errs = [];
p.on('console', (m) => { if (m.type() === 'error' || /Content Security Policy/i.test(m.text())) errs.push(m.text()); });
p.on('pageerror', (e) => errs.push('pageerror: ' + e.message));
const r = await p.goto(url, { waitUntil: 'networkidle2', timeout: 30000 });
await new Promise((x) => setTimeout(x, 4000));
const info = await p.evaluate(() => ({ title: document.title, styled: getComputedStyle(document.body).backgroundColor,
  loginHidden: document.getElementById('login')?.classList.contains('hide'), appShown: !document.getElementById('app')?.classList.contains('hide') }));
console.log('status', r.status(), JSON.stringify(info));
console.log('errors', errs.length ? errs.join('\n') : 'none');
if (shot) await p.screenshot({ path: shot });
await b.close();
