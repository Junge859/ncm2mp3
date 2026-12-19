/* tags.c — 标签写入实现（无第三方依赖） */
#include "tags.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}

static int read_exact(int fd, void *buf, size_t n, uint64_t off) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, (uint8_t *)buf + got, n - got, (off_t)(off + got));
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) break;
        got += (size_t)r;
    }
    return (int)got;
}

const char *ncm_detect_format(const ncm_info *info) {
    const uint8_t *h = info->head;
    if (!memcmp(h, "fLaC", 4)) return "flac";
    if (!memcmp(h, "OggS", 4)) return "ogg";
    if (!memcmp(h, "RIFF", 4)) return "wav";
    if (!memcmp(h + 4, "ftyp", 4)) return "m4a";
    if (!memcmp(h, "ID3", 3)) return "mp3";
    if (h[0] == 0xFF && (h[1] & 0xE0) == 0xE0) return "mp3";
    if (info->fmt_hint[0]) return info->fmt_hint;
    return "bin";
}

/* ---------------- ID3 ---------------- */

static void put_synchsafe(uint8_t out[4], uint32_t v) {
    out[0] = (uint8_t)((v >> 21) & 0x7F);
    out[1] = (uint8_t)((v >> 14) & 0x7F);
    out[2] = (uint8_t)((v >> 7) & 0x7F);
    out[3] = (uint8_t)(v & 0x7F);
}

static void decrypt_buf(const ncm_info *info, uint8_t *buf, size_t n, uint64_t rel) {
    ncm_xor(buf, n, info->keybox, rel);
}

uint64_t mp3_id3v2_size(int fd, const ncm_info *info) {
    uint64_t off = info->audio_off, len = info->audio_len;
    uint8_t h[10];
    if (len < 10) return 0;
    if (read_exact(fd, h, 10, off) != 10) return 0;
    decrypt_buf(info, h, 10, 0);
    if (memcmp(h, "ID3", 3) != 0) return 0;
    uint32_t size = ((uint32_t)(h[6] & 0x7F) << 21) | ((uint32_t)(h[7] & 0x7F) << 14) |
                    ((uint32_t)(h[8] & 0x7F) << 7) | (uint32_t)(h[9] & 0x7F);
    uint64_t total = 10 + (uint64_t)size + ((h[5] & 0x10) ? 10 : 0);
    return total > len ? 0 : total;
}

uint64_t mp3_id3v1_size(int fd, const ncm_info *info) {
    uint64_t len = info->audio_len;
    uint8_t t[128];
    if (len < 128) return 0;
    uint64_t rel = len - 128;
    if (read_exact(fd, t, 128, info->audio_off + rel) != 128) return 0;
    decrypt_buf(info, t, 128, rel);
    return memcmp(t, "TAG", 3) == 0 ? 128 : 0;
}

/* UTF-8 → UTF-16LE（不含 BOM），返回字节数 */
static size_t utf8_to_utf16le(const char *s, uint8_t *out) {
    size_t o = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        uint32_t cp;
        int extra;
        if (*p < 0x80) { cp = *p; extra = 0; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; extra = 1; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; extra = 2; }
        else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; extra = 3; }
        else { p++; continue; }
        p++;
        for (int i = 0; i < extra; i++) {
            if ((*p & 0xC0) != 0x80) { cp = 0xFFFD; break; }
            cp = (cp << 6) | (*p & 0x3F);
            p++;
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            uint32_t hi = 0xD800 + (cp >> 10), lo = 0xDC00 + (cp & 0x3FF);
            out[o++] = (uint8_t)(hi & 0xFF); out[o++] = (uint8_t)(hi >> 8);
            out[o++] = (uint8_t)(lo & 0xFF); out[o++] = (uint8_t)(lo >> 8);
        } else {
            out[o++] = (uint8_t)(cp & 0xFF); out[o++] = (uint8_t)(cp >> 8);
        }
    }
    return o;
}

static size_t put_text_frame(uint8_t *dst, const char *id, const char *text) {
    size_t tlen = utf8_to_utf16le(text, dst + 10 + 1 + 2) ;
    size_t payload = 1 + 2 + tlen + 2;
    memcpy(dst, id, 4);
    dst[4] = (uint8_t)(payload >> 24); dst[5] = (uint8_t)(payload >> 16);
    dst[6] = (uint8_t)(payload >> 8);  dst[7] = (uint8_t)payload;
    dst[8] = dst[9] = 0;
    dst[10] = 1;          /* UTF-16 with BOM */
    dst[11] = 0xFF; dst[12] = 0xFE;
    dst[13 + tlen] = 0; dst[14 + tlen] = 0;
    return 10 + payload;
}

