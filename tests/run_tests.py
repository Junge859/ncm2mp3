#!/usr/bin/env python3
"""端到端测试：C 转换器输出必须与参考实现逐字节一致，并校验标签结构。"""
from __future__ import annotations

import json
import os
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import ncm_ref as R  # noqa: E402

BIN = ROOT / "dist" / "ncm2mp3"
FIX = ROOT / "tests" / "fixtures"
OUT = ROOT / "tests" / "out"

fails = []


def check(cond, msg):
    print(("  ✓ " if cond else "  ✗ ") + msg)
    if not cond:
        fails.append(msg)


def synchsafe(b: bytes) -> int:
    return (b[0] << 21) | (b[1] << 14) | (b[2] << 7) | b[3]


def read_id3(path: Path):
    data = path.read_bytes()
    assert data[:3] == b"ID3", "缺少 ID3 头"
    size = synchsafe(data[6:10])
    body = data[10:10 + size]
    frames = {}
    p = 0
    while p + 10 <= len(body):
        fid = body[p:p + 4]
        if not fid.strip(b"\x00"):
            break
        flen = struct.unpack(">I", body[p + 4:p + 8])[0]
        payload = body[p + 10:p + 10 + flen]
        frames[fid.decode()] = payload
        p += 10 + flen
    return frames, 10 + size


def decode_text(payload: bytes) -> str:
    if payload[:1] == b"\x01":
        enc = "utf-16"
        return payload[1:].decode(enc).rstrip("\x00")
    return payload[1:].decode("utf-8", "replace").rstrip("\x00")


def flac_frames_offset(path: Path) -> int:
    data = path.read_bytes()
    assert data[:4] == b"fLaC"
    p = 4
    last = False
    while not last:
        h = data[p]
        last = bool(h & 0x80)
        blen = int.from_bytes(data[p + 1:p + 4], "big")
        p += 4 + blen
    return p


def flac_tags(path: Path):
    data = path.read_bytes()
    p = 4
    tags, picture = {}, False
    while True:
        h = data[p]
        last = bool(h & 0x80)
        btype = h & 0x7F
        blen = int.from_bytes(data[p + 1:p + 4], "big")
        body = data[p + 4:p + 4 + blen]
        if btype == 4:
            q = 4 + struct.unpack("<I", body[:4])[0]
            n = struct.unpack("<I", body[q:q + 4])[0]
            q += 4
            for _ in range(n):
                ln = struct.unpack("<I", body[q:q + 4])[0]
                kv = body[q + 4:q + 4 + ln].decode("utf-8")
                k, _, v = kv.partition("=")
                tags[k] = v
                q += 4 + ln
        elif btype == 6:
            picture = True
        p += 4 + blen
        if last:
            break
    return tags, picture


def main() -> int:
    OUT.mkdir(parents=True, exist_ok=True)
    import shutil
    for f in OUT.glob("*"):
        if f.is_dir():
            shutil.rmtree(f)
        else:
            f.unlink()

    files = sorted(FIX.glob("*.ncm"))

    # ---------- 1. 批量转换 ----------
    print("\n[1] 批量转换 + 逐字节比对")
    subprocess.run([str(BIN), "-q", "-j", "4", "-o", str(OUT)] + [str(f) for f in files], check=True)

    for f in files:
        payload = (FIX / (f.name + ".payload")).read_bytes()
        info = R.parse(f.read_bytes())
        meta = info["meta"]
        fmt = (meta.get("format") or "").lower() or (
            "flac" if payload[:4] == b"fLaC" else "mp3")

        outs = list(OUT.glob(f"*.{fmt}"))
        title = meta.get("musicName")
        artist = ""
        if meta.get("artist"):
            artist = ", ".join(a[0] for a in meta["artist"] if isinstance(a, list))
        if title:
            expect_name = f"{artist} - {title}.{fmt}" if artist else f"{title}.{fmt}"
        else:
            expect_name = f"{f.stem}.{fmt}"
        target = outs and next((o for o in outs if o.name == expect_name), None)
        if target is None and title:
            cand = [o for o in outs if title.replace("/", "_") in o.name]
            target = cand[0] if cand else None
        check(target is not None, f"{f.name}: 找到输出文件 {target.name if target else '—'}")

        if target is None:
            continue
        data = target.read_bytes()
        if fmt == "mp3" and not data.startswith(b"ID3"):
            check(data == payload, f"{f.name}: 无元数据时不加标签、原样输出（{len(data)} B）")
            continue
        if fmt == "mp3":
            frames, taglen = read_id3(target)
            body = data[taglen:]
            check(body == payload[:len(body)], f"{f.name}: 音频与原始载荷一致（{len(body)} B）")
            if title:
                check(decode_text(frames.get("TIT2", b"\x00")) == title, f"{f.name}: TIT2 = {title}")
            if artist:
                check(decode_text(frames.get("TPE1", b"\x00")) == artist, f"{f.name}: TPE1 = {artist}")
            if meta.get("album"):
                check(decode_text(frames.get("TALB", b"\x00")) == meta["album"], f"{f.name}: TALB")
            has_cover_fixture = (FIX / (f.name + ".payload")).exists()
            if info["image"]:
                check("APIC" in frames, f"{f.name}: 已写入封面 APIC")
            check(not body.endswith(b"TAG" + bytes(125)), f"{f.name}: 已剥离尾部 ID3v1")
        else:
            frames_off = flac_frames_offset(target)
            body = data[frames_off:]
            expect_frames = payload[flac_frames_offset_bytes(payload):]
            check(body == expect_frames, f"{f.name}: FLAC 帧数据一致（{len(body)} B）")
            tags, pic = flac_tags(target)
            if title:
                check(tags.get("TITLE") == title, f"{f.name}: FLAC TITLE = {title}")
            if artist:
                check(tags.get("ARTIST") == artist, f"{f.name}: FLAC ARTIST = {artist}")

    # ---------- 2. --info ----------
    print("\n[2] --info 元信息")
    out = subprocess.run([str(BIN), "--info", str(FIX / "basic.ncm")],
                         capture_output=True, text=True, check=True).stdout.strip()
    j = json.loads(out)
    check(j["title"] == "夜航星 - 测试", "--info title")
    check(j["artist"] == "不才, Another", "--info artist")
    check(j["format"] == "mp3", "--info format")
    check(j["cover"] > 0, "--info cover")

    # ---------- 3. 与参考实现逐字节对照（无标签） ----------
    print("\n[3] 与 Python 参考实现对照")
    for f in files:
        ref = R.decode_file(str(f))
        one = OUT / ("nt_" + f.stem)
        one.mkdir(parents=True, exist_ok=True)
        subprocess.run([str(BIN), "-q", "--no-tags", "-o", str(one), str(f)], check=True)
        produced = [p for p in one.iterdir() if p.is_file()]
        if len(produced) != 1:
            check(False, f"{f.name}: --no-tags 输出文件数异常")
            continue
        check(produced[0].read_bytes() == ref["audio"],
              f"{f.name}: 与参考实现逐字节一致（{len(ref['audio'])} B, {ref['format']}）")

    print()
    if fails:
        print(f"\033[31m{fails.__len__()} 项失败\033[0m")
        return 1
    print("\033[32m全部通过\033[0m")
    return 0


def flac_frames_offset_bytes(data: bytes) -> int:
    assert data[:4] == b"fLaC"
    p, last = 4, False
    while not last:
        last = bool(data[p] & 0x80)
        blen = int.from_bytes(data[p + 1:p + 4], "big")
        p += 4 + blen
    return p


if __name__ == "__main__":
    raise SystemExit(main())
