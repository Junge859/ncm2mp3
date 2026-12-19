#!/usr/bin/env node
/* js_core_test.mjs — 从 web/index.html 抽出 Worker 核心，在 Node 中喂入夹具，
 * 与原生 C 版本的输出逐字节对比。这是两端算法一致性的硬验证。 */
const fs = require('fs');
const path = require('path');
const { execFileSync } = require('child_process');

const ROOT = path.resolve(__dirname, '..');
const BIN = path.join(ROOT, 'dist/ncm2mp3');
const FIX = path.join(ROOT, 'tests/fixtures');

const html = fs.readFileSync(path.join(ROOT, 'web/index.html'), 'utf8');
const core = html.split('/* BEGIN CORE */')[1].split('/* END CORE */')[0];

const sandbox = { onmessage: null, postMessage() {} };
const factory = new Function('self', 'performance', 'atob', 'TextDecoder', 'TextEncoder',
  core + '\nreturn { parseNcm, convertFile, detectFormat, buildK32 };');
const api = factory(sandbox, performance, atob, TextDecoder, TextEncoder);

const u32le = (b, o) => (b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24)) >>> 0;

function fakeFile(name, buf) {
  return {
    name,
    size: buf.length,
    slice(start, end) {
      const s = Math.max(0, Math.min(start, buf.length));
      const e = Math.max(s, Math.min(end, buf.length));
      const part = buf.subarray(s, e);
      return { arrayBuffer: async () => part.buffer.slice(part.byteOffset, part.byteOffset + part.length) };
    },
  };
}

function sanitize(name) {
  return name.replace(/[\x00-\x1f\/\\:*?"<>|]/g, '_').replace(/[ .]+$/, '') || 'output';
}

(async () => {
  const outC = path.join(ROOT, 'tests/out_js');
  fs.rmSync(outC, { recursive: true, force: true });
  fs.mkdirSync(outC, { recursive: true });

  const files = fs.readdirSync(FIX).filter((f) => f.endsWith('.ncm')).sort();
  execFileSync(BIN, ['-q', '-o', outC, ...files.map((f) => path.join(FIX, f))], { stdio: 'inherit' });

  let fails = 0;
  for (const f of files) {
    const buf = new Uint8Array(fs.readFileSync(path.join(FIX, f)));
    const file = fakeFile(f, buf);
    let res;
    try {
      res = await api.convertFile(file, { tags: true, cover: true }, () => {});
    } catch (e) {
      console.log(`✗ ${f}: JS 转换异常 ${e.message}`);
      fails++;
      continue;
    }
    const jsBuf = Buffer.from(res.buffer);
    const cands = fs.readdirSync(outC).filter((x) => x === res.name);
    if (!cands.length) {
      console.log(`✗ ${f}: C 侧没有同名输出 ${res.name}`);
      fails++;
      continue;
    }
    const cBuf = fs.readFileSync(path.join(outC, res.name));
    const same = jsBuf.equals(cBuf);
    console.log(`${same ? '✓' : '✗'} ${f.padEnd(18)} ${res.fmt}  JS ${jsBuf.length} B / C ${cBuf.length} B  ${same ? '逐字节一致' : '不一致'}`);
    if (!same) {
      fails++;
      let i = 0;
      while (i < Math.min(jsBuf.length, cBuf.length) && jsBuf[i] === cBuf[i]) i++;
      console.log(`   首个差异 @${i}: JS=${jsBuf.slice(i, i + 8).toString('hex')} C=${cBuf.slice(i, i + 8).toString('hex')}`);
    }
  }

  /* 大文件吞吐（JS 端） */
  const bigPath = path.join(ROOT, 'tests/big.ncm');
  if (fs.existsSync(bigPath)) {
    const buf = new Uint8Array(fs.readFileSync(bigPath));
    const file = fakeFile('big.ncm', buf);
    const t0 = performance.now();
    const res = await api.convertFile(file, { tags: false, cover: false }, () => {});
    const dt = (performance.now() - t0) / 1000;
    const mb = res.buffer.byteLength / 1048576;
    console.log(`\nJS 端 200MB 端到端: ${dt.toFixed(2)} s  ${(mb / dt).toFixed(0)} MB/s（含 slice 复制与 Blob 组装成本）`);
  }

  console.log(fails ? `\n${fails} 项不一致` : '\nJS 与 C 输出完全一致');
  process.exit(fails ? 1 : 0);
})();
