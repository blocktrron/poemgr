/* SPDX-License-Identifier: GPL-2.0-only */

#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <linux/i2c.h>
#include <linux/i2c-dev.h>

#include <sys/ioctl.h>

#include "common.h"
#include "poemgr.h"
#include "pd69104.h"
#include "pd69104_regs.h"
#include "rtl8238b.h"

#define USWLFEX_NUM_PORTS	4
#define USWLFEX_NUM_PSE_CHIPS	1
#define USWLFEX_NUM_PSE_CHIP_IDX	0
#define USWFLEX_PSE_PORTMASK	0xF

#define USWFLEX_PSE_I2C_BUS	0
#define USWFLEX_PSE_I2C_ADDR	0x20

/* Manufacturer field of the ID register (0x1B) */
#define USWFLEX_PSE_MFR_MICROSEMI	5
#define USWFLEX_PSE_MFR_REALTEK		7

/*
 * Board EEPROM: big-endian BOM number (bits 23:8) and revision (bits 7:0).
 * Ubiquiti's 7.6.11 firmware drives the RTL8238B from BOM 113-03909
 * revision 50 on. Its PSE driver also loads separate RTL8238C firmware on
 * BOM 113-04100 from revision 49 on, which is not publicly available yet.
 */
#define USWFLEX_EEPROM_MTD_NAME		"eeprom"
#define USWFLEX_EEPROM_BOMREV_OFFSET	0x10
#define USWFLEX_BOM_RTL8238B		3909
#define USWFLEX_BOM_RTL8238B_MIN_REV	50
#define USWFLEX_BOM_RTL8238C		4100
#define USWFLEX_BOM_RTL8238C_MIN_REV	49

#define USWFLEX_PSE_READY_TIMEOUT_MS	3000
#define USWFLEX_PSE_READY_POLL_MS	50

#define USWLFEX_OWN_POWER_BUDGET	5	/* Own power budget */

/*
 * Two PSE chips are found on the USW-Flex: a Microsemi PD69104B on earlier
 * hardware revisions and a Realtek RTL8238B on later ones. Both sit at the
 * same I2C address and report their manufacturer in the upper bits of
 * register 0x1B. The chip is only reachable once it is powered through the
 * flip-flop, so it is identified on first access rather than in init.
 */
enum uswflex_pse_type {
	USWFLEX_PSE_UNKNOWN,
	USWFLEX_PSE_PD69104,
	USWFLEX_PSE_RTL8238B,
	/* Needs firmware we do not have; recognised so it is never fed RTL8238B firmware */
	USWFLEX_PSE_RTL8238C,
};

static enum uswflex_pse_type uswflex_pse_type = USWFLEX_PSE_UNKNOWN;

static int uswflex_pse_mfr_read(void)
{
	union i2c_smbus_data data;
	char i2cpath[30];
	int fd, ret = -1;

	snprintf(i2cpath, sizeof(i2cpath), "/dev/i2c-%d", USWFLEX_PSE_I2C_BUS);

	fd = open(i2cpath, O_RDWR);
	if (fd < 0)
		return -1;

	if (ioctl(fd, I2C_SLAVE, USWFLEX_PSE_I2C_ADDR) < 0)
		goto out;

	if (i2c_smbus_access(fd, 1, PD69104_REG_ID, I2C_SMBUS_BYTE_DATA, &data))
		goto out;

	ret = (data.byte & PD69104_REG_ID_DEV_MASK) >> PD69104_REG_ID_DEV_SHIFT;
out:
	close(fd);
	return ret;
}

static int uswflex_mtd_find(const char *name, char *path, size_t len)
{
	char line[128], quoted[64];
	int idx, ret = -1;
	FILE *f;

	f = fopen("/proc/mtd", "r");
	if (!f)
		return -1;

	snprintf(quoted, sizeof(quoted), "\"%s\"", name);
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "mtd%d:", &idx) == 1 && strstr(line, quoted)) {
			snprintf(path, len, "/dev/mtd%d", idx);
			ret = 0;
			break;
		}
	}

	fclose(f);
	return ret;
}

/*
 * Tell which PSE is fitted from the board EEPROM. This works while the PSE
 * is not powered. It is used for reporting, and to keep RTL8238B firmware
 * away from the RTL8238C; otherwise the PSE is driven according to its ID
 * register.
 */
static enum uswflex_pse_type uswflex_pse_type_from_eeprom(void)
{
	unsigned int bom, rev;
	uint32_t bomrev;
	uint8_t buf[4];
	char path[32];
	int fd;

