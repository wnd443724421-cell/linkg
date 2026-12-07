/**
 * @file upgrade_cellular_install.c
 * @brief 可选5G固件的独占检查和烧录
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-07
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "upgrade_cellular.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "linkg_network_task.h"
#include "rg255_at_device.h"

/****************************** 模块常量 ******************************/

#ifndef UPGRADE_CELLULAR_USB_ROOT
#define UPGRADE_CELLULAR_USB_ROOT       "/sys/bus/usb/devices" // USB设备枚举目录
#endif
#define UPGRADE_CELLULAR_QUERY_BYTES    4096U                  // ATI查询输出容量
#define UPGRADE_CELLULAR_REVISION       "ATI Revision: "       // QDloader版本输出
#define UPGRADE_CELLULAR_VERSION_PREFIX "RG255AACN"            // 当前模组版本前缀

/****************************** 内部类型 ******************************/

typedef enum
{
    UPGRADE_CELLULAR_USB_NORMAL = 1, // 正常运行模式
    UPGRADE_CELLULAR_USB_DOWNLOAD    // ASR下载模式
} upgrade_cellular_usb_mode_t;

typedef struct
{
    pthread_mutex_t                   lock;             // 保护完成结果和通知
    pthread_cond_t                    condition;        // 升级线程等待独占任务结束
    const upgrade_cellular_package_t *package;          // 调用方持有，完成通知前有效
    char                              tool[PATH_MAX];   // 本次已校验的包内QDloader
    upgrade_progress_t                progress;         // 可选的进度回调，任务结束前有效
    void                             *progress_context; // 进度回调借用的上下文
    int                               result;           // 独占任务最终结果
    bool                              done;             // 完成通知已发布
} upgrade_cellular_task_t;

/****************************** 内部辅助 ******************************/

/**
 * @brief 读取单个USB十六进制属性。
 */
static int _upgrade_cellular_usb_id(const char *device, const char *name, unsigned int *value)
{
    char  path[PATH_MAX];
    char  extra;
    FILE *file;
    int   length;
    int   fields;

    length = snprintf(path, sizeof(path), "%s/%s/%s", UPGRADE_CELLULAR_USB_ROOT, device, name);
    if (length < 0 || (size_t)length >= sizeof(path))
    {
        return -ENAMETOOLONG;
    }

    file = fopen(path, "r");
    if (file == NULL)
    {
        return -errno;
    }
    fields = fscanf(file, "%x %c", value, &extra);
    (void)fclose(file);
    return fields == 1 ? 0 : -EBADMSG;
}

/**
 * @brief 校验正常USB模式的实际型号。
 */
static int _upgrade_cellular_usb_model(const char *device)
{
    char  path[PATH_MAX];
    char  model[64];
    FILE *file;
    int   length;
    int   ret;

    length = snprintf(path, sizeof(path), "%s/%s/product", UPGRADE_CELLULAR_USB_ROOT, device);
    if (length < 0 || (size_t)length >= sizeof(path))
    {
        return -ENAMETOOLONG;
    }

    file = fopen(path, "r");
    if (file == NULL)
    {
        return -errno;
    }
    ret = fgets(model, sizeof(model), file) != NULL &&
          strcmp(model, "RG255AA-CN\n") == 0 ? 0 : -ENODEV;
    (void)fclose(file);
    return ret;
}

/**
 * @brief 检测唯一板载模组的当前USB模式，不依赖总线号和AT串口编号。
 *
 * 仅适用于单板载目标模组的产品；存在多个候选时拒绝操作。
 */
static int _upgrade_cellular_usb_mode(upgrade_cellular_usb_mode_t *mode)
{
    struct dirent               *entry;
    DIR                         *directory;
    unsigned int                 vendor;
    unsigned int                 product;
    upgrade_cellular_usb_mode_t  candidate;
    bool                         found;
    int                          ret;

    directory = opendir(UPGRADE_CELLULAR_USB_ROOT);
    if (directory == NULL)
    {
        return -errno;
    }

    found = false;
    ret = 0;
    for (;;)
    {
        errno = 0;
        entry = readdir(directory);
        if (entry == NULL)
        {
            ret = errno != 0 ? -errno : found ? 0 : -ENODEV;
            break;
        }

        if (!isdigit((unsigned char)entry->d_name[0]) || strchr(entry->d_name, '-') == NULL ||
            strchr(entry->d_name, ':') != NULL)
        {
            continue;
        }
        if (_upgrade_cellular_usb_id(entry->d_name, "idVendor", &vendor) != 0 ||
            (vendor != 0x2c7cU && vendor != 0x2eccU))
        {
            continue;
        }
        ret = _upgrade_cellular_usb_id(entry->d_name, "idProduct", &product);
        if (ret != 0)
        {
            break;
        }

        if (vendor == 0x2c7cU && product == 0x600bU)
        {
            ret = _upgrade_cellular_usb_model(entry->d_name);
            if (ret != 0)
            {
                break;
            }
            candidate = UPGRADE_CELLULAR_USB_NORMAL;
        }
        else if (vendor == 0x2eccU && product == 0x3002U)
        {
            candidate = UPGRADE_CELLULAR_USB_DOWNLOAD;
        }
        else
        {
            continue;
        }

        if (found)
        {
            ret = -ENOTUNIQ;
            break;
        }
        *mode = candidate;
        found = true;
    }

    (void)closedir(directory);
    return ret;
}

