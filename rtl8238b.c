/* SPDX-License-Identifier: GPL-2.0-only */

/*
 * Realtek RTL8238B PSE attached directly to the host I2C bus.
 *
 * This is the PSE found on later Ubiquiti UniFi Switch Flex revisions. The
 * register map follows the TI TPS2386x / Microchip PD69104 layout for port
 * status and operating mode, but power budget and per-port limits are
 * configured differently.
 *
 * The chip runs from RAM firmware that has to be downloaded after every power
 * cycle. The download is done by the rtl8238b-pse kernel driver, which is
 * instantiated through sysfs for the duration of the download only, so the
 * chip stays accessible through i2c-dev afterwards.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/i2c.h>
#include <linux/i2c-dev.h>

#include <sys/ioctl.h>

#include "common.h"
#include "rtl8238b.h"

#define I2C_SMBUS_READ	1
#define I2C_SMBUS_WRITE	0

#define RTL8238B_REG_STATP(x)				(0x0c + (x))
/* Detection and class codes as in the TI TPS23881 (SLVSF02E, table 9-13) */
#define RTL8238B_REG_STATP_DETECTION_MASK		0x0f
#define RTL8238B_REG_STATP_DETECTION_SHORT_CIRCUIT	0x1
#define RTL8238B_REG_STATP_DETECTION_CPD_TOO_HIGH	0x2
#define RTL8238B_REG_STATP_DETECTION_RSIG_TOO_LOW	0x3
#define RTL8238B_REG_STATP_DETECTION_RSIG_TOO_HIGH	0x5
#define RTL8238B_REG_STATP_DETECTION_OPEN_CIRCUIT	0x6
#define RTL8238B_REG_STATP_CLASSIFICATION_MASK		0xf0
#define RTL8238B_REG_STATP_CLASSIFICATION_SHIFT		4
#define RTL8238B_REG_STATP_CLASSIFICATION_RSVD_CLASS_0	0x5
#define RTL8238B_REG_STATP_CLASSIFICATION_CLASS_0	0x6
#define RTL8238B_REG_STATP_CLASSIFICATION_OVER_CURRENT	0x7
#define RTL8238B_REG_STATP_CLASSIFICATION_CLASS_4_TYPE_1	0xc
#define RTL8238B_REG_STATP_CLASSIFICATION_MISMATCH	0xf

#define RTL8238B_REG_STATPWR				0x10
#define RTL8238B_REG_STATPWR_PWR_GOOD(x)		BIT(4 + (x))

#define RTL8238B_REG_OPMD				0x12
#define RTL8238B_REG_OPMD_PORT_SHIFT(x)			(2 * (x))
#define RTL8238B_REG_OPMD_PORT_MASK(x)			(0x3 << RTL8238B_REG_OPMD_PORT_SHIFT(x))

#define RTL8238B_REG_DETENA				0x14
#define RTL8238B_REG_DETENA_DETECTION(x)		BIT(x)
#define RTL8238B_REG_DETENA_CLASSIFICATION(x)		BIT(4 + (x))

#define RTL8238B_REG_ID					0x1b
#define RTL8238B_REG_ID_MFR_MASK			0xf8
#define RTL8238B_REG_ID_MFR_SHIFT			3
#define RTL8238B_REG_ID_MFR_REALTEK			7

#define RTL8238B_REG_VMAIN				0x2e
#define RTL8238B_REG_PORT_CURRENT(x)			(0x30 + 4 * (x))
#define RTL8238B_REG_PORT_VOLTAGE(x)			(0x32 + 4 * (x))

#define RTL8238B_REG_FIRMWARE				0x41

#define RTL8238B_REG_HPEN				0x44
#define RTL8238B_REG_HPEN_HPMODE(x)			BIT(x)
#define RTL8238B_REG_HPEN_ICUT_EN(x)			BIT(4 + (x))
#define RTL8238B_REG_HPEN_ICUT_EN_ALL			0xf0

#define RTL8238B_REG_ICUT(x)				(0x47 + 5 * (x))
#define RTL8238B_REG_ICUT_COUNT_MASK			0x3f
#define RTL8238B_REG_ICUT_ICUTRNG			BIT(6)
#define RTL8238B_REG_ILIMIT(x)				(0x48 + 5 * (x))

