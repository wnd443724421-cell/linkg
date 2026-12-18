/**
 * @file upgrade_crypto.c
 * @brief LinkG升级包认证及解密
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-18
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "upgrade_crypto.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>

/****************************** 模块常量 ******************************/

#define UPGRADE_CRYPTO_KEY_PATH         "/etc/linkg/upgrade.key" // 设备内置升级密钥路径
#define UPGRADE_CRYPTO_MAGIC            "LINKGUPG"               // 加密升级包标识
#define UPGRADE_CRYPTO_VERSION          1U                       // 加密升级包协议版本
#define UPGRADE_CRYPTO_MAGIC_SIZE       8U                       // 升级包标识长度
#define UPGRADE_CRYPTO_KEY_SIZE         32U                      // AES-256密钥长度
#define UPGRADE_CRYPTO_NONCE_SIZE       12U                      // GCM Nonce长度
#define UPGRADE_CRYPTO_TAG_SIZE         16U                      // GCM认证标签长度
#define UPGRADE_CRYPTO_HEADER_SIZE      32U                      // 升级包头部长度
#define UPGRADE_CRYPTO_VERSION_OFFSET   8U                       // 协议版本字段偏移
#define UPGRADE_CRYPTO_NONCE_OFFSET     12U                      // Nonce字段偏移
#define UPGRADE_CRYPTO_LENGTH_OFFSET    24U                      // 密文长度字段偏移
#define UPGRADE_CRYPTO_CHUNK_SIZE       (64U * 1024U)            // 分块解密缓冲区大小，单位字节
#define UPGRADE_CRYPTO_MAX_PACKAGE_SIZE (64U * 1024U * 1024U)    // 加密升级包大小上限，单位字节

/****************************** 内部辅助 ******************************/

/**
 * @brief 读取小端格式32位无符号整数。
 */
static uint32_t _upgrade_crypto_read_le32(const unsigned char *data)
{
    return ((uint32_t)data[0])       |
           ((uint32_t)data[1] << 8)  |
           ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);
}

/**
 * @brief 读取小端格式64位无符号整数。
 */
static uint64_t _upgrade_crypto_read_le64(const unsigned char *data)
{
    uint64_t     value;
    unsigned int i;

    value = 0U;

    for (i = 0U; i < 8U; i++)
    {
        value |= (uint64_t)data[i] << (i * 8U);
    }

    return value;
}

/**
 * @brief 从文件描述符完整读取指定长度的数据。
 */
static int _upgrade_crypto_read_full(int fd, void *buffer, size_t length)
{
    unsigned char *data;
    size_t         received;
    ssize_t        count;

    data     = buffer;
    received = 0U;

    while (received < length)
    {
        count = read(fd, data + received, length - received);
        if (count < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            return -errno;
        }

        if (count == 0)
        {
            return -ENODATA;
        }

        received += (size_t)count;
    }

    return 0;
}

/**
 * @brief 将指定长度的数据完整写入文件。
 */
static int _upgrade_crypto_write_full(int fd, const void *buffer, size_t length)
{
    const unsigned char *data;
    size_t               written;
    ssize_t              count;

    data    = buffer;
    written = 0U;

    while (written < length)
    {
        count = write(fd, data + written, length - written);
        if (count < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            return -errno;
        }

        if (count == 0)
        {
            return -EIO;
        }

        written += (size_t)count;
    }

    return 0;
}

/****************************** 密钥处理 ******************************/

/**
 * @brief 读取设备内置的32字节AES密钥。
 */