/**
 * @brief 将QDloader退出状态转换为负errno，保留未确认Flash完成的错误语义。
 */
static int _upgrade_cellular_exit_status(int status)
{
    if (!WIFEXITED(status))
    {
        fprintf(stderr, "UPGRADE: QDloader abnormal exit status=%d\n", status);
        return -EINTR;
    }

    fprintf(stderr, "UPGRADE: QDloader exit=%d\n", WEXITSTATUS(status));
    switch (WEXITSTATUS(status))
    {
        case 0:   return 0;
        case 1:   return -EIO;
        case 2:   return -EINVAL;
        case 3:   return -EUCLEAN;
        case 4:   return -EREMOTEIO;
        case 127: return -ENOEXEC;
        default:  return -EPROTO;
    }
}

/**
 * @brief 解析完整QDloader日志行，只将可识别的烧录进度转发给上层。
 */
static void _upgrade_cellular_report_line(const char *line, upgrade_progress_t progress, void *context)
{
    const char   *text = line;
    unsigned int percent;
    int          consumed = 0;

    if (line[0] == '[')
    {
        text = strchr(line, ']');
        if (text == NULL || text[1] != ' ')
        {
            return;
        }
        text += 2;
    }

    if (sscanf(text, "Flash progress: %u%%%n", &percent, &consumed) == 1 &&
        consumed > 0 && text[consumed] == '\0' && percent <= 100U)
    {
        // QDloader的烧录百分比含估算成分，预留重枚举和ATI验证区间。
        progress(percent * 90U / 100U, false, "正在烧录5G固件（预计进度）", context);
    }
    else if (strncmp(text, "Flash completed: module reported ready/disconnect",
                     sizeof("Flash completed: module reported ready/disconnect") - 1U) == 0 ||
             strncmp(text, "Waiting for normal USB and ATI", sizeof("Waiting for normal USB and ATI") - 1U) == 0)
    {
        progress(92U, true, "正在等待5G模组恢复", context);
    }
}

/**
 * @brief 执行包内QDloader并回收真实子进程，查询捕获输出，烧录按需转发进度。
 *
 * 不中途杀死烧录子进程，读取失败时仍回收子进程后才返回。
 */
