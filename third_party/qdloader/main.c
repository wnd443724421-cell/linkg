/**
 * @file main.c
 * @brief QDloader 命令行入口
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-07
 */
#include "upgrade.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define QD_PORT_PREFIX "/sys/bus/usb/devices/" // 原厂 -s 支持的物理路径

/**
 * @brief 输出 RG255AA-CN 专用工具的命令行用法。
 */
static void qd_usage(const char *program)
{
    fprintf(stderr,
            "%s -f IMAGE [-s USB_PORT] [-t REVISION]\n"
            "%s -c -f IMAGE\n"
            "%s -q [-s USB_PORT] | -V\n",
            program, program, program);
}

/**
 * @brief 解析命令行并调用独立升级流程。
 */
int main(int argc, char **argv)
{
    const char *path = NULL;
    const char *port = NULL;
    const char *revision = NULL;
    int check_only = 0;
    int version_only = 0;
    int option;
    while ((option = getopt(argc, argv, "f:s:t:cqVh")) != -1)
    {
        switch (option)
        {
            case 'f': path = optarg; break;
            case 's':
                port = optarg;
                if (strncmp(port, QD_PORT_PREFIX, sizeof(QD_PORT_PREFIX) - 1) == 0)
                {
                    port += sizeof(QD_PORT_PREFIX) - 1;
                }
                if (*port == '\0' || strspn(port, "0123456789.-") != strlen(port))
                {
                    qd_usage(argv[0]);
                    return QD_EXIT_USAGE;
                }
                break;
            case 't': revision = optarg; break;
            case 'c': check_only = 1; break;
            case 'q': version_only = 1; break;
            case 'V': puts("LinkG QDloader 1.0.0 (Quectel V1.2.0, RG255AA-CN)"); return QD_EXIT_SUCCESS;
            case 'h': qd_usage(argv[0]); return QD_EXIT_SUCCESS;
            default: qd_usage(argv[0]); return QD_EXIT_USAGE;
        }
    }
    if (optind != argc || (version_only ? (path || check_only || revision) : !path))
    {
        qd_usage(argv[0]);
        return QD_EXIT_USAGE;
    }

    FILE *image = path ? fopen(path, "rb") : NULL;
    if (path && !image)
    {
        perror(path);
        return QD_EXIT_FAILURE;
    }

    qd_exit_code_t result = qd_upgrade(image, port, revision, check_only, version_only);
    if (image)
    {
        fclose(image);
    }
    return result;
}