#define RTL8238B_REG_AVAIL_PWR(x)			(0x74 + (x) / 2)
#define RTL8238B_REG_AVAIL_PWR_SHIFT(x)			(((x) % 2) * 4)
#define RTL8238B_REG_AVAIL_PWR_30W			0xb

#define RTL8238B_REG_GPIO				0x88
#define RTL8238B_REG_GPIO_LED_SEL			BIT(6)

#define RTL8238B_REG_PSEL				0x89
#define RTL8238B_REG_PSEL_PIN_MASK			0x07
#define RTL8238B_REG_PSEL_BANK_SHIFT			3
#define RTL8238B_REG_PSEL_WRITE				(1 << 6)
#define RTL8238B_REG_PSEL_READ				(2 << 6)

#define RTL8238B_REG_PWR_BANK				0x8a
#define RTL8238B_PWR_BANK_UNITS_PER_W			16	/* 62.5 mW */

#define RTL8238B_NUM_PORTS				4

#define RTL8238B_DRIVER_NAME				"rtl8238b-pse"
#define RTL8238B_FIRMWARE_PATH				"/lib/firmware/rtl8238b-pse.bin"

static struct rtl8238b_priv *rtl8238b_priv(struct poemgr_pse_chip *pse_chip)
{
	return (struct rtl8238b_priv *) pse_chip->priv;
}

static int rtl8238b_wr(struct poemgr_pse_chip *pse_chip, uint8_t reg, uint8_t val)
{
	union i2c_smbus_data data;

	data.byte = val;

	return i2c_smbus_access(rtl8238b_priv(pse_chip)->i2c_fd, I2C_SMBUS_WRITE,
				reg, I2C_SMBUS_BYTE_DATA, &data);
}

static int rtl8238b_rr(struct poemgr_pse_chip *pse_chip, uint8_t reg)
{
	union i2c_smbus_data data;

	if (i2c_smbus_access(rtl8238b_priv(pse_chip)->i2c_fd, I2C_SMBUS_READ,
			     reg, I2C_SMBUS_BYTE_DATA, &data))
		return -1;

	return data.byte;
}

static int rtl8238b_wr_word(struct poemgr_pse_chip *pse_chip, uint8_t reg, uint16_t val)
{
	union i2c_smbus_data data;

	data.word = val;

	return i2c_smbus_access(rtl8238b_priv(pse_chip)->i2c_fd, I2C_SMBUS_WRITE,
				reg, I2C_SMBUS_WORD_DATA, &data);
}

static int rtl8238b_rr_word(struct poemgr_pse_chip *pse_chip, uint8_t reg)
{
	union i2c_smbus_data data;

	if (i2c_smbus_access(rtl8238b_priv(pse_chip)->i2c_fd, I2C_SMBUS_READ,
			     reg, I2C_SMBUS_WORD_DATA, &data))
		return -1;

	return data.word;
}

static int rtl8238b_update_bits(struct poemgr_pse_chip *pse_chip, uint8_t reg,
				uint8_t mask, uint8_t val)
{
	int old = rtl8238b_rr(pse_chip, reg);

	if (old < 0)
		return old;

	return rtl8238b_wr(pse_chip, reg, (old & ~mask) | (val & mask));
}

static int sysfs_write(const char *path, const char *val)
{
	ssize_t len = strlen(val);
	int fd, ret = 0;

	fd = open(path, O_WRONLY);
	if (fd < 0) {
		perror(path);
		return -1;
	}

	if (write(fd, val, len) != len) {
		perror(path);
		ret = -1;
	}

	close(fd);

	return ret;
}

int rtl8238b_device_online(struct poemgr_pse_chip *pse_chip)
{
	int id = rtl8238b_rr(pse_chip, RTL8238B_REG_ID);

	if (id < 0)
		return 0;

	return ((id & RTL8238B_REG_ID_MFR_MASK) >> RTL8238B_REG_ID_MFR_SHIFT) == RTL8238B_REG_ID_MFR_REALTEK;
}

