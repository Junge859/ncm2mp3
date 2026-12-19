#!/usr/bin/env python3
"""生成 NCM 测试夹具（真实结构的 MP3 / FLAC 载荷 + 元数据 + 封面）。"""
from __future__ import annotations

import os
import random
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import ncm_ref as R  # noqa: E402

FIX = ROOT / "tests" / "fixtures"


def mp3_frames(n: int = 60) -> bytes:
    """MPEG-1 Layer III, 128 kbps, 44.1 kHz 的合法帧头 + 零填充帧体。"""
    out = bytearray()
    for _ in range(n):
        out += b"\xff\xfb\x90\x00"
        out += bytes(413)
    return bytes(out)


def flac_stream(payload_frames: bytes) -> bytes:
    """fLaC + STREAMINFO + VORBIS_COMMENT(last) + 伪帧数据。"""
    si = bytearray(34)
    struct.pack_into(">HH", si, 0, 4096, 4096)      # min/max block size
    struct.pack_into(">I", si, 10, 44100 << 12)      # 20bit sample rate + 3bit channels + 5bit bps
    struct.pack_into(">Q", si, 18, 0)                # total samples (36bit) 高位
    body = bytes(si)
    vc_vendor = b"fixture"
    comments = ["TITLE=旧标题".encode(), "ARTIST=旧艺术家".encode()]
    vc = struct.pack("<I", len(vc_vendor)) + vc_vendor + struct.pack("<I", len(comments))
    for c in comments:
        vc += struct.pack("<I", len(c)) + c
    return (b"fLaC"
            + bytes([0x00]) + len(body).to_bytes(3, "big") + body
            + bytes([0x84]) + len(vc).to_bytes(3, "big") + vc   # 0x84 = last + type 4
            + payload_frames)


def jpeg_stub(size: int = 4096) -> bytes:
    rnd = random.Random(7)
    return b"\xff\xd8\xff\xe0\x00\x10JFIF\x00" + bytes(rnd.randrange(256) for _ in range(size)) + b"\xff\xd9"


def main() -> int:
    FIX.mkdir(parents=True, exist_ok=True)
    rnd = random.Random(42)

    meta_mp3 = {
        "musicName": "夜航星 - 测试",
        "artist": [["不才", 123], ["Another", 456]],
        "album": "夜航星",
        "format": "mp3",
        "albumPic": "http://p1.music.126.net/cover.jpg",
    }
    meta_flac = {
        "musicName": "FLAC 无损曲目",
        "artist": [["歌手甲", 1]],
        "album": "无损专辑",
        "format": "flac",
    }
    meta_dj = {
        "mainMusic": {
            "musicName": "电台节目",
            "artist": [["主播", 9]],
            "album": "电台",
            "format": "mp3",
        }
    }

    mp3 = mp3_frames(60) + b"TAG" + bytes(125)        # 末尾带 ID3v1，验证剥离
    flac = flac_stream(bytes(rnd.randrange(256) for _ in range(20000)))
    cover = jpeg_stub()

    cases = [
        ("basic.ncm", mp3, meta_mp3, cover, 5),
        ("flac.ncm", flac, meta_flac, b"", 9),
        ("dj.ncm", mp3, meta_dj, b"", 5),
        ("nometa.ncm", mp3, {}, b"", 5),
        ("cover_only.ncm", mp3, {"musicName": "", "artist": [], "format": "mp3"}, cover, 5),
    ]
    for name, payload, meta, img, size_at in cases:
        data = R.encode(payload, meta, img, size_at=size_at)
        (FIX / name).write_bytes(data)
        (FIX / (name + ".payload")).write_bytes(payload)
        print(f"{name:18s} {len(data)/1024:8.1f} KB  payload={len(payload)/1024:.1f} KB  size_at={size_at}")

    # 大文件基准（可选，--big）
    if "--big" in sys.argv:
        big = bytes(rnd.randrange(256) for _ in range(1 << 20)) * 200   # 200 MB
        data = R.encode(big, meta_mp3, cover, size_at=5)
        (ROOT / "tests" / "big.ncm").write_bytes(data)
        (ROOT / "tests" / "big.payload").write_bytes(big)
        print(f"big.ncm            {len(data)/1048576:.1f} MB")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