	if (uswflex_mtd_find(USWFLEX_EEPROM_MTD_NAME, path, sizeof(path)))
		return USWFLEX_PSE_UNKNOWN;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return USWFLEX_PSE_UNKNOWN;

	if (pread(fd, buf, sizeof(buf), USWFLEX_EEPROM_BOMREV_OFFSET) != sizeof(buf)) {
		close(fd);
		return USWFLEX_PSE_UNKNOWN;
	}
	close(fd);

	bomrev = (uint32_t)buf[0] << 24 | (uint32_t)buf[1] << 16 |
		 (uint32_t)buf[2] << 8 | buf[3];
	if (bomrev == 0xffffffff || bomrev == 0)
		return USWFLEX_PSE_UNKNOWN;

	bom = (bomrev >> 8) & 0xffff;
	rev = bomrev & 0xff;

	if (bom == USWFLEX_BOM_RTL8238B && rev >= USWFLEX_BOM_RTL8238B_MIN_REV)
		return USWFLEX_PSE_RTL8238B;

	if (bom == USWFLEX_BOM_RTL8238C)
		return rev >= USWFLEX_BOM_RTL8238C_MIN_REV ? USWFLEX_PSE_RTL8238C : USWFLEX_PSE_UNKNOWN;

	return USWFLEX_PSE_PD69104;
}

static const char *uswflex_pse_model(enum uswflex_pse_type type)
{
	switch (type) {
	case USWFLEX_PSE_PD69104:
		return "PD69104";
	case USWFLEX_PSE_RTL8238B:
		return "RTL8238B";
	case USWFLEX_PSE_RTL8238C:
		return "RTL8238C";
	default:
		return NULL;
	}
}

static int uswflex_pse_detect(struct poemgr_ctx *ctx)
{
	struct poemgr_pse_chip *psechip = poemgr_profile_pse_chip_get(ctx->profile, USWLFEX_NUM_PSE_CHIP_IDX);
	int mfr;

	if (uswflex_pse_type != USWFLEX_PSE_UNKNOWN)
		return 0;

	mfr = uswflex_pse_mfr_read();
	switch (mfr) {
	case USWFLEX_PSE_MFR_MICROSEMI:
		if (pd69104_init(psechip, USWFLEX_PSE_I2C_BUS, USWFLEX_PSE_I2C_ADDR, USWFLEX_PSE_PORTMASK))
			return -1;
		uswflex_pse_type = USWFLEX_PSE_PD69104;
		return 0;
	case USWFLEX_PSE_MFR_REALTEK:
		if (uswflex_pse_type_from_eeprom() == USWFLEX_PSE_RTL8238C) {
			psechip->model = uswflex_pse_model(USWFLEX_PSE_RTL8238C);
			uswflex_pse_type = USWFLEX_PSE_RTL8238C;
			return 0;
		}
		if (rtl8238b_init(psechip, USWFLEX_PSE_I2C_BUS, USWFLEX_PSE_I2C_ADDR, USWFLEX_PSE_PORTMASK))
			return -1;
		uswflex_pse_type = USWFLEX_PSE_RTL8238B;
		return 0;
	case -1:
		/* PSE not powered */
		return -1;
	default:
		fprintf(stderr, "Unknown PSE manufacturer %d\n", mfr);
		return -1;
	}
}

/*
 * The PSE samples the TPS2373 PD controller outputs (TPH, TPL, BT) on three
 * input pins, which tells which kind of PoE the switch is powered from.
 */
static enum poemgr_poe_type poemgr_uswflex_psel_to_poe_type(int psel)
{
	switch(psel) {
		case 0:
		/* 1: Non-standard PoE++ */
		case 1:
		case 2:
		/* 3: Included adapter */
		case 3:
		case 4:
		case 6:
			return POEMGR_POE_TYPE_BT;
		case 5:
			return POEMGR_POE_TYPE_AT;
		case 7:
			return POEMGR_POE_TYPE_AF;
		default:
			fprintf(stderr, "Unknown PoE input 0x%02X\n", psel);
	}

	return -1;
}

static int poemgr_uswflex_read_psel(struct poemgr_ctx *ctx)
{
	struct poemgr_pse_chip *psechip = poemgr_profile_pse_chip_get(ctx->profile, USWLFEX_NUM_PSE_CHIP_IDX);
	int reg;

	if (uswflex_pse_detect(ctx))
		return -1;

	if (uswflex_pse_type == USWFLEX_PSE_RTL8238B)
		return rtl8238b_psel_get(psechip);

	/* PSE has 4 input pins (4 bits in register), the USW-Flex only cares for the first 3 LSB */
	reg = pd69104_pwrgd_pin_status_get(psechip);
	if (reg < 0)
		return reg;

	return reg & 0x7;
}