static int _upgrade_crypto_read_key(unsigned char *key)
{
    struct stat   information;
    unsigned char extra;
    ssize_t       count;
    int           fd;
    int           ret;

    fd = open(UPGRADE_CRYPTO_KEY_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
    {
        return -errno;
    }

    if (fstat(fd, &information) != 0)
    {
        ret = -errno;
        goto finish;
    }

    if (!S_ISREG(information.st_mode) || information.st_size != UPGRADE_CRYPTO_KEY_SIZE)
    {
        ret = -EINVAL;
        goto finish;
    }

    // 密钥必须属于root，禁止其他用户访问。
    if (information.st_uid != 0 || (information.st_mode & (S_IRWXG | S_IRWXO)) != 0)
    {
        ret = -EPERM;
        goto finish;
    }

    ret = _upgrade_crypto_read_full(fd, key, UPGRADE_CRYPTO_KEY_SIZE);
    if (ret != 0)
    {
        goto finish;
    }

    // 确认密钥文件没有额外数据。
    do
    {
        count = read(fd, &extra, sizeof(extra));
    }
    while (count < 0 && errno == EINTR);

    if (count < 0)
    {
        ret = -errno;
    }
    else if (count != 0)
    {
        ret = -EINVAL;
    }

    OPENSSL_cleanse(&extra, sizeof(extra));

finish:
    if (close(fd) != 0 && ret == 0)
    {
        ret = -errno;
    }

    return ret;
}

/****************************** 升级包校验 ******************************/

/**
 * @brief 校验加密升级包的头部、协议版本及文件长度。
 */
static int _upgrade_crypto_read_header(int fd, unsigned char *header, uint64_t *payload_length)
{
    struct stat information;
    uint64_t    length;
    int         ret;

    if (fstat(fd, &information) != 0)
    {
        return -errno;
    }

    if (!S_ISREG(information.st_mode))
    {
        return -EINVAL;
    }

    if (information.st_size <= (off_t)(UPGRADE_CRYPTO_HEADER_SIZE + UPGRADE_CRYPTO_TAG_SIZE))
    {
        return -EBADMSG;
    }

    if ((uint64_t)information.st_size > UPGRADE_CRYPTO_MAX_PACKAGE_SIZE)
    {
        return -EFBIG;
    }

    ret = _upgrade_crypto_read_full(fd, header, UPGRADE_CRYPTO_HEADER_SIZE);
    if (ret != 0)
    {
        return ret;
    }

    if (memcmp(header, UPGRADE_CRYPTO_MAGIC, UPGRADE_CRYPTO_MAGIC_SIZE) != 0)
    {
        return -EBADMSG;
    }

    if (_upgrade_crypto_read_le32(header + UPGRADE_CRYPTO_VERSION_OFFSET) != UPGRADE_CRYPTO_VERSION)
    {
        return -EPROTONOSUPPORT;
    }

    length = _upgrade_crypto_read_le64(header + UPGRADE_CRYPTO_LENGTH_OFFSET);

    // 密文长度必须与实际文件长度完全一致。
    if (length != (uint64_t)information.st_size - UPGRADE_CRYPTO_HEADER_SIZE - UPGRADE_CRYPTO_TAG_SIZE)
    {
        return -EBADMSG;
    }

    *payload_length = length;

    return 0;
}

/****************************** 认证解密 ******************************/

/**
 * @brief 初始化AES-256-GCM解密上下文并认证升级包头部。
 */
static int _upgrade_crypto_init_context(EVP_CIPHER_CTX *context, const unsigned char *key, const unsigned char *header)
{
    int length;

    if (EVP_DecryptInit_ex(context, EVP_aes_256_gcm(), NULL, NULL, NULL) != 1)
    {
        return -EIO;
    }

    if (EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_GCM_SET_IVLEN, UPGRADE_CRYPTO_NONCE_SIZE, NULL) != 1)
    {
        return -EIO;
    }

    if (EVP_DecryptInit_ex(context, NULL, NULL, key, header + UPGRADE_CRYPTO_NONCE_OFFSET) != 1)
    {
        return -EIO;
    }

    // 完整Header作为AAD参与认证，不产生明文输出。
    if (EVP_DecryptUpdate(context, NULL, &length, header, UPGRADE_CRYPTO_HEADER_SIZE) != 1)
    {
        return -EIO;
    }

    return 0;
}

/**
 * @brief 分块解密升级包密文并校验GCM认证标签。
 *
 * 输出文件在认证完成前不可交给解压模块使用。
 * 认证失败时由调用方删除本次创建的临时文件。
 */
static int _upgrade_crypto_decrypt_payload(EVP_CIPHER_CTX *context, int source_fd, int target_fd, uint64_t payload_length)
{
    unsigned char  tag[UPGRADE_CRYPTO_TAG_SIZE];
    unsigned char *input;
    unsigned char *output;
    unsigned char  extra;
    uint64_t       remaining;
    uint64_t       produced;
    size_t         wanted;
    ssize_t        count;
    int            output_length;
    int            ret;

    input  = malloc(UPGRADE_CRYPTO_CHUNK_SIZE);
    output = malloc(UPGRADE_CRYPTO_CHUNK_SIZE + EVP_MAX_BLOCK_LENGTH);

    if (input == NULL || output == NULL)
    {
        ret = -ENOMEM;
        goto finish;
    }

    remaining = payload_length;
    produced  = 0U;

    while (remaining > 0U)
    {
        wanted = remaining > UPGRADE_CRYPTO_CHUNK_SIZE ? UPGRADE_CRYPTO_CHUNK_SIZE : (size_t)remaining;

        ret = _upgrade_crypto_read_full(source_fd, input, wanted);
        if (ret != 0)
        {
            goto finish;
        }

        if (EVP_DecryptUpdate(context, output, &output_length, input, (int)wanted) != 1)
        {
            ret = -EIO;
            goto finish;
        }

        ret = _upgrade_crypto_write_full(target_fd, output, (size_t)output_length);
        if (ret != 0)
        {
            goto finish;
        }

        produced  += (uint64_t)output_length;
        remaining -= wanted;
    }

    // 密文之后紧跟16字节GCM认证标签。
    ret = _upgrade_crypto_read_full(source_fd, tag, sizeof(tag));
    if (ret != 0)
    {
        goto finish;
    }

    // 禁止认证标签之后存在额外数据。
    do
    {
        count = read(source_fd, &extra, sizeof(extra));
    }
    while (count < 0 && errno == EINTR);

    if (count < 0)
    {
        ret = -errno;
        goto finish;
    }

    if (count != 0)
    {
        ret = -EBADMSG;
        goto finish;
    }

    if (EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_GCM_SET_TAG, sizeof(tag), tag) != 1)
    {
        ret = -EIO;
        goto finish;
    }

    // 只有最终认证成功，才能确认整个升级包有效。
    if (EVP_DecryptFinal_ex(context, output, &output_length) != 1)
    {
        ret = -EBADMSG;
        goto finish;
    }

    ret = _upgrade_crypto_write_full(target_fd, output, (size_t)output_length);
    if (ret != 0)
    {
        goto finish;
    }

    produced += (uint64_t)output_length;

    if (produced != payload_length)
    {
        ret = -EBADMSG;
        goto finish;
    }

    ret = 0;

