/* ncm.c — NCM 解析/解密核心
 *
 * 与 ncm.worthsee.com 使用的 unlock-music 核心完全一致的算法，
 * 但以「流式 + 批量异或」重写：内存恒定（2 MiB 缓冲），吞吐接近内存带宽。 */
#include "ncm.h"
#include "aes.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const uint8_t CORE_KEY[16] = {
    0x68,0x7a,0x48,0x52,0x41,0x6d,0x73,0x6f,0x35,0x6b,0x49,0x6e,0x62,0x61,0x78,0x57
};
static const uint8_t META_KEY[16] = {
    0x23,0x31,0x34,0x6C,0x6A,0x6B,0x5F,0x21,0x5C,0x5D,0x26,0x30,0x55,0x3C,0x27,0x28
};

#define CHUNK (2u * 1024u * 1024u)

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int read_at(int fd, void *buf, size_t n, uint64_t off) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, (uint8_t *)buf + got, n - got, (off_t)(off + got));
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) break;
        got += (size_t)r;
    }
    return (int)got;
}

static void set_err(char *err, size_t cap, const char *msg) {
    if (err && cap) snprintf(err, cap, "%s", msg);
}

/* ---------------- base64 ---------------- */

static int b64val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t b64_decode(const uint8_t *in, size_t inlen, uint8_t *out) {
    size_t o = 0;
    int quad[4], qn = 0;
    for (size_t i = 0; i < inlen; i++) {
        int c = in[i];
        if (c == '=') break;
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        int v = b64val(c);
        if (v < 0) continue;
        quad[qn++] = v;
        if (qn == 4) {
            out[o++] = (uint8_t)((quad[0] << 2) | (quad[1] >> 4));
            out[o++] = (uint8_t)(((quad[1] & 0xF) << 4) | (quad[2] >> 2));
            out[o++] = (uint8_t)(((quad[2] & 0x3) << 6) | quad[3]);
            qn = 0;
        }
    }
    if (qn == 2) {
        out[o++] = (uint8_t)((quad[0] << 2) | (quad[1] >> 4));
    } else if (qn == 3) {
        out[o++] = (uint8_t)((quad[0] << 2) | (quad[1] >> 4));
        out[o++] = (uint8_t)(((quad[1] & 0xF) << 4) | (quad[2] >> 2));
    }
    return o;
}

/* ---------------- JSON 小工具 ---------------- */

static const char *skip_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

/* 跳过一段 JSON 值，返回其后的位置 */
static const char *skip_value(const char *p, const char *end) {
    p = skip_ws(p, end);
    if (p >= end) return end;
    if (*p == '"') {
        p++;
        while (p < end) {
            if (*p == '\\') p += 2;
            else if (*p == '"') return p + 1;
            else p++;
        }
        return end;
    }
    if (*p == '[' || *p == '{') {
        char open = *p, close = (open == '[') ? ']' : '}';
        int depth = 0;
        while (p < end) {
            if (*p == '"') { p = skip_value(p, end); continue; }
            if (*p == open) depth++;
            else if (*p == close) { depth--; if (depth == 0) return p + 1; }
            p++;
        }
        return end;
    }
    while (p < end && *p != ',' && *p != ']' && *p != '}') p++;
    return p;
}