/*
 * The GPIO pins are switched to LED function after a successful firmware
 * download. The bit resets on power loss, so it tells whether the firmware
 * is running.
 */
int rtl8238b_firmware_loaded(struct poemgr_pse_chip *pse_chip)
{
	int gpio = rtl8238b_rr(pse_chip, RTL8238B_REG_GPIO);

	if (gpio < 0)
		return gpio;

	return !!(gpio & RTL8238B_REG_GPIO_LED_SEL);
}

int rtl8238b_firmware_load(struct poemgr_pse_chip *pse_chip)
{
	struct rtl8238b_priv *priv = rtl8238b_priv(pse_chip);
	char dev[64], path[96], buf[32];
	int instantiated = 0;
	int ret;

	if (access(RTL8238B_FIRMWARE_PATH, R_OK)) {
		fprintf(stderr, "RTL8238B firmware %s is missing. Install it with "
			"rtl8238b-fw-install <UniFi Switch Flex firmware image>.\n",
			RTL8238B_FIRMWARE_PATH);
		return -1;
	}

	if (access("/sys/bus/i2c/drivers/" RTL8238B_DRIVER_NAME, F_OK)) {
		fprintf(stderr, "RTL8238B firmware loader not available, "
			"install kmod-rtl8238b-pse.\n");
		return -1;
	}

	snprintf(dev, sizeof(dev), "/sys/bus/i2c/devices/%d-%04x", priv->i2c_bus, priv->i2c_addr);

	if (!access(dev, F_OK)) {
		/* Instantiated elsewhere (e.g. device tree), ask it to load */
		snprintf(path, sizeof(path), "%s/load_firmware", dev);
		ret = sysfs_write(path, "0");
	} else {
		/* The firmware is downloaded while the driver probes */
		snprintf(path, sizeof(path), "/sys/bus/i2c/devices/i2c-%d/new_device", priv->i2c_bus);
		snprintf(buf, sizeof(buf), RTL8238B_DRIVER_NAME " 0x%02x", priv->i2c_addr);
		ret = sysfs_write(path, buf);
		instantiated = !ret;
	}

	/* Release the address again, so poemgr can keep using i2c-dev */
	if (instantiated) {
		snprintf(path, sizeof(path), "/sys/bus/i2c/devices/i2c-%d/delete_device", priv->i2c_bus);
		snprintf(buf, sizeof(buf), "0x%02x", priv->i2c_addr);
		sysfs_write(path, buf);
	}

	if (ret || rtl8238b_firmware_loaded(pse_chip) != 1) {
		fprintf(stderr, "RTL8238B firmware download failed, see the kernel log.\n");
		return -1;
	}

	return 0;
}

int rtl8238b_psel_get(struct poemgr_pse_chip *pse_chip)
{
	int psel = rtl8238b_rr(pse_chip, RTL8238B_REG_PSEL);

	if (psel < 0)
		return psel;

	return psel & RTL8238B_REG_PSEL_PIN_MASK;
}

/* Watts */
int rtl8238b_system_power_budget_get(struct poemgr_pse_chip *pse_chip, int bank)
{
	int ret;

	ret = rtl8238b_wr(pse_chip, RTL8238B_REG_PSEL,
			  RTL8238B_REG_PSEL_READ | (bank << RTL8238B_REG_PSEL_BANK_SHIFT));
	if (ret < 0)
		return ret;

	ret = rtl8238b_rr_word(pse_chip, RTL8238B_REG_PWR_BANK);
	if (ret < 0)
		return ret;

	return ret / RTL8238B_PWR_BANK_UNITS_PER_W;
}

int rtl8238b_system_power_budget_set(struct poemgr_pse_chip *pse_chip, int bank, int watts)
{
	int ret;

	ret = rtl8238b_wr_word(pse_chip, RTL8238B_REG_PWR_BANK, watts * RTL8238B_PWR_BANK_UNITS_PER_W);
	if (ret < 0)
		return ret;

	return rtl8238b_wr(pse_chip, RTL8238B_REG_PSEL,
			   RTL8238B_REG_PSEL_WRITE | (bank << RTL8238B_REG_PSEL_BANK_SHIFT));
}

