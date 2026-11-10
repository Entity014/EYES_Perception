// UI checks in headless Chrome (spec §9, §9.1): layout at phone/tablet/desktop sizes, the theme
// toggle (switch, persist across reload, switch back to following the system), and the Grid toggle.
// usage: google-chrome --headless=new --remote-debugging-port=9341 --user-data-dir=build/chrome-ui about:blank &
//        node --experimental-websocket tools/cdp_ui_check.mjs 9341 http://172.32.0.93/ build/ui
import { writeFileSync } from 'node:fs';
const [port, url, prefix] = process.argv.slice(2);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let t; for (let i = 0; i < 50; i++) { try { t = await (await fetch(`http://127.0.0.1:${port}/json`)).json(); if (t.some(x => x.type === 'page')) break; } catch {} await sleep(200); }
const ws = new WebSocket(t.find(x => x.type === 'page').webSocketDebuggerUrl); await new Promise(r => ws.addEventListener('open', r));
let id = 0; const pend = new Map(); ws.addEventListener('message', e => { const m = JSON.parse(e.data); if (pend.has(m.id)) { pend.get(m.id)(m.result); pend.delete(m.id); } });
const call = (method, params = {}) => new Promise(r => { const i = ++id; pend.set(i, r); ws.send(JSON.stringify({ id: i, method, params })); });
const ev = async (expr) => { const r = await call('Runtime.evaluate', { expression: expr, awaitPromise: true, returnByValue: true }); if (r.exceptionDetails) return { EXC: r.exceptionDetails.exception?.description }; return r.result.value; };
let failed = 0;
const check = (name, ok, detail) => { if (!ok) failed++; console.log(ok ? `PASS ${name}` : `FAIL ${name}: ${JSON.stringify(detail)}`); };
const load = async () => { await call('Page.navigate', { url }); await sleep(3000); };

await call('Page.enable');
await call('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-color-scheme', value: 'light' }] });
const sizes = [['phone', 390, 844, true], ['tablet', 820, 1180, true], ['desktop', 1440, 900, false]];
for (const [name, w, h, mobile] of sizes) {
  await call('Emulation.setDeviceMetricsOverride', { width: w, height: h, deviceScaleFactor: 1, mobile });
  await load();
  const m = await ev(`(() => ({ sw: document.documentElement.scrollWidth, iw: innerWidth, sh: document.documentElement.scrollHeight, ih: innerHeight,
    stage: document.querySelector('.stage')?.getBoundingClientRect().bottom, side: document.querySelector('.side')?.getBoundingClientRect().bottom,
    filesOverflow: getComputedStyle(document.getElementById('files')).overflowY }))()`);
  check(`${name}: no horizontal scroll`, m.sw <= m.iw, m);
  if (name === 'desktop') {
    check('desktop: full viewport, page does not scroll', m.sh <= m.ih + 1, m);
    check('desktop: both columns end on the same line', m.stage !== undefined && Math.abs(m.stage - m.side) <= 2, m);
    check('desktop: recordings scroll inside their panel', ['auto', 'scroll'].includes(m.filesOverflow), m);
    const sl = await ev(`(() => { const e = document.getElementById('storeLeft'); return { hidden: e.hidden, text: e.textContent, space: document.body.dataset.space }; })()`);
    check('storage: no time-left estimate while there is space', sl.space === 'full' ? !sl.hidden : sl.hidden && !/recording left/.test(sl.text), sl);
  }
  const shot = await call('Page.captureScreenshot', { format: 'png' });
  writeFileSync(`${prefix}-${name}.png`, Buffer.from(shot.data, 'base64'));
}

// theme toggle (system = light)
const bg = `getComputedStyle(document.body).backgroundColor`;
await ev(`localStorage.removeItem('color-scheme'), 1`); await load();
const bg0 = await ev(bg);
await ev(`document.getElementById('themeBtn').click(), 1`); await sleep(300);
const bg1 = await ev(bg), stored1 = await ev(`localStorage.getItem('color-scheme')`);
check('theme: toggle switches to dark', bg1 !== bg0 && stored1 === 'dark', { bg0, bg1, stored1 });
await load();
check('theme: choice survives reload', (await ev(bg)) === bg1, { after: await ev(bg) });
await ev(`document.getElementById('themeBtn').click(), 1`); await sleep(300);
const stored2 = await ev(`localStorage.getItem('color-scheme')`);
check('theme: back to system clears the stored choice', (await ev(bg)) === bg0 && stored2 === null, { stored2 });

// grid toggle
const grid = `({ hidden: document.getElementById('thirds').hidden, pressed: document.getElementById('gridBtn').getAttribute('aria-pressed') })`;
await ev(`document.getElementById('gridBtn').click(), 1`); await sleep(200);
const g1 = await ev(grid);
check('grid: on', g1.hidden === false && g1.pressed === 'true', g1);
await ev(`document.getElementById('gridBtn').click(), 1`); await sleep(200);
const g2 = await ev(grid);
check('grid: off', g2.hidden === true && g2.pressed === 'false', g2);

console.log(failed ? `${failed} FAILED` : 'ALL PASS');
ws.close();
process.exit(failed ? 1 : 0);
