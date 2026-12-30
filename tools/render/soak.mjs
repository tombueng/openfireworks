// Keeps the node page open (live WebSocket) for N seconds; reloads it every 20 s.
import puppeteer from 'puppeteer';
const url = process.argv[2], secs = +process.argv[3] || 300;
const b = await puppeteer.launch({ acceptInsecureCerts: true, args: ['--ignore-certificate-errors'] });
const p = await b.newPage();
await p.goto(url, { waitUntil: 'domcontentloaded', timeout: 30000 }).catch(() => {});
const t0 = Date.now();
while (Date.now() - t0 < secs * 1000) {
  await new Promise((x) => setTimeout(x, 20000));
  await p.reload({ waitUntil: 'domcontentloaded', timeout: 30000 }).catch(() => {});
}
await b.close();
