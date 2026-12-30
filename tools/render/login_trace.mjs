// Traces the node page's /api requests (status + Set-Cookie) to debug the automatic sign-in.
import puppeteer from 'puppeteer';
const b = await puppeteer.launch({ acceptInsecureCerts: true, args: ['--ignore-certificate-errors'] });
const p = await b.newPage();
p.on('response', async (r) => { const u = r.url(); if (u.includes('/api/') || u.endsWith('/')) console.log(r.request().method(), u.replace(/https:\/\/[^/]+/, ''), r.status(), (r.headers()['set-cookie'] || '').slice(0, 60)); });
await p.goto(process.argv[2], { waitUntil: 'networkidle2', timeout: 30000 });
await new Promise((x) => setTimeout(x, 4000));
console.log('cookies', (await p.cookies()).map((c) => c.name + ' secure=' + c.secure).join(', ') || 'none');
await b.close();