int mp3_write_tag(int out_fd, const ncm_info *info, int with_cover) {
    const char *title = info->title[0] ? info->title : "";
    const char *artist = info->artist[0] ? info->artist : "";
    const char *album = info->album[0] ? info->album : "";

    size_t frames = 0;
    frames += 10 + 1 + 2 + strlen(title) * 4 + 2 + 16;
    frames += 10 + 1 + 2 + strlen(artist) * 4 + 2 + 16;
    frames += 10 + 1 + 2 + strlen(album) * 4 + 2 + 16;

    const uint8_t *img = with_cover ? info->cover : NULL;
    size_t img_len = img ? info->cover_len : 0;
    const char *mime = "";
    if (img_len) {
        if (img[0] == 0xFF && img[1] == 0xD8) mime = "image/jpeg";
        else if (img[0] == 0x89 && img[1] == 'P') mime = "image/png";
        else { img_len = 0; img = NULL; }
    }
    size_t apic_len = 0;
    if (img_len) {
        apic_len = 10 + 1 + strlen(mime) + 1 + 1 + 1 + img_len;
        frames += apic_len;
    }

    if (!title[0] && !artist[0] && !album[0] && !img_len) return 0;
    if (frames > 0x00FFFFFF) return -1;

    uint8_t *buf = malloc(frames + 16);
    if (!buf) return -1;

    size_t off = 0;
    if (title[0]) off += put_text_frame(buf + off, "TIT2", title);
    if (artist[0]) off += put_text_frame(buf + off, "TPE1", artist);
    if (album[0]) off += put_text_frame(buf + off, "TALB", album);
    if (img_len) {
        uint8_t *f = buf + off;
        size_t mlen = strlen(mime);
        size_t payload = 1 + mlen + 1 + 1 + 1 + img_len;
        memcpy(f, "APIC", 4);
        f[4] = (uint8_t)(payload >> 24); f[5] = (uint8_t)(payload >> 16);
        f[6] = (uint8_t)(payload >> 8);  f[7] = (uint8_t)payload;
        f[8] = f[9] = 0;
        size_t p = 10;
        f[p++] = 0;                       /* ISO-8859-1 */
        memcpy(f + p, mime, mlen); p += mlen;
        f[p++] = 0;
        f[p++] = 3;                       /* front cover */
        f[p++] = 0;                       /* empty description */
        memcpy(f + p, img, img_len); p += img_len;
        off += p;
    }

    uint8_t hdr[10] = {'I', 'D', '3', 3, 0, 0, 0, 0, 0, 0};
    put_synchsafe(hdr + 6, (uint32_t)off);

    int rc = write_all(out_fd, hdr, 10) || write_all(out_fd, buf, off);
    free(buf);
    return rc;
}

/* ---------------- FLAC ---------------- */

static void put_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* 组装一个元数据块：last 标志 + 类型 + 长度 + 数据 */
static int write_block(int fd, int last, uint8_t type, const uint8_t *data, size_t len) {
    if (len > 0x00FFFFFF) return -1;
    uint8_t h[4];
    h[0] = (uint8_t)((last ? 0x80 : 0) | (type & 0x7F));
    h[1] = (uint8_t)(len >> 16); h[2] = (uint8_t)(len >> 8); h[3] = (uint8_t)len;
    if (write_all(fd, h, 4)) return -1;
    return len ? write_all(fd, data, len) : 0;
}

static int build_vorbis_comment(const ncm_info *info, uint8_t **out, size_t *outlen) {
    static const char *vendor = "ncm2mp3";
    char kv[3][NCM_MAX_ARTIST + 16];
    int n = 0;
    if (info->title[0])  { snprintf(kv[n], sizeof(kv[0]), "TITLE=%s", info->title); n++; }
    if (info->artist[0]) { snprintf(kv[n], sizeof(kv[0]), "ARTIST=%s", info->artist); n++; }
    if (info->album[0])  { snprintf(kv[n], sizeof(kv[0]), "ALBUM=%s", info->album); n++; }

    size_t len = 4 + strlen(vendor) + 4;
    for (int i = 0; i < n; i++) len += 4 + strlen(kv[i]);
    uint8_t *buf = malloc(len);
    if (!buf) return -1;
    size_t p = 0;
    put_u32le(buf + p, (uint32_t)strlen(vendor)); p += 4;
    memcpy(buf + p, vendor, strlen(vendor)); p += strlen(vendor);
    put_u32le(buf + p, (uint32_t)n); p += 4;
    for (int i = 0; i < n; i++) {
        size_t kl = strlen(kv[i]);
        put_u32le(buf + p, (uint32_t)kl); p += 4;
        memcpy(buf + p, kv[i], kl); p += kl;
    }
    *out = buf;
    *outlen = p;
    return 0;
}

