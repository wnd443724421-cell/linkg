/**
 * @file wtp_test.c
 * @brief 在主机构建中通过模拟 USB 和时钟验证 WTP 状态机。
 */
#include <assert.h>
#include <string.h>

#define clock_gettime mock_clock_gettime
#define usleep mock_usleep
#include "FBFDownloader/WtptpDownloader.c"

static const char *case_name;
static uint64_t elapsed;
static unsigned image_count, flash_messages, disconnects, data_replies;
static uint8_t command;
static int flash_stage, rom;
static unsigned short_timeout_seen;

static int is_case(const char *name) { return strcmp(case_name, name) == 0; }

int mock_clock_gettime(clockid_t id, struct timespec *now)
{
    assert(id == CLOCK_MONOTONIC);
    now->tv_sec = elapsed / 1000;
    now->tv_nsec = (elapsed % 1000) * 1000000;
    return 0;
}

int mock_usleep(useconds_t usec)
{
    elapsed += usec / 1000;
    return 0;
}

void qd_log(const char *format, ...) { (void)format; }
void set_transfer_allbytes(long long bytes) { (void)bytes; }
void update_transfer_bytes(long long bytes) { (void)bytes; }

int qd_usb_send(int fd, const void *data, size_t size, unsigned timeout_ms)
{
    assert(fd == 7 && timeout_ms > 0 && timeout_ms <= QD_WTP_WRITE_MS);
    command = *(const uint8_t *)data;
    if (command == DONE && image_count == 2 && !rom) flash_stage = 1;
    if (command == DISCONNECT) ++disconnects;
    if (flash_stage && command == MESSAGE && timeout_ms < QD_WTP_WRITE_MS) ++short_timeout_seen;
    ++elapsed;
    return size;
}

int sendSync(int fd, const void *data, size_t size, int zlp)
{
    assert(fd == 7 && data && !zlp);
    command = DATA;
    ++elapsed;
    return size;
}

static void value(WTPSTATUS *status, unsigned off, uint32_t n)
{
    n = htole32(n);
    memcpy(status->Data + off, &n, sizeof(n));
}