finish:
    if (output != NULL)
    {
        OPENSSL_cleanse(output, UPGRADE_CRYPTO_CHUNK_SIZE + EVP_MAX_BLOCK_LENGTH);
        free(output);
    }

    free(input);

    return ret;
}

/****************************** 升级包解密 ******************************/

/**
 * @brief 对LinkG加密升级包进行认证解密。
 *
 * 仅在GCM认证成功后原子发布明文压缩包。
 * 失败时删除本次创建的临时文件，不删除输入加密包。
 * 调用方负责提供任务独占的输出路径，并在使用完成后清理。
 */
int upgrade_crypto_decrypt(const char *package_path, const char *archive_path)
{
    EVP_CIPHER_CTX *context;
    unsigned char   header[UPGRADE_CRYPTO_HEADER_SIZE];
    unsigned char   key[UPGRADE_CRYPTO_KEY_SIZE];
    char            temporary[PATH_MAX];
    uint64_t        payload_length;
    int             source_fd;
    int             target_fd;
    int             length;
    int             ret;

    if (package_path == NULL || archive_path == NULL)
    {
        return -EINVAL;
    }

    if (package_path[0] == '\0' || archive_path[0] == '\0')
    {
        return -EINVAL;
    }

    if (strcmp(package_path, archive_path) == 0)
    {
        return -EINVAL;
    }

    context        = NULL;
    payload_length = 0U;
    source_fd      = -1;
    target_fd      = -1;
    temporary[0]   = '\0';
    
    source_fd = open(package_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (source_fd < 0)
    {
        ret = -errno;
        goto finish;
    }

    ret = _upgrade_crypto_read_header(source_fd, header, &payload_length);
    if (ret != 0)
    {
        goto finish;
    }

    ret = _upgrade_crypto_read_key(key);
    if (ret != 0)
    {
        goto finish;
    }

    context = EVP_CIPHER_CTX_new();
    if (context == NULL)
    {
        ret = -ENOMEM;
        goto finish;
    }

    ret = _upgrade_crypto_init_context(context, key, header);
    if (ret != 0)
    {
        goto finish;
    }

    // 在输出文件所在目录创建独占临时文件。
    length = snprintf(temporary, sizeof(temporary), "%s.XXXXXX", archive_path);
    if (length < 0 || (size_t)length >= sizeof(temporary))
    {
        temporary[0] = '\0';
        ret = -ENAMETOOLONG;
        goto finish;
    }

    target_fd = mkostemp(temporary, O_CLOEXEC);
    if (target_fd < 0)
    {
        ret = -errno;
        temporary[0] = '\0';
        goto finish;
    }

    ret = _upgrade_crypto_decrypt_payload(context, source_fd, target_fd, payload_length);
    if (ret != 0)
    {
        goto finish;
    }

    if (close(target_fd) != 0)
    {
        ret = -errno;
        target_fd = -1;
        goto finish;
    }

    target_fd = -1;

    // 认证成功后才允许发布明文压缩包。
    if (rename(temporary, archive_path) != 0)
    {
        ret = -errno;
        goto finish;
    }

    temporary[0] = '\0';
    ret = 0;

finish:
    if (target_fd >= 0)
    {
        close(target_fd);
    }

    if (temporary[0] != '\0')
    {
        (void)unlink(temporary);
    }

    if (source_fd >= 0)
    {
        close(source_fd);
    }

    EVP_CIPHER_CTX_free(context);
    OPENSSL_cleanse(key, sizeof(key));

    return ret;
}
