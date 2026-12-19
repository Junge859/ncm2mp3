#!/usr/bin/env python3
"""
ncm_ref.py — 纯 Python 的 NCM 参考实现（编码器 + 解码器），用作 C / WASM / JS 实现的对照基准。

NCM 容器结构（与 ncm.worthsee.com 所用 unlock-music 核心一致）：
    0x00  8   b"CTENFDAM"
    0x08  2   b"\\x01\\x70"（版本/标记，忽略）
    0x0A  4   u32le  key_len
          n   key_blob   : 每字节 ^ 0x64
          4   u32le meta_len
          m   meta_blob  : 每字节 ^ 0x63 → "163 key(Don't modify):" + base64(AES-ECB("music:"+json))
          4   u32le crc32
          5   padding
          4   u32le image_size          ← 实测偏移 +9；unlock-music 读取 +5（见说明）
      img_size 封面图 (JPEG/PNG)
          ..  音频，逐字节 ^ keybox[i & 255]

算法细节：
  * key   = AES-128-ECB-decrypt(key_blob ^ 0x64, CORE_KEY) 去掉 PKCS7 填充，再跳过前 17 字节 "neteasecloudmusic"
  * keybox= RC4-KSA(key) 后再做一次映射：kb[i] = S[(S[(i+1)&255] + (i+1))&255) ... ] 见 build_keybox()
  * 音频  = audio[i] ^ keybox[i & 255]   —— 周期 256，因此可用 32×u64 / 64×u32 批量异或
"""
from __future__ import annotations

import base64
import json
import struct
import sys
from pathlib import Path

CORE_KEY = bytes.fromhex("687a4852416d736f356b496e62617857")   # "hzHRAmso5kInbaxW"
META_KEY = bytes.fromhex("2331346C6A6B5F215C5D2630553C2728")   # "#14ljk_!\\]&0U<'("
MAGIC = b"CTENFDAM"
META_PREFIX = b"163 key(Don't modify):"

# ---------------------------------------------------------------- AES-128

SBOX = [
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
]
INV_SBOX = [0] * 256
for _i, _v in enumerate(SBOX):
    INV_SBOX[_v] = _i
RCON = [0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36]


def _xtime(a: int) -> int:
    a <<= 1
    return (a ^ 0x11B) & 0xFF if a & 0x100 else a


def _mul(a: int, b: int) -> int:
    r = 0
    while b:
        if b & 1:
            r ^= a
        a = _xtime(a)
        b >>= 1
    return r