int recvSync(int fd, void *data, size_t length, unsigned timeout_ms)
{
    assert(fd == 7 && length >= 18 && timeout_ms > 0 && timeout_ms <= QD_WTP_READ_MS);
    WTPSTATUS *status = data;
    memset(status, 0, 18);
    status->CMD = command;
    size_t header = offsetof(WTPSTATUS, Data);
    ++elapsed;
    switch (command)
    {
        case PREAMBLE:
            if (is_case("preamble-unanswered") || is_case("preamble-no-handshake"))
            {
                errno = ETIMEDOUT;
                return -1;
            }
            return offsetof(WTPSTATUS, Flags);
        case MESSAGE:
            if (!flash_stage)
            {
                if (is_case("preamble-no-handshake"))
                {
                    errno = ETIMEDOUT;
                    return -1;
                }
                if (is_case("error-handshake"))
                {
                    status->DLEN = 6;
                    status->Data[0] = WTPTPERRORREPORT;
                    value(status, 2, 1);
                    break;
                }
                status->Status = NACK;
                break;
            }
            ++flash_messages;
            status->DLEN = 6;
            if ((is_case("error-first") && flash_messages == 1) ||
                (is_case("error-later") && flash_messages == 2) ||
                is_case("error-length"))
            {
                status->Data[0] = WTPTPERRORREPORT;
                value(status, 2, 1);
                if (is_case("error-length")) status->DLEN = 1;
                break;
            }
            if (is_case("inflight-timeout") && timeout_ms < QD_WTP_READ_MS)
            {
                ++short_timeout_seen;
                elapsed += timeout_ms;
                errno = ETIMEDOUT;
                return -1;
            }
            if (is_case("pending-timeout")) status->Flags = MESSAGEPENDING;
            if (is_case("busy-timeout") || is_case("pending-timeout") || is_case("inflight-timeout"))
                value(status, 2, PlatformBusy);
            else
                value(status, 2, (is_case("ready-first") || flash_messages >= 2) ? PlatformReady : PlatformBusy);
            break;
        case GETVERSION:
            status->DLEN = 12;
            memcpy(status->Data, rom ? "0000" : "1133", 4);
            value(status, 4, 0x06012014);
            memcpy(status->Data + 8, "3AZN", 4);
            if (is_case("rom-lapw") || is_case("rom-lapw-invalid"))
            {
                memcpy(status->Data, "2005", 4);
                value(status, 4, is_case("rom-lapw") ? 0x04252024 : 0x04252025);
                memcpy(status->Data + 8, "WPAL", 4);
            }
            if (is_case("rom-unknown-processor")) memcpy(status->Data + 8, "UNKN", 4);
            if (is_case("ddr-variant") || is_case("ddr-no-match"))
            {
                status->DLEN = 24;
                status->Data[12] = '8';
                status->Data[13] = '0';
                status->Data[16] = 0x55;
            }
            if (is_case("truncated-payload")) return header + 11;
            break;
        case SELECTIMAGE:
            status->DLEN = 4;
            ++image_count;
            if (is_case("repeat-tim") || is_case("rom-repeat-tim"))
            {
                value(status, 0, TIMH);
            }
            else if (is_case("repeat-fbf") || is_case("rom-repeat-dkb"))
            {
                value(status, 0, rom ? DKBI : FBFD);
            }
            else if (is_case("multi-image"))
            {
                value(status, 0, image_count == 1 ? TIMH : image_count == 2 ? PART : FBFD);
            }
            else if (is_case("reverse-order") || is_case("rom-reverse-order"))
            {
                value(status, 0, image_count == 2 ? TIMH : rom ? DKBI : FBFD);
            }
            else
            {
                value(status, 0, image_count == 1 ? TIMH : rom ? DKBI : FBFD);
            }
            break;
        case VERIFYIMAGE:
            if (is_case("short-header")) return 1;
            if (is_case("verify-nack")) status->Status = NACK;
            break;
        case DATAHEADER:
            status->DLEN = 4;
            value(status, 0, is_case("oversized-buffer") ? QD_WTP_MAX_CHUNK + 1 : 64);
            break;
        case DATA:
            ++data_replies;
            if (is_case("rom-nack") || is_case("fast-nack")) status->Status = NACK;
            if (is_case("rom-wrong-command")) status->CMD = DONE;
            break;
        case DISCONNECT:
            if (is_case("disconnect-loss"))
            {
                errno = ENODEV;
                return -1;
            }
            break;
    }
    return header + status->DLEN;
}

size_t qd_fbf_read(struct CBinFileWtp *me, unsigned image, uint32_t offset, void *buffer, size_t size)
{
    assert(me && image < me->image_count && offset + size <= me->images[image].size);
    if (is_case("ddr-variant"))
    {
        assert(image == 4 || image == 5);
    }
    if (is_case("multi-image") && me->images[image].id == PART && size == 64)
    {
        assert(offset == 0);
    }
    memset(buffer, 0, size);
    return size;
}

/**
 * @brief 在模拟 USB 端点上运行一次真实 WTP 传输阶段。
 */
