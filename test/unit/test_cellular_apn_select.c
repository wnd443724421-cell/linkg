/**
 * @file test_cellular_apn_select.c
 * @brief 真实PDP APN选择及运营商隔离测试
 * @author Dawn
 * @version 1.0.0
 * @date 2026-12-01
 */

#include "test_assert.h"

#include <stdio.h>
#include <string.h>

#include "../../modules/cellular/fsm/cellular_fsm_pdp.c"

/****************************** 测试上下文 ******************************/

static const char *g_test_imsi = "460110123456789"; // 模拟SIM身份
static int         g_test_imsi_error;              // IMSI查询错误

/****************************** 模组查询替身 ******************************/

/**
 * @brief 仅替换IMSI查询，实际执行生产APN选择逻辑。
 */
int rg255_cmd_get_imsi(at_channel_t *channel, char *imsi, int size)
{
    (void)channel;
    if (g_test_imsi_error != 0)
    {
        return g_test_imsi_error;
    }
    int length = snprintf(imsi, (size_t)size, "%s", g_test_imsi);
    return length < 0 || length >= size ? -ENOSPC : 0;
}

/****************************** 选择测试 ******************************/

/**
 * @brief 验证默认、动态、跨运营商回退及大小写匹配。
 */
static void test_operator_matrix(void)
{
    static const struct
    {
        const char *imsi;     // SIM身份
        const char *user;     // 用户APN
        const char *expected; // 预期有效APN
        const char *operator; // 预期运营商
    } cases[] =
    {
        {"460110123456789", "",                "ctnet",            "telecom"},
        {"460110123456789", "ctnet",           "ctnet",            "telecom"},
        {"460110123456789", "drone.private",   "drone.private",    "telecom"},
        {"460110123456789", "unknown.private", "ctnet",            "telecom"},
        {"460110123456789", "mobile.private",  "ctnet",            "telecom"},
        {"460000123456789", "mobile.private",  "mobile.private",   "mobile"},
        {"460010123456789", "unicom.private",  "unicom.private",   "unicom"},
        {"460150123456789", "broadnet.private","broadnet.private", "broadnet"},
        {"460110123456789", "DRONE.PRIVATE",   "drone.private",    "telecom"},
        {"460000123456789", "drone.private",   "cmnet",            "mobile"},
        {"460010123456789", "",                "3gnet",            "unicom"},
        {"460150123456789", "",                "cbnet",            "broadnet"}
    };
    static const char *custom[] = {"mobile.private", "unicom.private", "drone.private", "broadnet.private"};
    linkg_cellular_config_t config = {0};
    const char *effective;
    const char *operator_name;
    at_channel_t *channel = (at_channel_t *)&config;

    for (size_t index = 0U; index < LINKG_CELLULAR_OPERATOR_COUNT; index++)
    {
        config.custom_apns[index].apn_count = 1U;
        strcpy(config.custom_apns[index].apns[0], custom[index]);
    }
    for (size_t index = 0U; index < sizeof(cases) / sizeof(cases[0]); index++)
    {
        g_test_imsi = cases[index].imsi;
        strcpy(config.apn, cases[index].user);
        TEST_CHECK_EQ(_cellular_fsm_select_effective_apn(channel, &config, &effective, &operator_name), 0);
        TEST_CHECK(effective != NULL && strcmp(effective, cases[index].expected) == 0);
        TEST_CHECK(operator_name != NULL && strcmp(operator_name, cases[index].operator) == 0);
    }


}

/**
 * @brief 无法识别SIM和查询异常时返回明确错误，不猜测APN。
 */
static void test_unknown_imsi(void)
{
    linkg_cellular_config_t config = {0};
    const char *effective = NULL;
    const char *operator_name = NULL;
    at_channel_t *channel = (at_channel_t *)&config;

    g_test_imsi = "999990123456789";
    TEST_CHECK_EQ(_cellular_fsm_select_effective_apn(channel, &config, &effective, &operator_name), -EOPNOTSUPP);
    TEST_CHECK(effective == NULL && operator_name == NULL);
    g_test_imsi = "46011";
    TEST_CHECK_EQ(_cellular_fsm_select_effective_apn(channel, &config, &effective, &operator_name), -EBADMSG);
    g_test_imsi_error = -ETIMEDOUT;
    TEST_CHECK_EQ(_cellular_fsm_select_effective_apn(channel, &config, &effective, &operator_name), -ETIMEDOUT);
    g_test_imsi_error = 0;
    TEST_CHECK_EQ(_cellular_fsm_select_effective_apn(NULL, &config, &effective, &operator_name), -EINVAL);
}

/****************************** 测试入口 ******************************/

/**
 * @brief 执行真实APN选择回归。
 */
int main(void)
{
    TEST_RUN(test_operator_matrix);
    TEST_RUN(test_unknown_imsi);
    return linkg_test_finish("cellular_apn_select");
}