static int build_picture(const ncm_info *info, uint8_t **out, size_t *outlen) {
    const uint8_t *img = info->cover;
    size_t len = info->cover_len;
    const char *mime = "image/jpeg";
    if (img[0] == 0x89 && img[1] == 'P') mime = "image/png";
    size_t mlen = strlen(mime);
    size_t total = 4 + 4 + mlen + 4 + 4 * 4 + 4 + len;
    uint8_t *buf = malloc(total);
    if (!buf) return -1;
    size_t p = 0;
    put_u32le(buf + p, 3); p += 4;                 /* front cover */
    put_u32le(buf + p, (uint32_t)mlen); p += 4;
    memcpy(buf + p, mime, mlen); p += mlen;
    put_u32le(buf + p, 0); p += 4;                 /* description */
    put_u32le(buf + p, 0); p += 4;                 /* width  */
    put_u32le(buf + p, 0); p += 4;                 /* height */
    put_u32le(buf + p, 0); p += 4;                 /* depth  */
    put_u32le(buf + p, 0); p += 4;                 /* colors */
    put_u32le(buf + p, (uint32_t)len); p += 4;
    memcpy(buf + p, img, len); p += len;
    *out = buf;
    *outlen = p;
    return 0;
}

int64_t flac_write_meta(int in_fd, int out_fd, const ncm_info *info, int with_cover) {
    uint64_t total = info->audio_len;
    uint64_t acc = 4;                       /* 已消费的明文字节（"fLaC" 之后） */

    if (total < 8) return -1;
    uint8_t magic[4];
    if (read_exact(in_fd, magic, 4, info->audio_off) != 4) return -1;
    decrypt_buf(info, magic, 4, 0);
    if (memcmp(magic, "fLaC", 4) != 0) return -1;
    if (write_all(out_fd, "fLaC", 4)) return -1;

    while (acc + 4 <= total) {
        uint8_t bh[4];
        if (read_exact(in_fd, bh, 4, info->audio_off + acc) != 4) return -1;
        decrypt_buf(info, bh, 4, acc);
        int last = bh[0] & 0x80;
        uint8_t type = bh[0] & 0x7F;
        uint32_t blen = ((uint32_t)bh[1] << 16) | ((uint32_t)bh[2] << 8) | bh[3];
        if (acc + 4 + blen > total || blen > (32u << 20)) return -1;

        if (type == 1 || type == 4 || type == 6) {   /* 丢弃 PADDING / VORBIS_COMMENT / PICTURE */
            acc += 4 + blen;
            if (last) break;
            continue;
        }
        uint8_t *data = blen ? malloc(blen) : NULL;
        if (blen) {
            if (!data || read_exact(in_fd, data, blen, info->audio_off + acc + 4) != (int)blen) {
                free(data);
                return -1;
            }
            decrypt_buf(info, data, blen, acc + 4);
        }
        int rc = write_block(out_fd, 0, type, data, blen);
        free(data);
        if (rc) return -1;
        acc += 4 + blen;
        if (last) break;
    }

    uint8_t *vc = NULL, *pic = NULL;
    size_t vc_len = 0, pic_len = 0;
    if (build_vorbis_comment(info, &vc, &vc_len)) return -1;
    int use_pic = with_cover && info->cover && info->cover_len;
    if (use_pic && build_picture(info, &pic, &pic_len)) { free(vc); return -1; }

    int rc = use_pic
        ? (write_block(out_fd, 0, 4, vc, vc_len) || write_block(out_fd, 1, 6, pic, pic_len))
        : write_block(out_fd, 1, 4, vc, vc_len);
    free(vc);
    free(pic);
    return rc ? -1 : (int64_t)(info->audio_off + acc);
}
