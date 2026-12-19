#!/usr/bin/env node
/* screenshot.cjs — 在 Chrome headless 中转换 3 个夹具并截图（浅色 + 深色） */
const fs = require('fs');
const path = require('path');
const { spawn } = require('child_process');

const ROOT = path.resolve(__dirname, '..');
const CHROME = '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';
const PORT = 9334;

async function main() {
  const profile = '/tmp/ncm-shot-profile';
  fs.rmSync(profile, { recursive: true, force: true });
  const chrome = spawn(CHROME, [
    '--headless=new', `--remote-debugging-port=${PORT}`, `--user-data-dir=${profile}`,
    '--allow-file-access-from-files', '--disable-gpu', '--no-first-run', '--hide-scrollbars',
    '--force-device-scale-factor=2', '--window-size=1100,900', 'about:blank',
  ], { stdio: 'ignore' });
  const cleanup = () => { try { chrome.kill('SIGKILL'); } catch {} };
  process.on('exit', cleanup);

  let wsUrl = null;
  for (let i = 0; i < 60; i++) {
    try {
      const list = await (await fetch(`http://127.0.0.1:${PORT}/json/list`)).json();
      const page = list.find((t) => t.type === 'page');
      if (page) { wsUrl = page.webSocketDebuggerUrl; break; }
    } catch {}
    await new Promise((r) => setTimeout(r, 250));
  }
  const ws = new WebSocket(wsUrl);
  await new Promise((r, j) => { ws.onopen = r; ws.onerror = j; });
  let id = 0;
  const pending = new Map();
  ws.onmessage = (e) => {
    const m = JSON.parse(e.data);
    if (m.id && pending.has(m.id)) { pending.get(m.id)(m); pending.delete(m.id); }
  };
  const send = (method, params = {}) => new Promise((res, rej) => {
    const mid = ++id;
    pending.set(mid, (m) => (m.error ? rej(new Error(m.error.message)) : res(m.result)));
    ws.send(JSON.stringify({ id: mid, method, params }));
  });

  await send('Page.enable');
  await send('Runtime.enable');
  await send('Emulation.setDeviceMetricsOverride', { width: 1100, height: 900, deviceScaleFactor: 2, mobile: false });
  await send('Page.navigate', { url: 'file://' + path.join(ROOT, 'web/index.html') });
  await new Promise((r) => setTimeout(r, 700));

  const files = ['basic.ncm', 'flac.ncm', 'dj.ncm'].map((f) => ({
    name: f,
    b64: fs.readFileSync(path.join(ROOT, 'tests/fixtures', f)).toString('base64'),
  }));

  const expr = `(async () => {
    const items = ${JSON.stringify(files)};
    const dt = new DataTransfer();
    for (const it of items) {
      const bin = atob(it.b64);
      const u8 = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i);
      dt.items.add(new File([u8], it.name, { type: 'application/octet-stream' }));
    }
    document.getElementById('drop').dispatchEvent(new DragEvent('drop', { dataTransfer: dt, bubbles: true, cancelable: true }));
    const t0 = performance.now();
    while (performance.now() - t0 < 12000) {
      if (document.querySelectorAll('.right a').length >= items.length) break;
      await new Promise(r => setTimeout(r, 60));
    }
    return document.querySelectorAll('.right a').length;
  })()`;
  const done = await send('Runtime.evaluate', { expression: expr, awaitPromise: true, returnByValue: true });
  console.log('已完成下载项:', done.result.value);

  const shot = async (name, dark) => {
    await send('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-color-scheme', value: dark ? 'dark' : 'light' }] });
    await new Promise((r) => setTimeout(r, 250));
    const r = await send('Page.captureScreenshot', { format: 'png', captureBeyondViewport: true });
    fs.writeFileSync(name, Buffer.from(r.data, 'base64'));
    console.log('saved', name);
  };
  await shot('/tmp/ui-light.png', false);
  await shot('/tmp/ui-dark.png', true);
  cleanup();
}
main().catch((e) => { console.error(e); process.exit(1); });
