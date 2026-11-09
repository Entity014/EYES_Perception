// End-to-end UI check of a running camd page through the Chrome DevTools protocol:
// record 25 s, stop, list, play the joined session and seek, download, delete a part and the session.
// usage: google-chrome --headless=new --autoplay-policy=no-user-gesture-required --remote-debugging-port=9340 \
//          --user-data-dir=build/chrome-e2e http://127.0.0.1:8091/ &
//        node --experimental-websocket tools/cdp_record_check.mjs 9340 build/e2e.png
// Run camd with segment_sec=10 so 25 s gives three parts.
const [port, shot] = process.argv.slice(2);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let t; for (let i = 0; i < 50; i++) { try { t = await (await fetch(`http://127.0.0.1:${port}/json`)).json(); if (t.some(x => x.type === 'page')) break; } catch {} await sleep(200); }
const ws = new WebSocket(t.find(x => x.type === 'page').webSocketDebuggerUrl); await new Promise(r => ws.addEventListener('open', r));
let id = 0; const pend = new Map(); ws.addEventListener('message', e => { const m = JSON.parse(e.data); if (pend.has(m.id)) { pend.get(m.id)(m.result); pend.delete(m.id); } });
const call = (method, params = {}) => new Promise(r => { const i = ++id; pend.set(i, r); ws.send(JSON.stringify({ id: i, method, params })); });
const ev = async (expr) => { const r = await call('Runtime.evaluate', { expression: expr, awaitPromise: true, returnByValue: true }); if (r.exceptionDetails) return { EXC: r.exceptionDetails.exception?.description }; return r.result.value; };
const ui = `(() => ({ rec: document.body.dataset.rec, live: document.body.dataset.live, space: document.body.dataset.space, clock: document.body.dataset.clock,
  btn: document.getElementById('recLabel').textContent, btnDisabled: document.getElementById('recBtn').disabled,
  sub: document.getElementById('recSub').textContent, clockTxt: document.getElementById('recClock').textContent,
  store: document.getElementById('storeUsed').textContent, left: document.getElementById('storeLeft').textContent,
  files: [...document.querySelectorAll('#files .session')].map(li => li.querySelector('.srow').innerText.replace(/\\s+/g,' ').trim()),
  parts: document.querySelectorAll('#files .part').length }))()`;
await sleep(4000);
console.log('start  ', JSON.stringify(await ev(ui)));
await ev(`document.getElementById('recBtn').click(), 1`);
await sleep(25000);
console.log('rec 25s', JSON.stringify(await ev(ui)));
await ev(`document.getElementById('recBtn').click(), 1`);
await sleep(3000);
console.log('stopped', JSON.stringify(await ev(ui)));
// play the whole session and seek
console.log('play   ', JSON.stringify(await ev(`new Promise(res => { const b = document.querySelector('#files .session .srow [data-act="play"]'); b.click();
  const v = document.getElementById('playerVideo'); const t0 = performance.now();
  v.addEventListener('loadedmetadata', () => { const d = v.duration; v.addEventListener('seeked', () => res({ open: document.getElementById('player').open, src: v.getAttribute('src'), duration: d, seekedTo: v.currentTime, ms: Math.round(performance.now() - t0), sub: document.getElementById('playerSub').textContent }), { once: true }); v.currentTime = 15; }, { once: true });
  setTimeout(() => res({ timeout: true, ready: v.readyState, err: v.error && v.error.message }), 8000); })`)));
await ev(`document.getElementById('player').close(), 1`);
// download link
console.log('dl     ', JSON.stringify(await ev(`(async () => { const a = document.querySelector('#files .session .srow [data-act="dl"]'); const r = await fetch(a.href); const b = await r.arrayBuffer();
  return { href: a.getAttribute('href'), status: r.status, disp: r.headers.get('content-disposition'), bytes: b.byteLength }; })()`)));
// expand and delete one part, then the session
await ev(`document.querySelector('#files .session .disc').click(), 1`); await sleep(300);
console.log('expand ', JSON.stringify(await ev(ui)));
await ev(`document.querySelector('#files .part [data-act="del"]').click(), 1`); await sleep(300);
console.log('confirm', JSON.stringify(await ev(`({ open: document.getElementById('confirm').open, title: document.getElementById('confirmTitle').textContent })`)));
await ev(`document.querySelector('#confirm button[value="delete"]').click(), 1`); await sleep(1500);
console.log('delpart', JSON.stringify(await ev(ui)));
await ev(`document.querySelector('#files .session .srow [data-act="del"]').click(), 1`); await sleep(300);
await ev(`document.querySelector('#confirm button[value="delete"]').click(), 1`); await sleep(1500);
console.log('delsess', JSON.stringify(await ev(ui)));
const s = await call('Page.captureScreenshot', { format: 'png' });
(await import('fs')).writeFileSync(shot, Buffer.from(s.data, 'base64'));
ws.close();
