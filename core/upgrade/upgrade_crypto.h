/**
 * @file upgrade_crypto.h
 * @brief LinkG升级包认证及解密接口
 */

#ifndef UPGRADE_CRYPTO_H
#define UPGRADE_CRYPTO_H

#ifdef __cplusplus
extern "C" {
#endif

/****************************** 升级包解密 ******************************/

int upgrade_crypto_decrypt(const char *package_path, const char *archive_path);

#ifdef __cplusplus
}
#endif

#endif // UPGRADE_CRYPTO_H
