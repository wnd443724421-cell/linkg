/**
 * @file test_web_member_status.c
 * @brief 成员接口排序、信号来源和缺失值测试
 */
#include "test_assert.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "web_internal.h"
#include "linkg_switch_status.h"
#include "linkg_link_manager.h"

static linkg_switch_status_t cached;
static int cached_error;

int linkg_switch_get_status(linkg_switch_status_t *out)
{
    *out = cached;
    return cached_error;
}

uint32_t linkg_link_manager_get_id(linkg_link_access_t access)
{
    return access == LINKG_LINK_ACCESS_WIFI ? 1U : 2U;
}

static void test_members_json(void)
{
    char *response = NULL;
    cJSON *root;
    cJSON *data;
    cJSON *member;
    cJSON *cellular;
    cJSON *signal;
    cJSON *loss;
    cJSON *plan;
    linkg_switch_member_link_t *view;

    cached.role = LINKG_DEVICE_ROLE_AP;
    cached.local_node_id = 1U;
    cached.collected_us = 2000000ULL;
    cached.member_count = 2U;
    cached.members[0].node_id = 2U;
    cached.members[1].node_id = 9U;
    cached.members[1].plan.classes[0].mode = LINKG_SEND_MODE_REDUNDANT;
    cached.members[1].plan.classes[0].primary_link_id = 1U;
    cached.members[1].plan.classes[0].secondary_link_id = 2U;
    view = &cached.members[1].links[1];
    view->enabled = true;
    view->observed = true;
    view->available = true;
    view->signal_valid = true;
    view->signal_dbm = -105;
    view->signal_age_ms = 1000U;
    view->uplink_loss.state = LINKG_SWITCH_MEMBER_LOSS_IDLE;
    view->uplink_loss.updated_us = 1900000ULL;
    view->downlink_loss.state = LINKG_SWITCH_MEMBER_LOSS_STALE;
    TEST_CHECK_EQ(_linkg_web_handler_switch_status_get(NULL, &response), 0);
    root = cJSON_Parse(response);
    free(response);
    TEST_CHECK(root != NULL);
    data = cJSON_GetObjectItemCaseSensitive(root, "data");
    TEST_CHECK_EQ(cJSON_GetObjectItemCaseSensitive(data, "schema_version")->valueint, 2);
    member = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(data, "members"), 0);
    TEST_CHECK_EQ(cJSON_GetObjectItemCaseSensitive(member, "node_id")->valueint, 9);
    cellular = cJSON_GetObjectItemCaseSensitive(member, "cellular");
    signal = cJSON_GetObjectItemCaseSensitive(cellular, "signal");
    TEST_CHECK(strcmp(cJSON_GetObjectItemCaseSensitive(signal, "source")->valuestring, "peer_modem") == 0);
    TEST_CHECK_EQ(cJSON_GetObjectItemCaseSensitive(signal, "dbm")->valueint, -105);
    loss = cJSON_GetObjectItemCaseSensitive(cellular, "loss");
    TEST_CHECK_EQ(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(loss, "uplink"), "loss_permille")->valueint, 0);
    TEST_CHECK(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(loss, "downlink"), "loss_permille")));
    plan = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(member, "plan"), "services"), "realtime");
    TEST_CHECK(strcmp(cJSON_GetObjectItemCaseSensitive(plan, "mode")->valuestring, "redundant") == 0);
    TEST_CHECK(strcmp(cJSON_GetObjectItemCaseSensitive(plan, "primary")->valuestring, "wifi") == 0);
    TEST_CHECK(strcmp(cJSON_GetObjectItemCaseSensitive(plan, "secondary")->valuestring, "cellular") == 0);
    cJSON_Delete(root);

    cached.role = LINKG_DEVICE_ROLE_STA;
    cached.member_count = 0U;
    TEST_CHECK_EQ(_linkg_web_handler_switch_status_get(NULL, &response), 0);
    root = cJSON_Parse(response);
    free(response);
    data = cJSON_GetObjectItemCaseSensitive(root, "data");
    TEST_CHECK(strcmp(cJSON_GetObjectItemCaseSensitive(data, "role")->valuestring, "sta") == 0);
    TEST_CHECK_EQ(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(data, "members")), 0);
    cJSON_Delete(root);
}

static void test_errors(void)
{
    char *response = NULL;
    cJSON *root;

    cached_error = -ENODEV;
    TEST_CHECK_EQ(_linkg_web_handler_switch_status_get(NULL, &response), 0);
    root = cJSON_Parse(response);
    free(response);
    TEST_CHECK(root != NULL);
    TEST_CHECK(strcmp(cJSON_GetObjectItemCaseSensitive(root, "code")->valuestring, "error") == 0);
    cJSON_Delete(root);
    TEST_CHECK_EQ(_linkg_web_handler_switch_status_get(NULL, NULL), -EINVAL);
}

int main(void)
{
    TEST_RUN(test_members_json);
    TEST_RUN(test_errors);
    return linkg_test_finish("web_member_status");
}