/*
 * Per-port limits as configured by the stock firmware. The cut-off current
 * is 15.625 mA per count with ICUTRNG set, so at 52 V:
 *   19 W: 24 counts = 19.5 W, current limit 425 mA
 *   34 W: 42 counts = 34.1 W, current limit 850 mA, high-power mode
 * The 15 W tier uses the chip's default 15.4 W allocation instead.
 */
int rtl8238b_ports_tier_set(struct poemgr_pse_chip *pse_chip, enum rtl8238b_port_tier tier)
{
	int icut, ilimit, ret;

	switch (tier) {
	case RTL8238B_PORT_TIER_34W:
		icut = 42;
		ilimit = 4;
		break;
	case RTL8238B_PORT_TIER_19W:
		icut = 24;
		ilimit = 2;
		break;
	case RTL8238B_PORT_TIER_15W:
	default:
		ret = rtl8238b_wr(pse_chip, RTL8238B_REG_HPEN, 0);
		if (ret < 0)
			return ret;
		ret = rtl8238b_wr(pse_chip, RTL8238B_REG_AVAIL_PWR(0), 0);
		if (ret < 0)
			return ret;
		return rtl8238b_wr(pse_chip, RTL8238B_REG_AVAIL_PWR(2), 0);
	}

	ret = rtl8238b_wr(pse_chip, RTL8238B_REG_HPEN, RTL8238B_REG_HPEN_ICUT_EN_ALL);
	if (ret < 0)
		return ret;

	for (int port = 0; port < RTL8238B_NUM_PORTS; port++) {
		ret = rtl8238b_wr(pse_chip, RTL8238B_REG_ICUT(port), RTL8238B_REG_ICUT_ICUTRNG | icut);
		if (ret < 0)
			return ret;
		ret = rtl8238b_wr(pse_chip, RTL8238B_REG_ILIMIT(port), ilimit);
		if (ret < 0)
			return ret;
	}

	if (tier != RTL8238B_PORT_TIER_34W)
		return 0;

	return rtl8238b_wr(pse_chip, RTL8238B_REG_HPEN, 0xff);
}

int rtl8238b_port_operation_mode_get(struct poemgr_pse_chip *pse_chip, int port)
{
	int opmd = rtl8238b_rr(pse_chip, RTL8238B_REG_OPMD);

	if (opmd < 0)
		return opmd;

	return (opmd & RTL8238B_REG_OPMD_PORT_MASK(port)) >> RTL8238B_REG_OPMD_PORT_SHIFT(port);
}

int rtl8238b_port_operation_mode_set(struct poemgr_pse_chip *pse_chip, int port, int opmode)
{
	return rtl8238b_update_bits(pse_chip, RTL8238B_REG_OPMD, RTL8238B_REG_OPMD_PORT_MASK(port),
				    opmode << RTL8238B_REG_OPMD_PORT_SHIFT(port));
}

int rtl8238b_port_detection_classification_set(struct poemgr_pse_chip *pse_chip, int port, int enable)
{
	uint8_t mask = RTL8238B_REG_DETENA_DETECTION(port) | RTL8238B_REG_DETENA_CLASSIFICATION(port);

	return rtl8238b_update_bits(pse_chip, RTL8238B_REG_DETENA, mask, enable ? mask : 0);
}

int rtl8238b_port_poe_class_get(struct poemgr_pse_chip *pse_chip, int port)
{
	int statp = rtl8238b_rr(pse_chip, RTL8238B_REG_STATP(port));
	int classification;

	if (statp < 0)
		return statp;

	classification = (statp & RTL8238B_REG_STATP_CLASSIFICATION_MASK) >> RTL8238B_REG_STATP_CLASSIFICATION_SHIFT;

	/*
	 * 1-4 = class 1-4. A class 4 PD on a port allocated 15.4 W reads
	 * "class 4+, Type 1 limited" (0xc). 5 is reserved and read as class 0.
	 */
	switch (classification) {
	case 1:
	case 2:
	case 3:
	case 4:
		return classification;
	case RTL8238B_REG_STATP_CLASSIFICATION_CLASS_4_TYPE_1:
		return 4;
	case RTL8238B_REG_STATP_CLASSIFICATION_RSVD_CLASS_0:
	case RTL8238B_REG_STATP_CLASSIFICATION_CLASS_0:
		return 0;
	default:
		return -1;
	}
}

