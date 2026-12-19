#!/usr/bin/env node
/* bench.js — 对比三种实现的热路径吞吐：
 *   1. 原版站点风格：Uint8Array 逐字节 ^ keybox[i & 255]
 *   2. 本项目的 Web 核心：Uint32Array 展开异或
 *   3. 本项目的原生 C 版本
 */
const fs = require('fs');
const { execFileSync } = require('child_process');
const path = require('path');

const ROOT = path.resolve(__dirname, '..');
const KEY = Buffer.from('000102030405060708090a0b0c0d0e0f', 'hex');

function buildKeybox(key) {
  const S = new Uint8Array(256);
  for (let i = 0; i < 256; i++) S[i] = i;
  let j = 0;
  for (let i = 0; i < 256; i++) {
    j = (S[i] + j + key[i % key.length]) & 0xff;
    const t = S[i]; S[i] = S[j]; S[j] = t;
  }
  const kb = new Uint8Array(256);
  for (let i = 0; i < 256; i++) {
    const a = (i + 1) & 0xff, b = S[a];
    kb[i] = S[(b + a) & 0xff];
  }
  return kb;
}

const KB = buildKeybox(KEY);
const k32 = new Uint32Array(64);
for (let i = 0; i < 64; i++) {
  k32[i] = KB[i * 4] | (KB[i * 4 + 1] << 8) | (KB[i * 4 + 2] << 16) | (KB[i * 4 + 3] << 24);
}

function byteLoop(u8) {
  const n = u8.length;
  for (let i = 0; i < n; i++) u8[i] ^= KB[i & 255];
}

function wordLoop(buf) {
  const u32 = new Uint32Array(buf, 0, buf.byteLength >> 2);
  const n = u32.length;
  let i = 0;
  for (; i + 64 <= n; i += 64) {
    for (let k = 0; k < 64; k++) u32[i + k] ^= k32[k];
  }
  for (; i < n; i++) u32[i] ^= k32[i & 63];
  const tail = buf.byteLength & 3;
  if (tail) {
    const u8 = new Uint8Array(buf, buf.byteLength - tail, tail);
    for (let k = 0; k < tail; k++) u8[k] ^= KB[k];
  }
}

function bench(name, fn, bytes) {
  const t0 = process.hrtime.bigint();
  fn();
  const dt = Number(process.hrtime.bigint() - t0) / 1e9;
  const mbps = bytes / 1048576 / dt;
  console.log(`  ${name.padEnd(34)} ${dt.toFixed(4)} s   ${mbps.toFixed(0)} MB/s`);
  return mbps;
}

const SIZE = 100 * 1024 * 1024;
const BIG = path.join(ROOT, 'tests/big.payload');
if (!fs.existsSync(BIG)) { console.log('缺少 tests/big.payload，请先运行: python3 tests/make_fixtures.py --big'); process.exit(1); }
const src = fs.readFileSync(BIG).subarray(0, SIZE);
console.log(`\n热路径基准：${(SIZE / 1048576).toFixed(0)} MB\n`);

const a = Uint8Array.from(src);
const b = new Uint8Array(a);          // 独立副本
console.log('  1) 原版逐字节 Uint8Array');
const s1 = bench('字节循环 ^ keybox[i&255]', () => byteLoop(a), SIZE);

console.log('  2) 本项目 Uint32Array 展开');
const s2 = bench('32 位字 + 64 路展开', () => wordLoop(b.buffer), SIZE);

const okSame = Buffer.compare(Buffer.from(a), Buffer.from(b)) === 0;
console.log(`  两种实现结果一致: ${okSame ? '是' : '否'}\n`);

const fileMB = fs.statSync(path.join(ROOT, 'tests/big.ncm')).size / 1048576;
let tdone = Infinity;
for (let i = 0; i < 3; i++) {
  const out = '/tmp/bench_c' + i;
  fs.rmSync(out, { recursive: true, force: true });
  const tin = process.hrtime.bigint();
  execFileSync(path.join(ROOT, 'dist/ncm2mp3'), ['-q', '--no-tags', '-o', out, path.join(ROOT, 'tests/big.ncm')]);
  tdone = Math.min(tdone, Number(process.hrtime.bigint() - tin) / 1e9);
}
console.log('  3) 原生 C（含读盘/写盘）');
console.log(`  ${'端到端 200MB（取 3 次最好）'.padEnd(31)} ${tdone.toFixed(4)} s   ${(fileMB / tdone).toFixed(0)} MB/s`);

console.log(`\n  热路径加速: ${(s2 / s1).toFixed(1)}×（32 位展开 vs 逐字节）`);
console.log(`  原生端到端: ${(fileMB / tdone).toFixed(0)} MB/s（含读盘写盘）`);