static int _upgrade_cellular_execute(char *const arguments[], char *output, size_t capacity, upgrade_progress_t progress, void *context)
{
    char    buffer[256];
    char    line[512];
    size_t  line_used = 0U;
    bool    line_invalid = false;
    bool    capture = output != NULL || progress != NULL;
    int     descriptors[2] = {-1, -1};
    size_t  used;
    size_t  copy;
    ssize_t count;
    pid_t   child;
    pid_t   waited;
    int     status;
    int     ret;

    if (output != NULL)
    {
        if (capacity == 0U)
        {
            return -EINVAL;
        }
        output[0] = '\0';
    }
    if (capture && pipe2(descriptors, O_CLOEXEC) != 0)
    {
        return -errno;
    }

    child = fork();
    if (child < 0)
    {
        ret = -errno;
        if (capture)
        {
            close(descriptors[0]);
            close(descriptors[1]);
        }
        return ret;
    }

    if (child == 0)
    {
        if (capture)
        {
            close(descriptors[0]);
            if (descriptors[1] == STDOUT_FILENO)
            {
                if (fcntl(descriptors[1], F_SETFD, 0) < 0)
                {
                    _exit(127);
                }
            }
            else
            {
                if (dup2(descriptors[1], STDOUT_FILENO) < 0)
                {
                    _exit(127);
                }
                close(descriptors[1]);
            }
        }
        execv(arguments[0], arguments);
        _exit(127);
    }

    ret = 0;
    used = 0U;
    if (capture)
    {
        close(descriptors[1]);
        for (;;)
        {
            count = read(descriptors[0], buffer, sizeof(buffer));
            if (count < 0 && errno == EINTR)
            {
                continue;
            }
            if (count <= 0)
            {
                if (count < 0)
                {
                    ret = -errno;
                }
                break;
            }

            if (output != NULL)
            {
                copy = (size_t)count;
                if (copy > capacity - 1U - used)
                {
                    copy = capacity - 1U - used;
                    ret = -EOVERFLOW;
                }
                memcpy(output + used, buffer, copy);
                used += copy;
            }
            if (progress != NULL)
            {
                // 保留原始日志；不因日志解析失败改变烧录返回值。
                (void)fwrite(buffer, 1U, (size_t)count, stdout);
                (void)fflush(stdout);
                for (size_t index = 0U; index < (size_t)count; index++)
                {
                    if (buffer[index] == '\n')
                    {
                        if (!line_invalid)
                        {
                            if (line_used > 0U && line[line_used - 1U] == '\r')
                            {
                                line_used--;
                            }
                            line[line_used] = '\0';
                            _upgrade_cellular_report_line(line, progress, context);
                        }
                        line_used = 0U;
                        line_invalid = false;
                    }
                    else if (buffer[index] == '\0' || line_used >= sizeof(line) - 1U)
                    {
                        line_invalid = true;
                    }
                    else if (!line_invalid)
                    {
                        line[line_used++] = buffer[index];
                    }
                }
            }
        }
        close(descriptors[0]);
        if (output != NULL)
        {
            if (memchr(output, '\0', used) != NULL)
            {
                ret = -EBADMSG;
            }
            output[used] = '\0';
        }
    }

    do
    {
        waited = waitpid(child, &status, 0);
    }
    while (waited < 0 && errno == EINTR);
    if (waited < 0)
    {
        return -errno;
    }

    status = _upgrade_cellular_exit_status(status);
    return status != 0 ? status : ret;
}

/**
 * @brief 从成功的QDloader查询输出中提取唯一、完整的ATI版本。
 */
