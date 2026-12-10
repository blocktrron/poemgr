/* SPDX-License-Identifier: GPL-2.0-only */

#pragma once

#include <stdint.h>

#include "poemgr.h"

struct rtl8238b_priv {
	int i2c_fd;

	int i2c_bus;
	int i2c_addr;
};

/*
 * Per-port power limit tiers, matching the stock UniFi configuration. The
 * RTL8238B is an 802.3af/at PSE (class 0-4) at every tier: the 34 W tier
 * allows more than class 4 draws, it does not make the port 802.3bt.
 */
enum rtl8238b_port_tier {
	RTL8238B_PORT_TIER_15W,	/* 15.4 W (TPPL) */
	RTL8238B_PORT_TIER_19W,	/* 19.5 W (ICUT) */
	RTL8238B_PORT_TIER_34W,	/* 34 W (ICUT), high-power mode */
};

int rtl8238b_init(struct poemgr_pse_chip *pse_chip, int i2c_bus, int i2c_addr, uint32_t port_mask);

int rtl8238b_end(struct poemgr_pse_chip *pse_chip);

int rtl8238b_device_online(struct poemgr_pse_chip *pse_chip);

int rtl8238b_firmware_loaded(struct poemgr_pse_chip *pse_chip);

int rtl8238b_firmware_load(struct poemgr_pse_chip *pse_chip);

int rtl8238b_psel_get(struct poemgr_pse_chip *pse_chip);

int rtl8238b_system_power_budget_get(struct poemgr_pse_chip *pse_chip, int bank);

int rtl8238b_system_power_budget_set(struct poemgr_pse_chip *pse_chip, int bank, int watts);

int rtl8238b_ports_tier_set(struct poemgr_pse_chip *pse_chip, enum rtl8238b_port_tier tier);

int rtl8238b_port_operation_mode_get(struct poemgr_pse_chip *pse_chip, int port);

int rtl8238b_port_operation_mode_set(struct poemgr_pse_chip *pse_chip, int port, int opmode);

int rtl8238b_port_detection_classification_set(struct poemgr_pse_chip *pse_chip, int port, int enable);

int rtl8238b_port_poe_class_get(struct poemgr_pse_chip *pse_chip, int port);

int rtl8238b_port_power_good_get(struct poemgr_pse_chip *pse_chip, int port);

int rtl8238b_port_voltage_get(struct poemgr_pse_chip *pse_chip, int port);

int rtl8238b_port_current_get(struct poemgr_pse_chip *pse_chip, int port);

int rtl8238b_port_power_get(struct poemgr_pse_chip *pse_chip, int port);

int rtl8238b_port_power_limit_get(struct poemgr_pse_chip *pse_chip, int port);

int rtl8238b_port_faults_get(struct poemgr_pse_chip *pse_chip, int port);

int rtl8238b_export_metric(struct poemgr_pse_chip *pse_chip, struct poemgr_metric *output, int metric);

int rtl8238b_export_port_metric(struct poemgr_pse_chip *pse_chip, int port, struct poemgr_metric *output, int metric);