static enum poemgr_poe_type poemgr_uswflex_read_power_input(struct poemgr_ctx *ctx)
{
	int psel = poemgr_uswflex_read_psel(ctx);

	if (psel < 0)
		return -1;

	return poemgr_uswflex_psel_to_poe_type(psel);
}

static int poemgr_uswflex_get_power_budget(enum poemgr_poe_type poe_type)
{
	/* Watts */
	switch (poe_type) {
		case POEMGR_POE_TYPE_BT:
			return 51 - USWLFEX_OWN_POWER_BUDGET;
		case POEMGR_POE_TYPE_AT:
			return 25 - USWLFEX_OWN_POWER_BUDGET;
		case POEMGR_POE_TYPE_AF:
		default:
			return 13 - USWLFEX_OWN_POWER_BUDGET;
	}
}

static int poemgr_uswflex_effective_budget(struct poemgr_ctx *ctx)
{
	if (ctx->settings.power_budget > 0)
		return ctx->settings.power_budget;

	return poemgr_uswflex_get_power_budget(poemgr_uswflex_read_power_input(ctx));
}

/*
 * Per-port limits on the RTL8238B follow the input type, as on the stock
 * firmware. With a configured budget, use the largest tier the budget covers.
 */
static enum rtl8238b_port_tier poemgr_uswflex_rtl8238b_tier(struct poemgr_ctx *ctx, int budget)
{
	enum poemgr_poe_type poe_type;

	if (ctx->settings.power_budget > 0) {
		if (budget >= poemgr_uswflex_get_power_budget(POEMGR_POE_TYPE_BT))
			return RTL8238B_PORT_TIER_BT;
		if (budget >= poemgr_uswflex_get_power_budget(POEMGR_POE_TYPE_AT))
			return RTL8238B_PORT_TIER_AT;
		return RTL8238B_PORT_TIER_AF;
	}

	poe_type = poemgr_uswflex_read_power_input(ctx);
	if (poe_type == POEMGR_POE_TYPE_BT)
		return RTL8238B_PORT_TIER_BT;
	if (poe_type == POEMGR_POE_TYPE_AT)
		return RTL8238B_PORT_TIER_AT;
	return RTL8238B_PORT_TIER_AF;
}

static int poemgr_uswflex_init_chip(struct poemgr_ctx *ctx) {
	/* The PSE is identified on first access, see uswflex_pse_detect() */
	return 0;
}

static int poemgr_uswflex_ready(struct poemgr_ctx *ctx) {
	struct poemgr_pse_chip *psechip = poemgr_profile_pse_chip_get(ctx->profile, USWLFEX_NUM_PSE_CHIP_IDX);

	/* Check if PSE is up. */
	if (uswflex_pse_detect(ctx)) {
		/* Still report which PSE is fitted */
		if (!psechip->model)
			psechip->model = uswflex_pse_model(uswflex_pse_type_from_eeprom());
		return 0;
	}

	if (uswflex_pse_type == USWFLEX_PSE_RTL8238C)
		return 0;

	if (uswflex_pse_type == USWFLEX_PSE_RTL8238B)
		return rtl8238b_device_online(psechip) && rtl8238b_firmware_loaded(psechip) == 1;

	return pd69104_device_online(psechip);
}

static int poemgr_uswflex_enable_chip(struct poemgr_ctx *ctx) {
	struct poemgr_pse_chip *psechip = poemgr_profile_pse_chip_get(ctx->profile, USWLFEX_NUM_PSE_CHIP_IDX);
	int waited;

	/* Check if PSE is up. Only reset the PSE chip in case the device is not reachable. */
	if (uswflex_pse_detect(ctx)) {
		/* Toggle FlipFlop */
		/* ToDo Replace this with libgpiod at some point. Not part of OpenWrt core yet. */
		system("/usr/lib/poemgr/uswlite-pse-enable 0 &> /dev/null");

		for (waited = 0; uswflex_pse_detect(ctx); waited += USWFLEX_PSE_READY_POLL_MS) {
			if (waited >= USWFLEX_PSE_READY_TIMEOUT_MS) {
				fprintf(stderr, "PSE did not come up\n");
				return 1;
			}
			usleep(USWFLEX_PSE_READY_POLL_MS * 1000);
		}
	}

	if (uswflex_pse_type == USWFLEX_PSE_RTL8238C) {
		fprintf(stderr, "This switch has an RTL8238C PSE, which needs firmware that is not supported yet\n");
		return 1;
	}

	/* The RTL8238B loses its firmware whenever it is powered down */
	if (uswflex_pse_type == USWFLEX_PSE_RTL8238B && rtl8238b_firmware_loaded(psechip) != 1) {
		if (rtl8238b_firmware_load(psechip))
			return 1;
	}

	return 0;
}