static int _upgrade_cellular_read_version(char *tool, char *version)
{
    char        output[UPGRADE_CELLULAR_QUERY_BYTES];
    char       *arguments[] = {tool, "-q", NULL};
    char       *saved;
    char       *line;
    char       *text;
    size_t      length;
    bool        found;
    int         ret;

    ret = _upgrade_cellular_execute(arguments, output, sizeof(output), NULL, NULL);
    if (ret != 0)
    {
        return ret;
    }

    length = strlen(output);
    if (length == 0U || output[length - 1U] != '\n')
    {
        return -EBADMSG;
    }
    found = false;
    for (line = strtok_r(output, "\n", &saved); line != NULL; line = strtok_r(NULL, "\n", &saved))
    {
        text = line;
        if (line[0] == '[')
        {
            text = strstr(line, "] ");
            if (text == NULL)
            {
                continue;
            }
            text += 2;
        }
        if (strncmp(text, UPGRADE_CELLULAR_REVISION, sizeof(UPGRADE_CELLULAR_REVISION) - 1U) != 0)
        {
            continue;
        }

        text += sizeof(UPGRADE_CELLULAR_REVISION) - 1U;
        length = strlen(text);
        if (found || length <= sizeof(UPGRADE_CELLULAR_VERSION_PREFIX) - 1U ||
            length >= UPGRADE_CELLULAR_VERSION_MAX ||
            strncmp(text, UPGRADE_CELLULAR_VERSION_PREFIX, sizeof(UPGRADE_CELLULAR_VERSION_PREFIX) - 1U) != 0 ||
            strspn(text, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") != length)
        {
            return -EBADMSG;
        }
        memcpy(version, text, length + 1U);
        found = true;
    }

    return found ? 0 : -ENODATA;
}

/**
 * @brief 查询失败时检查是否仍可安全交还正常AT Owner。
 */
static bool _upgrade_cellular_normal_ready(void)
{
    upgrade_cellular_usb_mode_t mode;
    char                        device[PATH_MAX];

    return _upgrade_cellular_usb_mode(&mode) == 0 && mode == UPGRADE_CELLULAR_USB_NORMAL &&
           rg255_at_device_find(device, sizeof(device)) == 0;
}

/**
 * @brief 在蜂窝Owner已停止后，根据USB状态按需执行唯一烧录命令。
 */
static int _upgrade_cellular_run(linkg_thread_t *thread, void *context, bool *released)
{
    upgrade_cellular_task_t    *task = context;
    upgrade_cellular_usb_mode_t mode;
    char                        version[UPGRADE_CELLULAR_VERSION_MAX];
    char                       *arguments[] = {task->tool, "-f", (char *)task->package->firmware_path,
                                               "-t", (char *)task->package->version, NULL};
    int                         ret;

    *released = true;
    if (!linkg_thread_is_running(thread))
    {
        return -ECANCELED;
    }

    ret = _upgrade_cellular_usb_mode(&mode);
    if (ret != 0)
    {
        fprintf(stderr, "UPGRADE: 5G USB identification failed, error=%d\n", ret);
        return ret;
    }

    if (mode == UPGRADE_CELLULAR_USB_NORMAL)
    {
        ret = _upgrade_cellular_read_version(task->tool, version);
        if (ret != 0)
        {
            *released = _upgrade_cellular_normal_ready();
            return ret;
        }
        fprintf(stderr, "UPGRADE: 5G current=%s target=%s\n", version, task->package->version);
        if (strcmp(version, task->package->version) == 0)
        {
            fprintf(stderr, "UPGRADE: 5G firmware unchanged\n");
            return 0;
        }
    }
    else
    {
        fprintf(stderr, "UPGRADE: 5G download mode, recovery required\n");
    }

    // 下载态或烧录未成功时禁止自动恢复正常Owner，等待用户重新上电。
    *released = mode == UPGRADE_CELLULAR_USB_NORMAL;
    if (!linkg_thread_is_running(thread))
    {
        return -ECANCELED;
    }

    *released = false;
    if (task->progress != NULL)
    {
        task->progress(0U, true, "正在准备5G固件烧录", task->progress_context);
    }
    ret = _upgrade_cellular_execute(arguments, NULL, 0U, task->progress, task->progress_context);
    if (ret == 0)
    {
        *released = true;
        if (task->progress != NULL)
        {
            task->progress(98U, true, "正在恢复5G服务", task->progress_context);
        }
    }
    return ret;
}

/**
 * @brief 发布独占任务结果，唤醒仍持有工作区的升级线程。
 */
static void _upgrade_cellular_finish(void *context, int task_error, int restore_error, bool released)
{
    upgrade_cellular_task_t *task = context;

    pthread_mutex_lock(&task->lock);
    task->result = task_error != 0 ? task_error : restore_error;
    if (task->result == 0 && !released)
    {
        task->result = -EUCLEAN;
    }
    task->done = true;
    pthread_cond_signal(&task->condition);
    pthread_mutex_unlock(&task->lock);
}

/****************************** 固件升级 ******************************/

/**
 * @brief 对可选5G固件执行预检及蜂窝独占升级。
 *
 * 等待完成通知前不释放package、任务上下文或解压工作区。
 */
int upgrade_cellular_install_ex(const char *upgrade_dir, const upgrade_cellular_package_t *package, upgrade_progress_t progress, void *context)
{
    upgrade_cellular_task_t task =
    {
        .lock      = PTHREAD_MUTEX_INITIALIZER,  // 完成通知锁
        .condition = PTHREAD_COND_INITIALIZER,   // 完成通知条件
        .package   = package,                    // 借用本次固件包
        .progress  = progress,                   // 可选进度回调
        .progress_context = context,             // 借用回调上下文
        .result    = 0,                          // 初始无错误
        .done      = false                       // 尚未完成
    };
    char *arguments[] = {task.tool, "-c", "-f", NULL, NULL};
    int   length;
    int   ret;

    if (upgrade_dir == NULL || upgrade_dir[0] != '/' || package == NULL)
    {
        return -EINVAL;
    }
    if (!package->present)
    {
        return 0;
    }

    length = snprintf(task.tool, sizeof(task.tool), "%s/app/bin/qdloader", upgrade_dir);
    if (length < 0 || (size_t)length >= sizeof(task.tool))
    {
        return -ENAMETOOLONG;
    }

    arguments[3] = (char *)package->firmware_path;
    ret = _upgrade_cellular_execute(arguments, NULL, 0U, NULL, NULL);
    if (ret == 0)
    {
        ret = linkg_network_cellular_task_start_ex(_upgrade_cellular_run, _upgrade_cellular_finish, NULL, &task);
        if (ret == 0)
        {
            pthread_mutex_lock(&task.lock);
            while (!task.done)
            {
                (void)pthread_cond_wait(&task.condition, &task.lock);
            }
            ret = task.result;
            pthread_mutex_unlock(&task.lock);
        }
    }

    pthread_cond_destroy(&task.condition);
    pthread_mutex_destroy(&task.lock);
    return ret;
}


/**
 * @brief 保留不需要进度反馈的独立安装接口。
 */
int upgrade_cellular_install(const char *upgrade_dir, const upgrade_cellular_package_t *package)
{
    return upgrade_cellular_install_ex(upgrade_dir, package, NULL, NULL);
}
