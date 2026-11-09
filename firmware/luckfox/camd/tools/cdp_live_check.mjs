// Live-view check of a running camd page through the Chrome DevTools protocol: prints the player
// state at t=3 s and t=6 s (expect live "ok", currentTime advancing ~3 s, readyState 4) and saves a screenshot.
// usage: google-chrome --headless=new --autoplay-policy=no-user-gesture-required --remote-debugging-port=9333 \
//          --user-data-dir=build/chrome-prof http://127.0.0.1:8090/ &
//        node --experimental-websocket tools/cdp_live_check.mjs 9333 build/live.png
const [port, out] = process.argv.slice(2);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let targets;
for (let i = 0; i < 50; i++) {
  try { targets = await (await fetch(`http://127.0.0.1:${port}/json`)).json(); if (targets.some(t => t.type === 'page')) break; } catch {}
  await sleep(200);
}
const page = targets.find((t) => t.type === 'page');
const ws = new WebSocket(page.webSocketDebuggerUrl);
await new Promise((r) => ws.addEventListener('open', r));
let id = 0; const pending = new Map();
ws.addEventListener('message', (ev) => { const m = JSON.parse(ev.data); if (pending.has(m.id)) { pending.get(m.id)(m.result); pending.delete(m.id); } });
const call = (method, params = {}) => new Promise((r) => { const i = ++id; pending.set(i, r); ws.send(JSON.stringify({ id: i, method, params })); });
const evalJs = async (expr) => (await call('Runtime.evaluate', { expression: expr, returnByValue: true })).result.value;
const probe = `(() => { const v = document.getElementById('live'); const b = v.buffered;
  return { live: document.body.dataset.live, res: document.getElementById('vfRes').textContent,
    t: +v.currentTime.toFixed(2), paused: v.paused, ready: v.readyState, w: v.videoWidth, h: v.videoHeight,
    buffered: b.length ? [+b.start(0).toFixed(2), +b.end(b.length-1).toFixed(2)] : [],
    delay: document.getElementById('vfDelay').textContent, box: [v.clientWidth, v.clientHeight], err: v.error && v.error.message }; })()`;
await sleep(3000);
console.log('t=3s', JSON.stringify(await evalJs(probe)));
await sleep(3000);
console.log('t=6s', JSON.stringify(await evalJs(probe)));
const shot = await call('Page.captureScreenshot', { format: 'png' });
(await import('fs')).writeFileSync(out, Buffer.from(shot.data, 'base64'));
ws.close();
