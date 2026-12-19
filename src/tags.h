/* tags.h — 标签写入（ID3v2.3 / FLAC VorbisComment+PICTURE） */
#ifndef NCM_TAGS_H
#define NCM_TAGS_H

#include "ncm.h"
#include <stdint.h>

/* 探测音频起始处的 ID3v2 标签长度（包含头部），无标签返回 0 */
uint64_t mp3_id3v2_size(int fd, const ncm_info *info);

/* 探测文件尾部 ID3v1 标签长度（128 或 0） */
uint64_t mp3_id3v1_size(int fd, const ncm_info *info);

/* 写入 ID3v2.3 标签（标题/艺术家/专辑/封面） */
int mp3_write_tag(int out_fd, const ncm_info *info, int with_cover);

/* 写入 "fLaC" + 元数据块（剔除旧 VORBIS_COMMENT/PICTURE/PADDING，追加新的）
 * 返回帧数据在输入文件中的绝对偏移；失败返回 -1 */
int64_t flac_write_meta(int in_fd, int out_fd, const ncm_info *info, int with_cover);

/* 依据音频头嗅探格式，返回 "mp3"/"flac"/"ogg"/"wav"/"m4a"/"" */
const char *ncm_detect_format(const ncm_info *info);

#endif