static int poemgr_uswflex_disable_chip(struct poemgr_ctx *ctx)
{
	/* Always disable chip, regardless whether it is reachable or not */
	system("/usr/lib/poemgr/uswlite-pse-enable 1 &> /dev/null");

	return 0;
}

/* PD69104 power registers have a resolution of 1 W */
static int poemgr_uswflex_w_to_mw(int watts)
{
	return watts < 0 ? watts : watts * 1000;
}

static int poemgr_uswflex_update_port_status(struct poemgr_ctx *ctx, int port)
{
	struct poemgr_pse_chip *psechip = poemgr_profile_pse_chip_get(ctx->profile, USWLFEX_NUM_PSE_CHIP_IDX);
	struct poemgr_port_status *port_status = &ctx->ports[port].status;

	/* power and power_limit are reported in mW for both PSE variants */
	if (uswflex_pse_type == USWFLEX_PSE_RTL8238B) {
		port_status->power = rtl8238b_port_power_get(psechip, port);
		port_status->active = rtl8238b_port_power_good_get(psechip, port);
		port_status->power_limit = rtl8238b_port_power_limit_get(psechip, port);
		port_status->enabled = rtl8238b_port_operation_mode_get(psechip, port) == PD69104_REG_OPMD_AUTO;
		port_status->faults = rtl8238b_port_faults_get(psechip, port);
		port_status->poe_class = rtl8238b_port_poe_class_get(psechip, port);

		return 0;
	}

	port_status->power = poemgr_uswflex_w_to_mw(pd69104_port_power_consumption_get(psechip, port));
	port_status->active = pd69104_port_power_good_get(psechip, port);
	port_status->power_limit = poemgr_uswflex_w_to_mw(pd69104_port_power_limit_get(psechip, port));
	port_status->enabled = pd69104_port_operation_mode_get(psechip, port) == PD69104_REG_OPMD_AUTO;
	port_status->faults = pd69104_port_faults_get(psechip, port);
	port_status->poe_class = pd69104_port_poe_class_get(psechip, port);

	return 0;
}

static int poemgr_uswflex_update_output_status(struct poemgr_ctx *ctx)
{
	struct poemgr_pse_chip *psechip = poemgr_profile_pse_chip_get(ctx->profile, USWLFEX_NUM_PSE_CHIP_IDX);
	int psel;

	ctx->output_status.power_budget = poemgr_uswflex_effective_budget(ctx);
	ctx->output_status.type = POEMGR_POE_TYPE_AT;

	if (uswflex_pse_type == USWFLEX_PSE_RTL8238B) {
		/* Report what is programmed into the chip */
		psel = rtl8238b_psel_get(psechip);
		if (psel >= 0)
			ctx->output_status.power_budget = rtl8238b_system_power_budget_get(psechip, psel);

		switch (poemgr_uswflex_rtl8238b_tier(ctx, ctx->output_status.power_budget)) {
		case RTL8238B_PORT_TIER_BT:
			ctx->output_status.type = POEMGR_POE_TYPE_BT;
			break;
		case RTL8238B_PORT_TIER_AF:
			ctx->output_status.type = POEMGR_POE_TYPE_AF;
			break;
		default:
			break;
		}
	}

	/* Reported in mW, as the other profiles do; configured in W */
	if (ctx->output_status.power_budget > 0)
		ctx->output_status.power_budget *= 1000;

	return 0;
}

static int poemgr_uswflex_update_input_status(struct poemgr_ctx *ctx)
{
	ctx->input_status.type = poemgr_uswflex_read_power_input(ctx);

	return 0;
}

static int poemgr_uswflex_export_port_metric(struct poemgr_ctx *ctx, int port, struct poemgr_metric *output, int metric)
{
	struct poemgr_pse_chip *psechip = poemgr_profile_pse_chip_get(ctx->profile, USWLFEX_NUM_PSE_CHIP_IDX);

	if (uswflex_pse_type == USWFLEX_PSE_RTL8238B)
		return rtl8238b_export_port_metric(psechip, port, output, metric);

	output->type = POEMGR_METRIC_END;
	return 0;
}