int qd_wtp_test_stage(const char *name, qd_flash_state_t *flash_state)
{
    case_name = name;
    elapsed = 0;
    image_count = 0;
    flash_messages = 0;
    disconnects = 0;
    data_replies = 0;
    command = 0;
    flash_stage = 0;
    short_timeout_seen = 0;
    rom = strstr(case_name, "rom-") == case_name;

    struct CBinFileWtp me = { .usbfd = 7, .image_count = QD_FBF_IMAGES };
    const uint32_t ids[] = { TIMH, DKBI, TIMH, FBFD };
    for (unsigned i = 0; i < QD_FBF_IMAGES; ++i)
    {
        me.images[i] = (struct qd_fbf_image){ .size = 96, .id = ids[i], .ddr = QD_FBF_DDR_ANY, .kind = i };
    }
    if (is_case("oversized-buffer"))
    {
        me.images[QD_FBF_FLASH_TIM].size = QD_WTP_MAX_CHUNK + 1;
    }
    if (is_case("ddr-variant"))
    {
        me.images[4] = me.images[QD_FBF_FLASH_TIM];
        me.images[5] = me.images[QD_FBF_FLASH];
        me.images[4].ddr = me.images[5].ddr = 0x0855;
        me.images[6] = me.images[QD_FBF_FLASH_TIM];
        me.images[7] = me.images[QD_FBF_FLASH];
        me.images[6].ddr = me.images[7].ddr = 0x0955;
        me.image_count = 8;
    }
    else if (is_case("ddr-no-match"))
    {
        me.images[QD_FBF_FLASH_TIM].ddr = me.images[QD_FBF_FLASH].ddr = 0x0955;
    }
    else if (is_case("multi-image"))
    {
        me.images[4] = (struct qd_fbf_image){ .size = 96, .id = PART, .ddr = QD_FBF_DDR_ANY, .kind = QD_FBF_FLASH };
        me.image_count = 5;
    }
    return WtptpDownLoad_GetDeviceBootType(&me, flash_state);
}

#ifndef QD_WTP_FIXTURE_ONLY
int main(int argc, char **argv)
{
    assert(argc == 2);
    qd_flash_state_t flash_state = QD_FLASH_NOT_STARTED;
    int ret = qd_wtp_test_stage(argv[1], &flash_state);
    if (is_case("normal") || is_case("disconnect-loss") || is_case("ready-first") ||
        is_case("reverse-order") || is_case("preamble-unanswered") || is_case("ddr-variant"))
    {
        assert(ret == 0 && flash_state == QD_FLASH_COMPLETED && disconnects == 1);
        assert(flash_messages == (is_case("ready-first") ? 1 : 2));
    }
    else if (is_case("multi-image"))
    {
        assert(ret == 0 && flash_state == QD_FLASH_COMPLETED && image_count == 3 && flash_messages >= 4);
    }
    else if (is_case("ddr-no-match"))
    {
        assert(ret == -EPROTO && flash_state == QD_FLASH_NOT_STARTED && image_count == 0);
    }
    else if (is_case("rom-normal") || is_case("rom-reverse-order") || is_case("rom-lapw"))
    {
        assert(ret == 10 && flash_state == QD_FLASH_NOT_STARTED && disconnects == 1 && flash_messages == 0 && data_replies == 4);
    }
    else
    {
        assert(ret < 0 && disconnects == 0);
        if (rom || is_case("error-handshake") || is_case("truncated-payload") ||
            is_case("preamble-no-handshake"))
        {
            assert(flash_state == QD_FLASH_NOT_STARTED);
        }
        else
        {
            assert(flash_state == QD_FLASH_UNKNOWN);
        }
        if (is_case("rom-lapw-invalid") || is_case("rom-unknown-processor"))
            assert(image_count == 0 && flash_messages == 0 && data_replies == 0);
        if (is_case("repeat-tim") || is_case("repeat-fbf") ||
            is_case("rom-repeat-tim") || is_case("rom-repeat-dkb"))
        {
            assert(ret == -EPROTO && image_count == 2 && flash_messages == 0);
        }
        if (strstr(case_name, "timeout"))
        {
            assert(ret == -ETIMEDOUT && elapsed >= QD_WTP_FLASH_WAIT_MS);
            assert(short_timeout_seen > 0);
        }
        if (is_case("error-first") || is_case("error-later") || is_case("error-handshake"))
            assert(ret == -EREMOTEIO);
        if (is_case("oversized-buffer"))
        {
            assert(ret == -EMSGSIZE && image_count == 1 && data_replies == 0);
        }
        if (is_case("error-length")) assert(ret == -EPROTO);
    }
    printf("%s: PASS (rc=%d, flash_state=%d, flash_messages=%u, disconnect=%u)\n",
           case_name, ret, flash_state, flash_messages, disconnects);
}

#endif
