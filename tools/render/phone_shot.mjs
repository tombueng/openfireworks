// Full-page screenshot of the node web UI at phone size (390x844, DPR 2). Usage: node phone_shot.mjs URL OUT.png [tab]
import puppeteer from 'puppeteer';
const [url, out, tab] = process.argv.slice(2);
const b = await puppeteer.launch({ acceptInsecureCerts: true, args: ['--ignore-certificate-errors'] });
const p = await b.newPage();
await p.emulate({ viewport: { width: 390, height: 844, deviceScaleFactor: 2, isMobile: true, hasTouch: true },
  userAgent: 'Mozilla/5.0 (Linux; Android 14) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/130 Mobile Safari/537.36' });
p.on('pageerror', (e) => console.log('pageerror', e.message));
await p.goto(url, { waitUntil: 'networkidle2', timeout: 30000 });
await new Promise((x) => setTimeout(x, 4000));
if (tab) { await p.evaluate((t) => document.querySelector(`[data-t=${t}]`)?.click(), tab); await new Promise((x) => setTimeout(x, 1500)); }
await p.screenshot({ path: out, fullPage: true });
console.log('ok', out);
await b.close();