static int poemgr_uswflex_rtl8238b_apply_config(struct poemgr_ctx *ctx)
{
	struct poemgr_pse_chip *psechip = poemgr_profile_pse_chip_get(ctx->profile, USWLFEX_NUM_PSE_CHIP_IDX);
	struct poemgr_port_settings *port_settings;
	int poe_budget, psel, enable, opmode;

	if (!poemgr_uswflex_ready(ctx)) {
		fprintf(stderr, "RTL8238B is not running, can't apply configuration\n");
		return 1;
	}

	psel = rtl8238b_psel_get(psechip);
	if (psel < 0)
		return 1;

	/* Program the budget into the power bank selected by the input */
	poe_budget = poemgr_uswflex_effective_budget(ctx);
	if (rtl8238b_system_power_budget_set(psechip, psel, poe_budget) < 0)
		return 1;

	if (rtl8238b_ports_tier_set(psechip, poemgr_uswflex_rtl8238b_tier(ctx, poe_budget)) < 0)
		return 1;

	for (int i = 0; i < USWLFEX_NUM_PORTS; i++) {
		port_settings = &ctx->ports[i].settings;
		enable = port_settings->name && !port_settings->disabled;

		opmode = rtl8238b_port_operation_mode_get(psechip, i);
		if (opmode < 0)
			return 1;

		if (!enable) {
			if (rtl8238b_port_operation_mode_set(psechip, i, PD69104_REG_OPMD_SHUTDOWN) < 0)
				return 1;
			continue;
		}

		if (opmode == PD69104_REG_OPMD_AUTO)
			continue;

		if (rtl8238b_port_detection_classification_set(psechip, i, 1) < 0 ||
		    rtl8238b_port_operation_mode_set(psechip, i, PD69104_REG_OPMD_AUTO) < 0)
			return 1;

		/*
		 * The PSE powers ports in the order they finish negotiation
		 * rather than by priority. Bring them up one at a time, so
		 * the lower port numbers win when the budget runs out.
		 */
		sleep(1);
	}

	return 0;
}

static int poemgr_uswflex_apply_config(struct poemgr_ctx *ctx)
{
	struct poemgr_pse_chip *psechip = poemgr_profile_pse_chip_get(ctx->profile, USWLFEX_NUM_PSE_CHIP_IDX);
	struct poemgr_port_settings *port_settings;
	int port_settings_available;
	int port_opmode;
	int ret = 0;

	int poe_budget;

	if (uswflex_pse_detect(ctx)) {
		fprintf(stderr, "PSE is not reachable\n");
		return 1;
	}

	if (uswflex_pse_type == USWFLEX_PSE_RTL8238B)
		return poemgr_uswflex_rtl8238b_apply_config(ctx);

	poe_budget = poemgr_uswflex_effective_budget(ctx);

	/* Set global power limit (Input - CPU)
	 * Write this to all banks (a bank maps to the state of PGD[2:0]).
	 */
	for (int i = 0; i < PD69104_REG_PWR_BNK_NUM_BANKS; i++) {
		ret = pd69104_system_power_budget_set(psechip, i, poe_budget);
		if (ret < 0)
			goto out;
	}

	for (int i = 0; i < USWLFEX_NUM_PORTS; i++) {
		/* Apply settings */
		port_settings = &ctx->ports[i].settings;
		port_settings_available = !!port_settings->name;

		/* Set port operation mode */
		port_opmode = PD69104_REG_OPMD_AUTO;
		if (port_settings->disabled || !port_settings_available)
			port_opmode = PD69104_REG_OPMD_SHUTDOWN;
		ret = pd69104_port_operation_mode_set(psechip, i, port_opmode);
		if (ret < 0)
			goto out;

		/* Shutdown implicitly disables detection as well as classification */
		if (port_opmode != PD69104_REG_OPMD_SHUTDOWN) {
			ret = pd69104_port_detection_classification_set(psechip, i, 1);
			if (ret < 0)
				goto out;
		}

		/* Set output limit per port */
		ret = pd69104_port_power_limit_set(psechip, i, poe_budget);
		if (ret < 0)
			goto out;

	}

	/* ToDo: Set output priority */
out:
	return 0;
}

struct poemgr_profile poemgr_profile_uswflex = {
	.name = "usw-flex",
	.num_ports = USWLFEX_NUM_PORTS,
	.ready = &poemgr_uswflex_ready,
	.enable = &poemgr_uswflex_enable_chip,
	.disable = &poemgr_uswflex_disable_chip,
	.init = &poemgr_uswflex_init_chip,
	.apply_config = &poemgr_uswflex_apply_config,
	.update_port_status = &poemgr_uswflex_update_port_status,
	.update_output_status = &poemgr_uswflex_update_output_status,
	.update_input_status = &poemgr_uswflex_update_input_status,
	.export_port_metric = &poemgr_uswflex_export_port_metric,
	.num_pse_chips = USWLFEX_NUM_PSE_CHIPS,
};