int rtl8238b_port_power_good_get(struct poemgr_pse_chip *pse_chip, int port)
{
	int statpwr = rtl8238b_rr(pse_chip, RTL8238B_REG_STATPWR);

	if (statpwr < 0)
		return statpwr;

	return !!(statpwr & RTL8238B_REG_STATPWR_PWR_GOOD(port));
}

/* mV, 1.953 mV per count */
static int rtl8238b_vmain_get(struct poemgr_pse_chip *pse_chip)
{
	int raw = rtl8238b_rr_word(pse_chip, RTL8238B_REG_VMAIN);

	if (raw < 0)
		return raw;

	return raw * 125 / 64;
}

/* mV, 1.953 mV per count */
int rtl8238b_port_voltage_get(struct poemgr_pse_chip *pse_chip, int port)
{
	int raw = rtl8238b_rr_word(pse_chip, RTL8238B_REG_PORT_VOLTAGE(port));

	if (raw < 0)
		return raw;

	return raw * 125 / 64;
}

/* mA, 30.5 uA per count */
int rtl8238b_port_current_get(struct poemgr_pse_chip *pse_chip, int port)
{
	int raw = rtl8238b_rr_word(pse_chip, RTL8238B_REG_PORT_CURRENT(port));

	if (raw < 0)
		return raw;

	return raw * 125 / 4096;
}

/* mW */
int rtl8238b_port_power_get(struct poemgr_pse_chip *pse_chip, int port)
{
	int voltage = rtl8238b_port_voltage_get(pse_chip, port);
	int current = rtl8238b_port_current_get(pse_chip, port);

	if (voltage < 0 || current < 0)
		return -1;

	return voltage * current / 1000;
}

/* mW */
int rtl8238b_port_power_limit_get(struct poemgr_pse_chip *pse_chip, int port)
{
	int hpen, icut, avail, vmain, current;

	hpen = rtl8238b_rr(pse_chip, RTL8238B_REG_HPEN);
	if (hpen < 0)
		return hpen;

	if (!(hpen & RTL8238B_REG_HPEN_ICUT_EN(port))) {
		avail = rtl8238b_rr(pse_chip, RTL8238B_REG_AVAIL_PWR(port));
		if (avail < 0)
			return avail;

		avail = (avail >> RTL8238B_REG_AVAIL_PWR_SHIFT(port)) & 0xf;

		return avail == RTL8238B_REG_AVAIL_PWR_30W ? 30000 : 15400;
	}

	icut = rtl8238b_rr(pse_chip, RTL8238B_REG_ICUT(port));
	vmain = rtl8238b_vmain_get(pse_chip);
	if (icut < 0 || vmain < 0)
		return -1;

	/* 15.625 mA per count with ICUTRNG set, 31.25 mA otherwise */
	current = ((icut & RTL8238B_REG_ICUT_COUNT_MASK) * 15625 + 500) / 1000;
	if (!(icut & RTL8238B_REG_ICUT_ICUTRNG))
		current *= 2;

	return (current * vmain + 500) / 1000;
}

