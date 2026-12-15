/**
 * @file linkg_ethernet_phy.h
 * @brief 仅供network-eth监控线程调用的板内PHY恢复接口
 */

#ifndef LINKG_ETHERNET_PHY_H
#define LINKG_ETHERNET_PHY_H

#include <stdbool.h>

#include "linkg_thread.h"

/****************************** 生命周期 ******************************/

void linkg_ethernet_phy_init(void);
void linkg_ethernet_phy_tick(const linkg_thread_t *owner, pthread_mutex_t *control_lock);
bool linkg_ethernet_phy_pending(void);
void linkg_ethernet_phy_release(void);

#endif
