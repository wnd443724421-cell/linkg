/**
 * @file upgrade_cellular.c
 * @brief 5G模组可选固件包解析
 */

#include "upgrade_cellular.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "linkg_atomic_file.h"

/****************************** 模块常量 ******************************/

#define UPGRADE_CELLULAR_MODEL          "RG255AA-CN" // 当前支持的模组型号
#define UPGRADE_CELLULAR_VERSION_PREFIX "RG255AACN"  // ATI版本前缀
#define UPGRADE_CELLULAR_METADATA_MAX   4096U        // 固件描述最大字节数

/****************************** 内部辅助 ******************************/

/**
 * @brief 检查发布版本字符串，保持与主机打包规则一致。
 */
static bool _upgrade_cellular_version_valid(const char *version)
{
    size_t length;
    size_t index;

    if (version == NULL)
    {
        return false;
    }

    length = strlen(version);
    if (length <= sizeof(UPGRADE_CELLULAR_VERSION_PREFIX) - 1U ||
        length >= UPGRADE_CELLULAR_VERSION_MAX ||
        strncmp(version, UPGRADE_CELLULAR_VERSION_PREFIX, sizeof(UPGRADE_CELLULAR_VERSION_PREFIX) - 1U) != 0)
    {
        return false;
    }

    for (index = sizeof(UPGRADE_CELLULAR_VERSION_PREFIX) - 1U; index < length; ++index)
    {
        if (!((version[index] >= 'A' && version[index] <= 'Z') ||
              (version[index] >= 'a' && version[index] <= 'z') ||
              (version[index] >= '0' && version[index] <= '9') ||
              version[index] == '_' || version[index] == '.' || version[index] == '-'))
        {
            return false;
        }
    }

    return true;
}

/**
 * @brief 校验普通文件类型、长度和权限，不接受链接。
 */
static int _upgrade_cellular_check_file(const char *path, mode_t mode, size_t maximum)
{
    struct stat information;

    if (lstat(path, &information) != 0)
    {
        return -errno;
    }

    if (!S_ISREG(information.st_mode) || information.st_nlink != 1 ||
        information.st_size <= 0 || (information.st_mode & 07777U) != mode ||
        (maximum != 0U && (uintmax_t)information.st_size > maximum))
    {
        return -EBADMSG;
    }

    return 0;
}

/****************************** 固件包解析 ******************************/

/**
 * @brief 读取已通过Manifest校验的可选5G固件包，不访问模组或写入持久存储。
 */
int upgrade_cellular_package_read(const char *upgrade_dir, upgrade_cellular_package_t *package)
{
    char         path[PATH_MAX];
    char         text[UPGRADE_CELLULAR_METADATA_MAX + 2U];
    struct stat  information;
    cJSON       *root;
    const cJSON *model;
    const cJSON *version;
    int          length;
    int          ret;

    if (upgrade_dir == NULL || upgrade_dir[0] != '/' || package == NULL)
    {
        return -EINVAL;
    }

    memset(package, 0, sizeof(*package));
    length = snprintf(path, sizeof(path), "%s/cellular", upgrade_dir);
    if (length < 0 || (size_t)length >= sizeof(path))
    {
        return -ENAMETOOLONG;
    }

    if (lstat(path, &information) != 0)
    {
        return errno == ENOENT ? 0 : -errno;
    }
    if (!S_ISDIR(information.st_mode))
    {
        return -EBADMSG;
    }

    length = snprintf(package->firmware_path, sizeof(package->firmware_path), "%s/cellular/firmware_fbf.bin", upgrade_dir);
    if (length < 0 || (size_t)length >= sizeof(package->firmware_path))
    {
        return -ENAMETOOLONG;
    }
    ret = _upgrade_cellular_check_file(package->firmware_path, 0644U, 0U);
    if (ret != 0)
    {
        return ret;
    }

    length = snprintf(path, sizeof(path), "%s/app/bin/qdloader", upgrade_dir);
    if (length < 0 || (size_t)length >= sizeof(path))
    {
        return -ENAMETOOLONG;
    }
    ret = _upgrade_cellular_check_file(path, 0755U, 0U);
    if (ret != 0)
    {
        return ret;
    }

    length = snprintf(path, sizeof(path), "%s/cellular/firmware.json", upgrade_dir);
    if (length < 0 || (size_t)length >= sizeof(path))
    {
        return -ENAMETOOLONG;
    }
    ret = _upgrade_cellular_check_file(path, 0644U, UPGRADE_CELLULAR_METADATA_MAX);
    if (ret != 0)
    {
        return ret;
    }
    ret = linkg_atomic_read(path, text, sizeof(text));
    if (ret != 0)
    {
        return ret;
    }

    if (strstr(text, "\\u0000") != NULL)
    {
        return -EBADMSG;
    }
    root = cJSON_ParseWithOpts(text, NULL, 1);
    model = cJSON_GetObjectItemCaseSensitive(root, "model");
    version = cJSON_GetObjectItemCaseSensitive(root, "version");
    if (!cJSON_IsObject(root) || cJSON_GetArraySize(root) != 2 ||
        !cJSON_IsString(model) || strcmp(model->valuestring, UPGRADE_CELLULAR_MODEL) != 0 ||
        !cJSON_IsString(version) || !_upgrade_cellular_version_valid(version->valuestring))
    {
        cJSON_Delete(root);
        return -EBADMSG;
    }

    strcpy(package->version, version->valuestring);
    package->present = true;
    cJSON_Delete(root);
    return 0;
}