int rtl8238b_port_faults_get(struct poemgr_pse_chip *pse_chip, int port)
{
	int statp = rtl8238b_rr(pse_chip, RTL8238B_REG_STATP(port));
	int faults = 0;

	if (statp < 0)
		return -1;

	switch (statp & RTL8238B_REG_STATP_DETECTION_MASK) {
	case RTL8238B_REG_STATP_DETECTION_SHORT_CIRCUIT:
		faults |= POEMGR_FAULT_TYPE_SHORT_CIRCUIT;
		break;
	case RTL8238B_REG_STATP_DETECTION_CPD_TOO_HIGH:
		faults |= POEMGR_FAULT_TYPE_CAPACITY_TOO_HIGH;
		break;
	case RTL8238B_REG_STATP_DETECTION_RSIG_TOO_LOW:
		faults |= POEMGR_FAULT_TYPE_RESISTANCE_TOO_LOW;
		break;
	case RTL8238B_REG_STATP_DETECTION_RSIG_TOO_HIGH:
		faults |= POEMGR_FAULT_TYPE_RESISTANCE_TOO_HIGH;
		break;
	case RTL8238B_REG_STATP_DETECTION_OPEN_CIRCUIT:
		faults |= POEMGR_FAULT_TYPE_OPEN_CIRCUIT;
		break;
	default:
		break;
	}

	switch ((statp & RTL8238B_REG_STATP_CLASSIFICATION_MASK) >> RTL8238B_REG_STATP_CLASSIFICATION_SHIFT) {
	case RTL8238B_REG_STATP_CLASSIFICATION_OVER_CURRENT:
		faults |= POEMGR_FAULT_TYPE_OVER_CURRENT;
		break;
	case RTL8238B_REG_STATP_CLASSIFICATION_MISMATCH:
		faults |= POEMGR_FAULT_TYPE_CLASSIFICATION_ERROR;
		break;
	default:
		break;
	}

	return faults;
}

int rtl8238b_export_metric(struct poemgr_pse_chip *pse_chip, struct poemgr_metric *output, int metric)
{
	int val;

	switch (metric) {
	case 0:
		val = rtl8238b_rr(pse_chip, RTL8238B_REG_FIRMWARE);
		if (val < 0)
			return -1;

		output->type = POEMGR_METRIC_STRING;
		output->name = "firmware";
		snprintf(output->val_char, sizeof(output->val_char), "0x%02x", val);
		break;
	case 1:
		val = rtl8238b_vmain_get(pse_chip);
		if (val < 0)
			return -1;

		output->type = POEMGR_METRIC_INT32;
		output->name = "supply_voltage";
		output->val_int32 = val;
		break;
	default:
		return -1;
	}

	return 0;
}

int rtl8238b_export_port_metric(struct poemgr_pse_chip *pse_chip, int port, struct poemgr_metric *output, int metric)
{
	int val;

	switch (metric) {
	case 0:
		val = rtl8238b_port_voltage_get(pse_chip, port);
		output->name = "voltage";
		break;
	case 1:
		val = rtl8238b_port_current_get(pse_chip, port);
		output->name = "current";
		break;
	default:
		output->type = POEMGR_METRIC_END;
		return 0;
	}

	if (val < 0)
		return -1;

	output->type = POEMGR_METRIC_INT32;
	output->val_int32 = val;

	return 0;
}

int rtl8238b_init(struct poemgr_pse_chip *pse_chip, int i2c_bus, int i2c_addr, uint32_t port_mask)
{
	struct rtl8238b_priv *priv;
	char i2cpath[30];
	int fd;

	priv = malloc(sizeof(*priv));
	if (!priv)
		return 1;

	priv->i2c_bus = i2c_bus;
	priv->i2c_addr = i2c_addr;

	snprintf(i2cpath, sizeof(i2cpath), "/dev/i2c-%d", i2c_bus);

	fd = open(i2cpath, O_RDWR);
	if (fd == -1) {
		perror(i2cpath);
		goto err_free_priv;
	}

	if (ioctl(fd, I2C_SLAVE, priv->i2c_addr) < 0) {
		perror("i2c_set_address");
		goto err_close_fd;
	}

	priv->i2c_fd = fd;

	pse_chip->priv = (void *) priv;
	pse_chip->portmask = port_mask;
	pse_chip->model = "RTL8238B";
	pse_chip->num_metrics = 2;
	pse_chip->export_metric = &rtl8238b_export_metric;

	return 0;

err_close_fd:
	close(fd);
err_free_priv:
	free(priv);

	return 1;
}

int rtl8238b_end(struct poemgr_pse_chip *pse_chip)
{
	struct rtl8238b_priv *priv = rtl8238b_priv(pse_chip);
	int ret = !!close(priv->i2c_fd);

	free(priv);
	return ret;
}
