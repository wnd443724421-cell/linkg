/**
 * @file upgrade.h
 * @brief RG255AA-CN 全量升级入口
 */
#ifndef QDLOADER_UPGRADE_H
#define QDLOADER_UPGRADE_H
#include <stdio.h>

int qd_upgrade(FILE *firmware, const char *port, const char *revision, int check_only, int version_only);

#endif
