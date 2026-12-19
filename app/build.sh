#!/bin/bash
# build.sh — 编译 macOS 应用、生成图标、签名并安装到「应用程序」
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

APPNAME="NCM 转换器"
BUILD="$ROOT/build"
APP="$ROOT/dist/$APPNAME.app"
mkdir -p "$BUILD"

# 1) 图标（仓库自带 app/icon-1024.png；缺失时才用 Chrome 重新渲染）
ICON_SRC="$ROOT/app/icon-1024.png"
if [ ! -f "$ICON_SRC" ]; then
  node app/make_icon.cjs
  ICON_SRC="$BUILD/icon-1024.png"
fi
ICONSET="$BUILD/AppIcon.iconset"
rm -rf "$ICONSET"; mkdir -p "$ICONSET"
for s in 16 32 128 256 512; do
  sips -z "$s" "$s" "$ICON_SRC" --out "$ICONSET/icon_${s}x${s}.png" >/dev/null
  d=$((s * 2))
  sips -z "$d" "$d" "$ICON_SRC" --out "$ICONSET/icon_${s}x${s}@2x.png" >/dev/null
done
iconutil -c icns "$ICONSET" -o "$BUILD/AppIcon.icns"

# 2) 编译
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
swiftc -O -swift-version 5 \
  -framework Cocoa -framework WebKit \
  -o "$APP/Contents/MacOS/NCMConverter" app/main.swift
cp app/Info.plist "$APP/Contents/Info.plist"
cp web/index.html "$APP/Contents/Resources/index.html"
cp "$BUILD/AppIcon.icns" "$APP/Contents/Resources/AppIcon.icns"

# 3) 临时签名（本机构建，双击不被 Gatekeeper 拦）
codesign --force --deep --sign - "$APP" >/dev/null 2>&1 || true

# 4) 安装
DEST=/Applications
if [ -w "$DEST" ]; then
  rm -rf "$DEST/$APPNAME.app"
  cp -R "$APP" "$DEST/"
  echo "已安装: $DEST/$APPNAME.app"
else
  mkdir -p "$HOME/Applications"
  rm -rf "$HOME/Applications/$APPNAME.app"
  cp -R "$APP" "$HOME/Applications/"
  echo "已安装: $HOME/Applications/$APPNAME.app"
fi

echo "== 自测 1（MP3 + 标签） =="
rm -rf /tmp/ncm_appout && NCM_SELFTEST_DIR=/tmp/ncm_appout \
  "$APP/Contents/MacOS/NCMConverter" --selftest tests/fixtures/basic.ncm /tmp/ncm_appout