class AES128:
    def __init__(self, key: bytes):
        assert len(key) == 16
        self.rk = self._expand(key)

    @staticmethod
    def _expand(key: bytes) -> list[list[int]]:
        w = [list(key[i:i+4]) for i in range(0, 16, 4)]
        for i in range(4, 44):
            t = list(w[i-1])
            if i % 4 == 0:
                t = t[1:] + t[:1]
                t = [SBOX[b] for b in t]
                t[0] ^= RCON[i // 4 - 1]
            w.append([w[i-4][j] ^ t[j] for j in range(4)])
        return [sum(w[4*r:4*r+4], []) for r in range(11)]

    def encrypt_block(self, block: bytes) -> bytes:
        s = [block[i] ^ self.rk[0][i] for i in range(16)]
        for rnd in range(1, 11):
            s = [SBOX[b] for b in s]
            # ShiftRows (state is column-major: s[c*4+r])
            s = [s[(c + r) % 4 * 4 + r] for c in range(4) for r in range(4)]
            if rnd != 10:
                t = []
                for c in range(4):
                    a = s[c*4:c*4+4]
                    t += [
                        _mul(a[0], 2) ^ _mul(a[1], 3) ^ a[2] ^ a[3],
                        a[0] ^ _mul(a[1], 2) ^ _mul(a[2], 3) ^ a[3],
                        a[0] ^ a[1] ^ _mul(a[2], 2) ^ _mul(a[3], 3),
                        _mul(a[0], 3) ^ a[1] ^ a[2] ^ _mul(a[3], 2),
                    ]
                s = t
            s = [s[i] ^ self.rk[rnd][i] for i in range(16)]
        return bytes(s)

    def decrypt_block(self, block: bytes) -> bytes:
        s = [block[i] ^ self.rk[10][i] for i in range(16)]
        for rnd in range(9, -1, -1):
            # InvShiftRows
            s = [s[((c - r) % 4) * 4 + r] for c in range(4) for r in range(4)]
            s = [INV_SBOX[b] for b in s]
            s = [s[i] ^ self.rk[rnd][i] for i in range(16)]
            if rnd != 0:
                t = []
                for c in range(4):
                    a = s[c*4:c*4+4]
                    t += [
                        _mul(a[0],14) ^ _mul(a[1],11) ^ _mul(a[2],13) ^ _mul(a[3],9),
                        _mul(a[0],9) ^ _mul(a[1],14) ^ _mul(a[2],11) ^ _mul(a[3],13),
                        _mul(a[0],13) ^ _mul(a[1],9) ^ _mul(a[2],14) ^ _mul(a[3],11),
                        _mul(a[0],11) ^ _mul(a[1],13) ^ _mul(a[2],9) ^ _mul(a[3],14),
                    ]
                s = t
        return bytes(s)

    def encrypt_ecb(self, data: bytes) -> bytes:
        pad = 16 - len(data) % 16
        data = data + bytes([pad]) * pad
        return b"".join(self.encrypt_block(data[i:i+16]) for i in range(0, len(data), 16))

    def decrypt_ecb(self, data: bytes) -> bytes:
        out = b"".join(self.decrypt_block(data[i:i+16]) for i in range(0, len(data), 16))
        return out[:-out[-1]] if out and 1 <= out[-1] <= 16 else out


def unpad(data: bytes) -> bytes:
    n = data[-1]
    return data[:-n] if 1 <= n <= 16 else data

# ---------------------------------------------------------------- keybox


def build_keybox(key: bytes) -> bytes:
    """key 为解密后的 16 字节（去掉 "neteasecloudmusic" 前缀后的部分）。"""
    S = list(range(256))
    j = 0
    for i in range(256):
        j = (S[i] + j + key[i % len(key)]) & 0xFF
        S[i], S[j] = S[j], S[i]
    out = bytearray(256)
    for i in range(256):
        a = (i + 1) & 0xFF
        b = S[a]
        out[i] = S[(b + a) & 0xFF]
    # 等价于 unlock-music: keybox[i] = S[(S[(i+1)&255] + (i+1)) & 255]
    return bytes(out)


def stream_xor(buf: bytearray, keybox: bytes, start: int = 0) -> bytearray:
    """大缓冲用大整数异或（接近 memcpy 速度），小缓冲走逐字节。"""
    n = len(buf)
    if n == 0:
        return buf
    if n < 4096:
        for i in range(n):
            buf[i] ^= keybox[(start + i) & 0xFF]
        return buf
    ks = (keybox * (n // 256 + 2))[start % 256:start % 256 + n]
    buf[:] = (int.from_bytes(buf, "big") ^ int.from_bytes(ks, "big")).to_bytes(n, "big")
    return buf


def keystream(keybox: bytes, n: int) -> bytes:
    return (keybox * (n // 256 + 1))[:n]

# ---------------------------------------------------------------- parse


def parse(raw: bytes, prefer_size_at: int | None = None) -> dict:
    """解析 NCM，返回密钥盒 / 元信息 / 音频偏移。"""
    if raw[:8] != MAGIC:
        raise ValueError("不是有效的 NCM 文件（magic 不匹配）")
    off = 10
    key_len = struct.unpack_from("<I", raw, off)[0]; off += 4
    key_blob = bytes(b ^ 0x64 for b in raw[off:off+key_len]); off += key_len
    key_plain = AES128(CORE_KEY).decrypt_ecb(key_blob)
    key = key_plain[17:]
    keybox = build_keybox(key)

    meta = {}
    meta_len = struct.unpack_from("<I", raw, off)[0]; off += 4
    if meta_len:
        meta_blob = bytes(b ^ 0x63 for b in raw[off:off+meta_len]); off += meta_len
        payload = base64.b64decode(meta_blob[22:])
        text = AES128(META_KEY).decrypt_ecb(payload).decode("utf-8", "replace")
        body = text[text.index(":") + 1:]
        meta = json.loads(body)
        if "mainMusic" in meta:
            meta = meta["mainMusic"]

    crc = struct.unpack_from("<I", raw, off)[0]
    # 各实现读取 image_size 的位置略有差异：+5（unlock-music）、+4、+9（ncmdump 系）。
    # 统一用音频魔数打分自适应，避免任何单一约定失效。
    def looks_audio(p: int) -> int:
        if p + 4 > len(raw):
            return -2
        head = raw[p:p + 4]
        if head in (b"fLaC", b"ID3\x03", b"ID3\x02", b"ID3\x04", b"OggS", b"RIFF"):
            return 3
        if head[0] == 0xFF and (head[1] & 0xE0) == 0xE0:
            return 3
        if raw[p + 4:p + 8] == b"ftyp":
            return 3
        if head[:2] in (b"\xff\xd8", b"\x89P") or head == b"\x00\x00\x00\x00":
            return -1          # 看起来还是封面 / 填充
        return 0

    candidates = []
    for size_at in ((prefer_size_at,) if prefer_size_at else (5, 4, 9)):
        img_size = struct.unpack_from("<I", raw, off + size_at)[0]
        cand = off + 13 + img_size
        if cand <= len(raw):
            candidates.append((looks_audio(cand), size_at, img_size, cand))
    candidates.sort(key=lambda c: (-c[0], c[1] != 5))
    score, size_at, img_size, audio_off = candidates[0] if candidates else (0, 5, 0, off + 13)
    image = raw[off + 13:off + 13 + img_size] if img_size else b""
    return dict(keybox=keybox, meta=meta, image=image, audio_off=audio_off,
                size_at=size_at, crc=crc)

# ---------------------------------------------------------------- decode


def decode_file(src: str, dst: str | None = None) -> dict:
    raw = Path(src).read_bytes()
    info = parse(raw)
    audio = bytearray(raw[info["audio_off"]:])
    stream_xor(audio, info["keybox"])
    fmt = (info["meta"].get("format") or "").lower()
    if not fmt:
        head = bytes(audio[:8])
        fmt = ("flac" if head[:4] == b"fLaC" else
               "ogg" if head[:4] == b"OggS" else
               "wav" if head[:4] == b"RIFF" else
               "m4a" if head[4:8] == b"ftyp" else "mp3")
    return dict(audio=bytes(audio), meta=info["meta"], image=info["image"],
                format=fmt, audio_off=info["audio_off"], size_at=info["size_at"])

# ---------------------------------------------------------------- encode (fixtures)


def encode(payload: bytes, meta: dict, image: bytes = b"",
           key: bytes = bytes(range(16)), size_at: int = 5) -> bytes:
    """生成 NCM 容器，供测试用。"""
    core = AES128(CORE_KEY)
    key_plain = b"neteasecloudmusic" + key
    key_blob = core.encrypt_ecb(key_plain)
    key_blob = bytes(b ^ 0x64 for b in key_blob)

    body = ("music:" + json.dumps(meta, ensure_ascii=False)).encode("utf-8")
    meta_enc = AES128(META_KEY).encrypt_ecb(body)
    meta_blob = META_PREFIX + base64.b64encode(meta_enc)
    meta_blob = bytes(b ^ 0x63 for b in meta_blob)

    keybox = build_keybox(key)
    audio = bytearray(payload)
    stream_xor(audio, keybox)

    out = bytearray()
    out += MAGIC + b"\x01\x70"
    out += struct.pack("<I", len(key_blob)) + key_blob
    out += struct.pack("<I", len(meta_blob)) + meta_blob
    out += struct.pack("<I", 0x12345678)          # crc32（不校验）
    # 结构：crc(4) + 1 字节 + size(4) + 4 字节 + 封面   → size 位于 +5
    #       crc(4) + 5 字节      + size(4) + 封面     → size 位于 +9
    if size_at == 5:
        out += b"\x00" + struct.pack("<I", len(image)) + b"\x00" * 4
    else:
        out += b"\x00" * 5 + struct.pack("<I", len(image))
    out += image
    out += audio
    return bytes(out)


# ---------------------------------------------------------------- CLI


def main() -> int:
    if len(sys.argv) < 3:
        print("用法: ncm_ref.py decode <in.ncm> [out.bin]", file=sys.stderr)
        print("      ncm_ref.py dump   <in.ncm>", file=sys.stderr)
        return 2
    cmd, src = sys.argv[1], sys.argv[2]
    if cmd == "decode":
        res = decode_file(src)
        out = sys.argv[3] if len(sys.argv) > 3 else str(Path(src).with_suffix("." + res["format"]))
        Path(out).write_bytes(res["audio"])
        print(f"{src} -> {out}  {len(res['audio'])} bytes  format={res['format']}")
    elif cmd == "dump":
        raw = Path(src).read_bytes()
        info = parse(raw)
        meta = {k: v for k, v in info["meta"].items() if k != "albumPic"}
        print(json.dumps({"size": len(raw), "audio_off": info["audio_off"],
                          "size_at": info["size_at"], "image": len(info["image"]),
                          "keybox": info["keybox"].hex()[:32] + "…",
                          "meta": meta}, ensure_ascii=False, indent=2))
    else:
        print("未知命令", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
