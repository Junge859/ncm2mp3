/* aes.h — 极简 AES-128（ECB）解密，仅用于 NCM 的密钥与元数据解密 */
#ifndef NCM_AES_H
#define NCM_AES_H

#include <stddef.h>
#include <stdint.h>

/* 原地解密 len 字节（必须是 16 的倍数），key 为 16 字节 */
void aes128_ecb_decrypt(const uint8_t key[16], uint8_t *buf, size_t len);

/* 去掉 PKCS#7 填充，返回新长度（错误输入原样返回） */
size_t pkcs7_unpad(uint8_t *buf, size_t len);

#endif
