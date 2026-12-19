#!/usr/bin/env node
/* browser_smoke.cjs — 用真实 Chrome（headless + CDP）跑一遍页面：
 * 拖入夹具 → Worker 解密 → 生成 Blob → 校验下载链接内容与 C 版一致。 */
const fs = require('fs');
const path = require('path');
const { spawn, execFileSync } = require('child_process');

const ROOT = path.resolve(__dirname, '..');
const CHROME = '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';
const PORT = 9333;
const FIX = path.join(ROOT, 'tests/fixtures/basic.ncm');
const REF = path.join(ROOT, 'tests/out_js/不才, Another - 夜航星 - 测试.mp3');

const fnv = (buf) => { let h = 0x811c9dc5; for (const b of buf) { h ^= b; h = (h * 0x01000193) >>> 0; } return h; };

async function main() {
  if (!fs.existsSync(CHROME)) { console.log('未找到 Chrome，跳过浏览器冒烟测试'); return 0; }
  const profile = '/tmp/ncm-chrome-profile';
  fs.rmSync(profile, { recursive: true, force: true });

  const chrome = spawn(CHROME, [
    '--headless=new', `--remote-debugging-port=${PORT}`, `--user-data-dir=${profile}`,
    '--allow-file-access-from-files', '--disable-gpu', '--no-first-run',
    '--no-default-browser-check', '--disable-extensions', 'about:blank',
  ], { stdio: 'ignore' });

  const cleanup = () => { try { chrome.kill('SIGKILL'); } catch {} };
  process.on('exit', cleanup);

  let wsUrl = null;
  for (let i = 0; i < 60; i++) {
    try {
      const r = await fetch(`http://127.0.0.1:${PORT}/json/list`);
      const list = await r.json();
      const page = list.find((t) => t.type === 'page');
      if (page) { wsUrl = page.webSocketDebuggerUrl; break; }
    } catch {}
    await new Promise((r) => setTimeout(r, 250));
  }
  if (!wsUrl) { console.log('无法连接 Chrome CDP'); cleanup(); return 1; }

  const ws = new WebSocket(wsUrl);
  await new Promise((r, j) => { ws.onopen = r; ws.onerror = j; });
  let id = 0;
  const pending = new Map();
  const logs = [];
  ws.onmessage = (e) => {
    const m = JSON.parse(e.data);
    if (m.id && pending.has(m.id)) { pending.get(m.id)(m); pending.delete(m.id); }
    if (m.method === 'Runtime.consoleAPICalled') {
      logs.push((m.params.args || []).map((a) => a.value ?? a.description ?? '').join(' '));
    }
    if (m.method === 'Runtime.exceptionThrown') {
      logs.push('EXCEPTION ' + (m.params.exceptionDetails?.text || '') + ' ' +
        (m.params.exceptionDetails?.exception?.description || ''));
    }
  };
  const send = (method, params = {}) => new Promise((res, rej) => {
    const mid = ++id;
    pending.set(mid, (m) => (m.error ? rej(new Error(method + ': ' + m.error.message)) : res(m.result)));
    ws.send(JSON.stringify({ id: mid, method, params }));
  });

  await send('Runtime.enable');
  await send('Page.enable');
  const url = 'file://' + path.join(ROOT, 'web/index.html');
  await send('Page.navigate', { url });
  await new Promise((r) => setTimeout(r, 800));

  const b64 = fs.readFileSync(FIX).toString('base64');
  if (!fs.existsSync(REF)) {
    const outDir = path.join(ROOT, 'tests/out_js');
    fs.mkdirSync(outDir, { recursive: true });
    execFileSync(path.join(ROOT, 'dist/ncm2mp3'), ['-q', '-o', outDir, FIX]);
  }
  const ref = fs.readFileSync(REF);
  const refHash = fnv(ref);

  const expr = `(async () => {
    const b64 = ${JSON.stringify(b64)};
    const bin = atob(b64);
    const u8 = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i);
    const file = new File([u8], 'basic.ncm', { type: 'application/octet-stream' });
    const dt = new DataTransfer();
    dt.items.add(file);
    const drop = document.getElementById('drop');
    drop.dispatchEvent(new DragEvent('drop', { dataTransfer: dt, bubbles: true, cancelable: true }));
    const t0 = performance.now();
    let link = null;
    while (performance.now() - t0 < 15000) {
      link = document.querySelector('.right a');
      if (link) break;
      const st = document.querySelector('.status.err');
      if (st) return { error: st.textContent };
      await new Promise(r => setTimeout(r, 50));
    }
    if (!link) return { error: 'timeout', status: document.querySelector('.status')?.textContent };
    const ab = await (await fetch(link.href)).arrayBuffer();
    const buf = new Uint8Array(ab);
    let h = 0x811c9dc5;
    for (let i = 0; i < buf.length; i++) { h ^= buf[i]; h = (h * 0x01000193) >>> 0; }
    return {
      name: link.download,
      size: buf.length,
      hash: h,
      title: document.querySelector('.name').textContent,
      badge: document.querySelector('.badge').textContent,
      ms: performance.now() - t0,
    };
  })()`;

  const res = await send('Runtime.evaluate', { expression: expr, awaitPromise: true, returnByValue: true });
  const v = res.result?.value;

  let fails = 0;
  const check = (ok, msg) => { console.log((ok ? '  ✓ ' : '  ✗ ') + msg); if (!ok) fails++; };

  console.log('\n浏览器端到端（Chrome headless）');
  if (!v || v.error) {
    console.log('  ✗ 页面报错: ' + (v && v.error));
    if (logs.length) console.log('    console: ' + logs.slice(-5).join(' | '));
    cleanup(); return 1;
  }
  check(v.name === '不才, Another - 夜航星 - 测试.mp3', '文件名: ' + v.name);
  check(v.size === ref.length, `输出大小 ${v.size} B（预期 ${ref.length} B）`);
  check(v.hash === refHash, '内容 FNV 校验与 C 版一致');
  check(v.badge === 'MP3', '格式徽标: ' + v.badge);
  check(/夜航星/.test(v.title), '标题行: ' + v.title);
  console.log(`  · 页面耗时 ${v.ms.toFixed(0)} ms`);
  if (logs.length) console.log('  · console: ' + logs.slice(-3).join(' | '));

  cleanup();
  return fails ? 1 : 0;
}

main().then((c) => process.exit(c)).catch((e) => { console.error(e); process.exit(1); });
