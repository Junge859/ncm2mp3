/* ncm.h — NCM 容器解析与流式解密 */
#ifndef NCM_H
#define NCM_H

#include <stddef.h>
#include <stdint.h>

#define NCM_MAX_TITLE  512
#define NCM_MAX_ARTIST 768
#define NCM_MAX_ALBUM  512

typedef struct {
    uint8_t  keybox[256];
    uint8_t  head[8];        /* 音频前 8 字节（已解密），用于嗅探格式 */
    uint64_t audio_off;      /* 音频在文件中的起始偏移 */
    uint64_t audio_len;      /* 音频字节数 */
    uint32_t crc;
    int      size_at;        /* 探测到的 image_size 字段位置（4/5/9） */
    uint8_t *cover;
    uint32_t cover_len;
    char     title[NCM_MAX_TITLE];
    char     artist[NCM_MAX_ARTIST];
    char     album[NCM_MAX_ALBUM];
    char     fmt_hint[16];
} ncm_info;

/* 解析头部。成功返回 0，失败返回 -1 并写入 err。 */
int ncm_parse(int fd, uint64_t file_size, ncm_info *out, char *err, size_t errcap);

void ncm_info_free(ncm_info *info);

/* 把 [audio_off+skip, audio_off+audio_len-trim_end) 解密写入 out_fd。
 * 返回写入字节数，失败返回 -1。 */
typedef void (*ncm_progress_fn)(void *ud, uint64_t done, uint64_t total);

int64_t ncm_decrypt_stream(int in_fd, int out_fd, const ncm_info *info,
                           uint64_t skip, uint64_t trim_end, char *err, size_t errcap,
                           ncm_progress_fn cb, void *ud);

/* 以 start 为相位起点，对 buf 做 keybox 异或（keystream 周期 256） */
void ncm_xor(uint8_t *buf, size_t n, const uint8_t keybox[256], uint64_t start);

#endif
