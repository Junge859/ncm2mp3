# NCM → MP3 · 本地极速转换

**[github.com/Junge859/ncm2mp3](https://github.com/Junge859/ncm2mp3)**

把网易云音乐 NCM 转换成 MP3 / FLAC 的本地工具。解密算法与 [ncm.worthsee.com](https://ncm.worthsee.com) 一致（AES-128 + RC4 派生的 256 字节密钥流），但重写成了**流式 + 并行**实现，并提供三种形态：原生 macOS 应用、单文件网页版、命令行。

| 形态 | 源码 | 说明 |
|---|---|---|
| **NCM 转换器.app** | `app/` | 原生 macOS 应用（AppKit + WKWebView + 原生保存桥），双击即开 |
| **ncm2mp3**（CLI） | `src/` | C，无第三方依赖；200 MB ≈ 0.14 s，峰值内存 ≈ 3 MB |
| **ncm2mp3.html** | `web/index.html` | 单文件、离线、内联 Worker，内存 ≈ 单个文件大小 |
| 参考实现 | `tools/ncm_ref.py` | 纯 Python 的 NCM 编码器 / 解码器，用作测试基准 |

![界面](docs/screenshot-app.png)

---

## 下载与安装

### 直接使用（macOS arm64）

到 [Releases](https://github.com/Junge859/ncm2mp3/releases) 下载：

| 文件 | 内容 |
|---|---|
| `NCM-Converter-1.0.0-macos-arm64.zip` | 应用「NCM 转换器.app」 |
| `ncm2mp3-1.0.0-macos-arm64.tar.gz` | 命令行 `ncm2mp3` + 单文件网页版 `ncm2mp3.html` |

应用为本机临时签名（未经过 Apple 公证），首次打开若被 Gatekeeper 拦下：右键 → 打开；或执行

```bash
xattr -dr com.apple.quarantine "NCM 转换器.app"
```

### 从源码构建

macOS 需要 Xcode Command Line Tools（`swiftc` / `iconutil` / `sips`）；命令行与网页版在 Linux 上用 clang 或 gcc 也能编译。

```bash
git clone https://github.com/Junge859/ncm2mp3.git
cd ncm2mp3
make            # 编译 CLI（dist/ncm2mp3）并生成单文件网页（dist/ncm2mp3.html）
make app        # 可选：编译 macOS 应用、生成图标、临时签名并安装到 /Applications
make test       # 生成夹具并跑端到端测试（需要 python3、node）
```

---

## 桌面应用

`dist/NCM 转换器.app`（源码在 `app/`；`make app` 会重新编译、生成图标、签名并安装到 `/Applications`）。

它不是一个网页快捷方式，而是一个原生 macOS 程序：

* **外壳**：AppKit 窗口 + WKWebView，加载 `Contents/Resources/index.html`；无浏览器依赖、完全离线。
* **下载必成功**：不依赖浏览器的 `<a download>` / blob 下载策略。点击「下载」时，
  页面把 Blob 按 **1 MiB** 切片，经 `WKScriptMessageHandler("ncmSave")` 以 base64 交给原生，
  原生用 `FileHandle` **直接流式写入 `~/Downloads`**，重名自动加序号（`名字 (2).mp3`），
  完成后回传真实路径，按钮变成「显示」，可在 Finder 中定位。
* **降级策略**：`file://` 下若 WebKit 限制 Web Worker，会自动改用同线程运行器跑同一份核心代码。
* **点击选择**：WKWebView 默认**不会**为 `<input type="file">` 弹选择框（这是「只能拖入」的原因），
  本项目实现了 `WKUIDelegate.webView(_:runOpenPanelWith:…)`，点击即弹出原生 `NSOpenPanel`（Sheet 形式，
  只筛 `.ncm`），`文件 → 打开 .ncm 文件…`（⌘O）走同一条路径。
* **原生细节**：标准菜单（⌘O / ⌘Q / 拷贝粘贴）、窗口尺寸记忆、跟随系统深浅色、Dock 图标与 Bundle 图标。

构建与自测：

```bash
make app      # 编译 → 生成图标 → 临时签名 → 安装到 /Applications

# 无交互自测：转换夹具、走原生保存桥、校验落盘
NCM_SELFTEST_DIR=/tmp/out \
  "dist/NCM 转换器.app/Contents/MacOS/NCMConverter" \
  --selftest tests/fixtures/basic.ncm /tmp/out
```

自测返回 `{"ok":true,"openPanel":true,"path":"/tmp/out/…mp3","stage":"saved"}`，
落盘文件与 CLI 输出 **逐字节一致**（29252 B），FLAC 与重名去重同样验证通过。

## 30 秒上手

**命令行**（macOS arm64 已编译，Intel 机器执行 `make` 重新编译即可）：

```bash
./dist/ncm2mp3  ~/Music/*.ncm              # 转到源文件同目录
./dist/ncm2mp3 -o out -r ~/Download/ncm    # 指定输出目录并递归
./dist/ncm2mp3 --info song.ncm             # 只看元信息（JSON 行）
```

**网页版**：双击 `dist/ncm2mp3.html`（或 `open dist/ncm2mp3.html`），拖入文件即可。
全程在浏览器内完成，不上传、不联网、不依赖任何 CDN。

---

## 原理：NCM 到底是什么

NCM 是网易云音乐的加密容器：**头部用 AES 加密元数据，音频流用 RC4 派生的密钥流异或**。
下面是完整结构（本项目 `src/ncm.c`、`tools/ncm_ref.py`、`web/index.html` 三处实现一致）：

```
偏移        长度      内容
0x00        8        "CTENFDAM"                       ← magic
0x08        2        0x01 0x70                        ← 版本标记，忽略
0x0A        4        key_len  (u32 LE)
0x0E        key_len  key_blob                         ← 每字节 ^ 0x64
           4         meta_len (u32 LE)
            meta_len  meta_blob                       ← 每字节 ^ 0x63
           4         crc32
           13        crc 后的头部（含 image_size 字段）
            image    cover（JPEG / PNG，可空）
            …        音频（逐字节 ^ keybox[i & 255]）
```

### 1. 解出密钥

```
key_blob ^= 0x64
plain    = AES-128-ECB-decrypt(key_blob, "hzHRAmso5kInbaxW")  → 去掉 PKCS#7 填充
key      = plain[17:]         # 跳过前缀 "neteasecloudmusic"
```

### 2. 密钥流（关键点：周期 256）

对 `key` 做标准 RC4-KSA，再做一次下标映射，得到 256 字节的 `keybox`：

```python
S = list(range(256)); j = 0
for i in range(256):
    j = (S[i] + j + key[i % len(key)]) & 0xFF
    S[i], S[j] = S[j], S[i]

keybox[i] = S[(S[(i + 1) & 0xFF] + (i + 1)) & 0xFF]
```

因为 `keybox` 周期恰好是 256，音频解密可以按 4 字节 / 8 字节批量异或，
而不是原版的「每字节取模查表」——这正是本项目提速的第一来源。

### 3. 元数据

```
meta_blob ^= 0x63
跳过前 22 字节 "163 key(Don't modify):"
base64 解码 → AES-128-ECB-decrypt(META_KEY="#14ljk_!\]&0U<'(") → 去填充
得到 "music:{…json…}" 或 "dj:{…mainMusic…}"，取第一个 ':' 之后的 JSON
```

字段：`musicName` / `artist`(二维数组) / `album` / `format` / `albumPic`。

### 4. 音频定位与解密

`crc(4)` 之后共 13 字节头部，随后是封面。各实现读取 `image_size` 的位置略有差异
（unlock-music 为 `+5`，另一些实现为 `+4` / `+9`），本项目**三个候选都试**，
用「解密后前 8 字节是否像音频魔数（`fLaC` / `ID3` / `0xFFEx` / `OggS` / `RIFF` / `ftyp`）」
打分挑出自洽的那个，因此三种变体文件都能正确打开。

### 5. 输出与标签

* **MP3**：剥离旧 ID3v2 / 尾部 ID3v1，写入新的 ID3v2.3（`TIT2`/`TPE1`/`TALB`/`APIC`，文本用 UTF-16LE+BOM）。
* **FLAC**：保留 STREAMINFO 等块，丢弃旧 `VORBIS_COMMENT`/`PICTURE`/`PADDING`，
  追加新的 VorbisComment（TITLE/ARTIST/ALBUM）与 PICTURE 块。
* 其它格式（ogg/wav/m4a）：只解密，不改容器。

---

## 为什么比原版快、比原版省内存

原站自己写着：

> 转换功能会占用浏览器 **3 倍于音乐文件总大小**的内存，批量转换尽量选择少于 50 个文件以防止卡顿……转换下一组时先刷新页面来释放内存。

这不是浏览器限制，而是实现方式决定的。抓取其 `decrypt.js`（1.2 MB 的 unlock-music 打包产物）后可以看到：

| 环节 | 原站实现 | 本项目 |
|---|---|---|
| 读取 | `FileReader.readAsArrayBuffer` 整文件读入 | `file.slice()` 2 MB 分片流式读取 |
| 解密 | `for (i…) buf[i] ^= keybox[i & 255]`，逐字节 | `Uint32Array` + 64 路展开（原生版 256 B 定长向量化） |
| 标签 | `music-metadata-browser` 解析 + `id3.js` / `metaflac.js(w≥500 KB)` 重新序列化 | 自己按块拼装，无解析库、无二次编码 |
| 产出 | 解密副本 → 打标签副本 → `Blob` 副本（≈3×） | 直接写进输出缓冲区（≈1×） |
| 密钥/元数据 | CryptoJS AES | 60 行 AES-128 解密 |
| 批量 | 全部并发，内存线性叠加 | Worker 内串行队列，内存不累积 |

**热路径基准**（100 MB，同一台机器，`node tools/bench.js`）：

```
原版逐字节 Uint8Array       0.090 s   1117 MB/s
本项目 Uint32Array 展开     0.022 s   4615 MB/s   → 4.1×（多次运行 3–4×）
原生 C 端到端 200 MB        0.141 s   1418 MB/s（读盘 + 解密 + 写盘）
```

再叠加「省掉的两次全文件拷贝 + 省掉的标签二次编码」，浏览器里常见 30–60 MB 的无损文件
差距会到 5–10 倍量级，且批量时内存不再线性增长。

---

## 性能实测

**原生（200 MB 单文件，`/usr/bin/time -l`，取多次运行）**

```
0.14 s   解密 + 写盘       ≈1.4 GB/s（磁盘为瓶颈；纯解密约 4 GB/s）
3.4 MB   peak memory footprint（含标签与封面）
```

**网页版**（Chrome headless，29 KB 夹具，含 Worker 启动与 UI 渲染）：`54 ms`，输出与原生逐字节相同。

**内存模型**：原生版每线程固定 2 MiB 缓冲；网页版每个文件一个输出缓冲 + 2 MiB 读取片，
Worker 内串行处理，所以「同时拖入 50 个文件」也不会把内存吃满。

---

## CLI 参考

```
ncm2mp3 [选项] <文件或目录>...

  -o, --out DIR      输出目录（默认与源文件同目录）
  -j, --jobs N       并发文件数（默认 8）
  -r, --recursive    递归处理子目录
      --no-cover     不写入封面
      --no-tags      不写入任何标签（纯音频）
      --info         只解析并输出元信息（JSON 行）
      --no-overwrite 已存在则跳过
  -q, --quiet        静默
  -h, --help         帮助
```

输出文件名规则：`艺术家 - 标题.扩展名`（无元数据时回退到原文件名），非法字符替换为 `_`。
写入采用 `*.part` + 原子改名，中途失败不会留下半个文件。

---

## 网页版说明

* 单文件、离线、无依赖；`<input>` 只读取本地文件，全程无网络请求。
* Worker 内完成：头解析 → 密钥 → 逐片解密 → 标签拼装，主线程只负责渲染。
* 深色 / 浅色自动跟随系统；支持拖拽、批量、单独下载与「全部下载」。
* 输出与 CLI 完全一致（同一套算法，测试里逐字节比对通过）。

---

## 测试与验证

```bash
make test                     # C 端到端：标签结构 + 与参考实现逐字节比对
node tests/js_core_test.cjs   # 从 index.html 抽出 Worker 核心，与 C 输逐字节比对
node tests/browser_smoke.cjs  # 真 Chrome（CDP）：拖入 → Worker → Blob，校验内容 FNV
python3 tests/make_fixtures.py --big   # 生成 200 MB 压测夹具
```

`tests/make_fixtures.py` 会产出带真实结构载荷的夹具：MP3（含尾部 ID3v1）、FLAC（含旧 VorbisComment）、
`dj` 电台元数据、无元数据、仅封面，以及两种 `image_size` 布局变体。
三套测试当前全部通过：

```
C  与 Python 参考实现：5/5 逐字节一致
JS 与 C            ：5/5 逐字节一致（含 MP3 标签、FLAC 元数据块）
Chrome 端到端       ：文件名 / 大小 / 内容哈希 全部一致
```

---

## 目录结构

```
app/            macOS 应用（main.swift / Info.plist / build.sh / 图标）
src/            原生实现（aes.c / ncm.c / tags.c / main.c）
web/index.html  网页版（内联 Worker，核心与 C 同算法）
dist/           构建产物（已 gitignore）：ncm2mp3、ncm2mp3.html、NCM 转换器.app
tools/          ncm_ref.py（参考实现）、bench.js（性能对比）
tests/          夹具生成、端到端、跨实现比对、浏览器冒烟
docs/           界面截图
Makefile        make / make test / make web / make app
LICENSE         MIT
```

重新编译：

```bash
make            # 自动启用 -mcpu=native
make clean && make
```

---

## 兼容性与边界

* 支持标准 NCM（magic `CTENFDAM`）；`image_size` 三种布局自适应。
* 元数据缺失、封面缺失、`dj` 型元数据均可正常输出。
* MP3 写 ID3v2.3、FLAC 写 VorbisComment + PICTURE；ogg/wav/m4a 仅解密不改容器。
* 网页版对单文件超大（>1 GB）会占用等量内存用于生成 Blob；原生版恒定为 2 MiB/线程。

---

## 致谢与许可

* 算法参考：[unlock-music](https://github.com/ix64/unlock-music)（MIT）的 NCM 解密实现与 ncmdump 社区文档；本项目所有代码为独立重写。
* 本项目以 [MIT License](LICENSE) 发布，© 2026 Junge859。