static const char *find_key(const char *json, const char *end, const char *key) {
    size_t klen = strlen(key);
    for (const char *p = json; p + klen + 2 < end; p++) {
        if (*p != '"') continue;
        if (memcmp(p + 1, key, klen) != 0 || p[1 + klen] != '"') continue;
        const char *q = skip_ws(p + klen + 2, end);
        if (q >= end || *q != ':') continue;
        return skip_ws(q + 1, end);
    }
    return NULL;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t put_utf8(char *out, size_t o, uint32_t cp) {
    if (cp < 0x80) { out[o++] = (char)cp; }
    else if (cp < 0x800) {
        out[o++] = (char)(0xC0 | (cp >> 6));
        out[o++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out[o++] = (char)(0xE0 | (cp >> 12));
        out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[o++] = (char)(0x80 | (cp & 0x3F));
    } else {
        out[o++] = (char)(0xF0 | (cp >> 18));
        out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[o++] = (char)(0x80 | (cp & 0x3F));
    }
    return o;
}

/* 解码 JSON 字符串（p 指向起始引号），写入 out（保证 NUL 结尾） */
static size_t decode_string(const char *p, const char *end, char *out, size_t cap) {
    size_t o = 0;
    if (p >= end || *p != '"') { if (cap) out[0] = 0; return 0; }
    p++;
    while (p < end && *p != '"') {
        uint32_t cp;
        int escaped = 0;
        if (*p == '\\' && p + 1 < end) {
            p++;
            escaped = 1;
            switch (*p) {
                case 'n': cp = '\n'; p++; break;
                case 't': cp = '\t'; p++; break;
                case 'r': cp = '\r'; p++; break;
                case 'b': cp = '\b'; p++; break;
                case 'f': cp = '\f'; p++; break;
                case '/': cp = '/'; p++; break;
                case '\\': cp = '\\'; p++; break;
                case '"': cp = '"'; p++; break;
                case 'u': {
                    uint32_t v = 0;
                    p++;
                    for (int i = 0; i < 4 && p < end; i++, p++) {
                        int h = hexval(*p);
                        if (h < 0) break;
                        v = (v << 4) | (uint32_t)h;
                    }
                    cp = v;
                    if (cp >= 0xD800 && cp <= 0xDBFF && p + 6 < end && p[0] == '\\' && p[1] == 'u') {
                        uint32_t lo = 0;
                        const char *q = p + 2;
                        for (int i = 0; i < 4 && q < end; i++, q++) {
                            int h = hexval(*q);
                            if (h < 0) break;
                            lo = (lo << 4) | (uint32_t)h;
                        }
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            p = q;
                        }
                    }
                    break;
                }
                default: cp = (uint8_t)*p; p++; break;
            }
        } else {
            cp = (uint8_t)*p++;
        }
        if (o + 4 >= cap) continue;
        if (!escaped) {
            out[o++] = (char)cp;          /* 原始 UTF-8 字节直通 */
        } else {
            o = put_utf8(out, o, cp);     /* \uXXXX 转义 → UTF-8 */
        }
    }
    if (cap) out[o < cap ? o : cap - 1] = 0;
    return o;
}

/* ---------------- keybox / 异或 ---------------- */

static void build_keybox(const uint8_t *key, size_t klen, uint8_t kb[256]) {
    uint8_t S[256];
    if (klen == 0) klen = 1;
    for (int i = 0; i < 256; i++) S[i] = (uint8_t)i;
    uint8_t j = 0;
    for (int i = 0; i < 256; i++) {
        j = (uint8_t)(S[i] + j + key[i % klen]);
        uint8_t t = S[i]; S[i] = S[j]; S[j] = t;
    }
    for (int i = 0; i < 256; i++) {
        uint8_t a = (uint8_t)(i + 1);
        uint8_t b = S[a];
        kb[i] = S[(uint8_t)(b + a)];
    }
}

void ncm_xor(uint8_t *buf, size_t n, const uint8_t keybox[256], uint64_t start) {
    size_t i = 0;
    unsigned phase = (unsigned)(start & 255);
    while (phase && i < n) {
        buf[i++] ^= keybox[phase];
        phase = (phase + 1) & 255;
    }
    size_t rem = n - i;
    size_t full = rem & ~(size_t)255;
    /* 256 字节定长内层循环 → clang 自动向量化（NEON，4×16B/轮） */
    for (size_t off = 0; off < full; off += 256) {
        uint8_t *d = buf + i + off;
        for (size_t j = 0; j < 256; j++) d[j] ^= keybox[j];
    }
    size_t tail = rem - full;
    for (size_t j = 0; j < tail; j++) buf[i + full + j] ^= keybox[j];
}

/* ---------------- 解析 ---------------- */

static int looks_audio(const uint8_t h[8]) {
    if (!memcmp(h, "fLaC", 4) || !memcmp(h, "OggS", 4) || !memcmp(h, "RIFF", 4))
        return 3;
    if (!memcmp(h, "ID3", 3))
        return 3;
    if (h[0] == 0xFF && (h[1] & 0xE0) == 0xE0)
        return 3;
    if (!memcmp(h + 4, "ftyp", 4))
        return 3;
    if ((h[0] == 0xFF && h[1] == 0xD8) || (h[0] == 0x89 && h[1] == 'P') ||
        (h[0] == 0 && h[1] == 0 && h[2] == 0 && h[3] == 0))
        return -1;
    return 0;
}

int ncm_parse(int fd, uint64_t file_size, ncm_info *info, char *err, size_t errcap) {
    memset(info, 0, sizeof(*info));

    uint8_t hdr[10];
    if (read_at(fd, hdr, 10, 0) != 10 || memcmp(hdr, "CTENFDAM", 8) != 0) {
        set_err(err, errcap, "不是有效的 NCM 文件（magic 不匹配）");
        return -1;
    }

    uint64_t off = 10;
    uint8_t tmp[4];
    if (read_at(fd, tmp, 4, off) != 4) { set_err(err, errcap, "文件被截断"); return -1; }
    uint32_t key_len = rd_le32(tmp);
    off += 4;
    if (key_len == 0 || key_len > 1024 || off + key_len > file_size) {
        set_err(err, errcap, "key 长度异常"); return -1;
    }

    uint8_t keyblob[1024];
    if (read_at(fd, keyblob, key_len, off) != (int)key_len) { set_err(err, errcap, "文件被截断"); return -1; }
    off += key_len;
    for (uint32_t i = 0; i < key_len; i++) keyblob[i] ^= 0x64;
    aes128_ecb_decrypt(CORE_KEY, keyblob, key_len & ~(size_t)15);
    size_t kplain = pkcs7_unpad(keyblob, key_len & ~(size_t)15);
    if (kplain <= 17) { set_err(err, errcap, "密钥解密失败"); return -1; }
    build_keybox(keyblob + 17, kplain - 17, info->keybox);

    /* 元数据 */
    if (read_at(fd, tmp, 4, off) != 4) { set_err(err, errcap, "文件被截断"); return -1; }
    uint32_t meta_len = rd_le32(tmp);
    off += 4;
    if (meta_len > (16u << 20)) { set_err(err, errcap, "元数据过大"); return -1; }

    char *json = NULL;
    size_t json_len = 0;
    if (meta_len) {
        if (off + meta_len > file_size) { set_err(err, errcap, "文件被截断"); return -1; }
        uint8_t *blob = malloc(meta_len);
        if (!blob) { set_err(err, errcap, "内存不足"); return -1; }
        if (read_at(fd, blob, meta_len, off) != (int)meta_len) {
            free(blob); set_err(err, errcap, "文件被截断"); return -1;
        }
        for (uint32_t i = 0; i < meta_len; i++) blob[i] ^= 0x63;

        size_t prefix = 22;
        for (size_t i = 0; i < meta_len && i < 40; i++) {
            if (blob[i] == ':') { prefix = i + 1; break; }
        }
        uint8_t *dec = malloc(meta_len);
        size_t declen = dec ? b64_decode(blob + prefix, meta_len - prefix, dec) : 0;
        if (dec && declen >= 16) {
            size_t rounded = declen & ~(size_t)15;
            aes128_ecb_decrypt(META_KEY, dec, rounded);
            size_t plain = pkcs7_unpad(dec, rounded);
            /* "music:" / "dj:" 前缀 */
            size_t start = 0;
            for (size_t i = 0; i < plain && i < 16; i++) {
                if (dec[i] == ':') { start = i + 1; break; }
            }
            json = malloc(plain - start + 1);
            if (json) {
                memcpy(json, dec + start, plain - start);
                json[plain - start] = 0;
                json_len = plain - start;
            }
        }
        free(dec);
        free(blob);
        off += meta_len;
    }

    const char *js = json, *je = json ? json + json_len : NULL;
    if (js) {
        const char *mm = find_key(js, je, "mainMusic");
        if (mm) {
            const char *mm_end = skip_value(mm, je);
            js = mm; je = mm_end;
        }
        const char *v;
        if ((v = find_key(js, je, "musicName"))) decode_string(v, je, info->title, sizeof(info->title));
        if ((v = find_key(js, je, "album"))) decode_string(v, je, info->album, sizeof(info->album));
        if ((v = find_key(js, je, "format"))) decode_string(v, je, info->fmt_hint, sizeof(info->fmt_hint));

        /* artist: [["名字", id], ...] 或 ["名字", ...] */
        if ((v = find_key(js, je, "artist"))) {
            v = skip_ws(v, je);
            size_t o = 0;
            if (v < je && *v == '[') {
                const char *p = v + 1;
                while (p < je) {
                    p = skip_ws(p, je);
                    if (p >= je || *p == ']') break;
                    const char *elem_end = skip_value(p, je);
                    const char *s = p;
                    if (*p == '[') s = skip_ws(p + 1, je);
                    if (s < je && *s == '"') {
                        char name[256];
                        decode_string(s, je, name, sizeof(name));
                        if (name[0] && o + strlen(name) + 3 < sizeof(info->artist)) {
                            if (o) { info->artist[o++] = ','; info->artist[o++] = ' '; }
                            size_t n = strlen(name);
                            memcpy(info->artist + o, name, n);
                            o += n;
                        }
                    }
                    p = elem_end;
                    p = skip_ws(p, je);
                    if (p < je && *p == ',') p++;
                }
            } else if (v < je && *v == '"') {
                decode_string(v, je, info->artist, sizeof(info->artist));
            }
            info->artist[o] = 0;
        }
    }
    free(json);

    /* crc32 之后：13 字节头 + 封面；image_size 位置各家实现略有差异，用音频魔数自适应 */
    if (read_at(fd, tmp, 4, off) != 4) { set_err(err, errcap, "文件被截断"); return -1; }
    info->crc = rd_le32(tmp);

    uint8_t span[16];
    int got = read_at(fd, span, 16, off);
    if (got < 13) { set_err(err, errcap, "文件被截断"); return -1; }

    int best_score = -99, best_at = 5;
    uint32_t best_size = 0;
    uint64_t best_off = 0, best_len = 0;
    static const int ats[3] = {5, 4, 9};
    for (int i = 0; i < 3; i++) {
        int at = ats[i];
        if (at + 4 > got) continue;
        uint32_t img = rd_le32(span + at);
        uint64_t aoff = off + 13 + img;
        if (aoff > file_size) continue;
        uint8_t probe[8] = {0};
        read_at(fd, probe, 8, aoff);
        ncm_xor(probe, 8, info->keybox, 0);
        int score = looks_audio(probe);
        if (score > best_score || (score == best_score && at == 5)) {
            best_score = score;
            best_at = at;
            best_size = img;
            best_off = aoff;
            best_len = file_size - aoff;
            memcpy(info->head, probe, 8);
        }
    }
    if (best_len == 0 && best_off == 0) { set_err(err, errcap, "无法定位音频数据"); return -1; }

    info->audio_off = best_off;
    info->audio_len = best_len;
    info->size_at = best_at;

    if (best_size) {
        if (best_size > (32u << 20)) { set_err(err, errcap, "封面数据异常"); return -1; }
        info->cover = malloc(best_size);
        if (info->cover) {
            if (read_at(fd, info->cover, best_size, off + 13) == (int)best_size)
                info->cover_len = best_size;
            else { free(info->cover); info->cover = NULL; }
        }
    }
    return 0;
}

void ncm_info_free(ncm_info *info) {
    free(info->cover);
    info->cover = NULL;
    info->cover_len = 0;
}

int64_t ncm_decrypt_stream(int in_fd, int out_fd, const ncm_info *info,
                           uint64_t skip, uint64_t trim_end, char *err, size_t errcap,
                           ncm_progress_fn cb, void *ud) {
    uint8_t *buf = malloc(CHUNK);
    if (!buf) { set_err(err, errcap, "内存不足"); return -1; }

    uint64_t total = info->audio_len;
    if (skip > total) skip = total;
    uint64_t end = total > trim_end ? total - trim_end : 0;
    uint64_t pos = 0, written = 0;
    int rc = 0;

    while (pos < end) {
        size_t want = (size_t)((end - pos) < CHUNK ? (end - pos) : CHUNK);
        if (read_at(in_fd, buf, want, info->audio_off + pos) != (int)want) {
            set_err(err, errcap, "读取音频失败"); rc = -1; break;
        }
        ncm_xor(buf, want, info->keybox, pos);

        uint64_t lo = pos, hi = pos + want;
        if (skip > lo) lo = skip;
        if (lo < hi) {
            size_t n = (size_t)(hi - lo);
            if (write(out_fd, buf + (lo - pos), n) != (ssize_t)n) {
                set_err(err, errcap, "写入失败"); rc = -1; break;
            }
            written += n;
        }
        pos = hi;
        if (cb) cb(ud, pos, end);
    }

    free(buf);
    return rc == 0 ? (int64_t)written : -1;
}
