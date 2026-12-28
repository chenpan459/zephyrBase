/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shell commands to probe the I2C buses and access device registers:
 *
 *   i2c scan  <bus>
 *   i2c read  <bus> <addr> <reg> [len]
 *   i2c write <bus> <addr> <reg> <byte> [byte ...]
 *
 * <bus> is ipmi0 (I2C0), ipmi1 (I2C1) or psu (I2C2).
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/shell/shell.h>

/* Zephyr's own I2C shell registers the same root command. */
BUILD_ASSERT(!IS_ENABLED(CONFIG_I2C_SHELL),
	     "CONFIG_I2C_SHELL conflicts with the \"i2c\" command in app/src/i2c.c");

/* 0x00-0x07 and 0x78-0x7f are reserved by the I2C specification. */
#define I2C_FIRST_ADDR 0x08
#define I2C_LAST_ADDR  0x77

#define I2C_MAX_READ_LEN  32
#define I2C_MAX_WRITE_LEN 16

struct i2c_bus {
	const char *name;
	const struct device *dev;
};

static const struct i2c_bus i2c_buses[] = {
	{ "ipmi0", DEVICE_DT_GET(DT_ALIAS(ipmi_i2c0)) },
	{ "ipmi1", DEVICE_DT_GET(DT_ALIAS(ipmi_i2c1)) },
	{ "psu", DEVICE_DT_GET(DT_ALIAS(psu_i2c)) },
};

static const struct device *i2c_bus_get(const struct shell *sh, const char *name)
{
	for (size_t i = 0; i < ARRAY_SIZE(i2c_buses); i++) {
		if (strcmp(name, i2c_buses[i].name) != 0) {
			continue;
		}

		if (!device_is_ready(i2c_buses[i].dev)) {
			shell_error(sh, "bus %s is not ready", name);
			return NULL;
		}

		return i2c_buses[i].dev;
	}

	shell_error(sh, "unknown bus %s, use ipmi0, ipmi1 or psu", name);
	return NULL;
}

static int i2c_arg_get(const struct shell *sh, const char *what, const char *str,
		       unsigned long min, unsigned long max, unsigned long *val)
{
	int err = 0;
	unsigned long v = shell_strtoul(str, 0, &err);

	if (err != 0 || v < min || v > max) {
		shell_error(sh, "invalid %s %s, expected 0x%lx to 0x%lx", what, str, min, max);
		return -EINVAL;
	}

	*val = v;
	return 0;
}

/*
 * The GD32 driver rejects zero-length messages, so an address-only probe is
 * not possible. Read one byte instead: an absent device NACKs its address.
 */
static int i2c_probe(const struct device *dev, uint16_t addr)
{
	uint8_t dummy;

	return i2c_read(dev, &dummy, sizeof(dummy), addr);
}

static int cmd_i2c_scan(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = i2c_bus_get(sh, argv[1]);
	unsigned int found = 0;

	ARG_UNUSED(argc);

	if (dev == NULL) {
		return -ENODEV;
	}

	shell_print(sh, "     0  1  2  3  4  5  6  7  8  9  a  b  c  d  e  f");

	for (uint16_t row = 0; row <= I2C_LAST_ADDR; row += 16) {
		shell_fprintf_normal(sh, "%02x: ", row);

		for (uint16_t addr = row; addr < row + 16; addr++) {
			int err;

			if (addr < I2C_FIRST_ADDR || addr > I2C_LAST_ADDR) {
				shell_fprintf_normal(sh, "   ");
				continue;
			}

			err = i2c_probe(dev, addr);
			if (err == -EBUSY) {
				shell_print(sh, "");
				shell_error(sh, "bus %s is busy, SCL or SDA may be held low",
					    argv[1]);
				return err;
			}

			if (err == 0) {
				shell_fprintf_normal(sh, "%02x ", addr);
				found++;
			} else {
				shell_fprintf_normal(sh, "-- ");
			}
		}

		shell_print(sh, "");
	}

	shell_print(sh, "%u device(s) found on %s", found, argv[1]);
	return 0;
}

static int cmd_i2c_read(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = i2c_bus_get(sh, argv[1]);
	uint8_t buf[I2C_MAX_READ_LEN];
	unsigned long addr, reg, len = 1;
	uint8_t reg_addr;
	int err;

	if (dev == NULL) {
		return -ENODEV;
	}

	if (i2c_arg_get(sh, "address", argv[2], I2C_FIRST_ADDR, I2C_LAST_ADDR, &addr) < 0 ||
	    i2c_arg_get(sh, "register", argv[3], 0, UINT8_MAX, &reg) < 0) {
		return -EINVAL;
	}

	if (argc > 4 && i2c_arg_get(sh, "length", argv[4], 1, sizeof(buf), &len) < 0) {
		return -EINVAL;
	}

	reg_addr = (uint8_t)reg;
	err = i2c_write_read(dev, (uint16_t)addr, &reg_addr, sizeof(reg_addr), buf, len);
	if (err < 0) {
		shell_error(sh, "read %s 0x%02lx reg 0x%02lx failed: %d", argv[1], addr, reg, err);
		return err;
	}

	shell_hexdump(sh, buf, len);
	return 0;
}

static int cmd_i2c_write(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = i2c_bus_get(sh, argv[1]);
	/* Register address followed by the data bytes, sent as one message. */
	uint8_t buf[1 + I2C_MAX_WRITE_LEN];
	size_t len = argc - 4;
	unsigned long addr, val;
	int err;

	if (dev == NULL) {
		return -ENODEV;
	}

	if (i2c_arg_get(sh, "address", argv[2], I2C_FIRST_ADDR, I2C_LAST_ADDR, &addr) < 0 ||
	    i2c_arg_get(sh, "register", argv[3], 0, UINT8_MAX, &val) < 0) {
		return -EINVAL;
	}

	buf[0] = (uint8_t)val;

	for (size_t i = 0; i < len; i++) {
		if (i2c_arg_get(sh, "data byte", argv[4 + i], 0, UINT8_MAX, &val) < 0) {
			return -EINVAL;
		}

		buf[1 + i] = (uint8_t)val;
	}

	err = i2c_write(dev, buf, 1 + len, (uint16_t)addr);
	if (err < 0) {
		shell_error(sh, "write %s 0x%02lx reg 0x%02x failed: %d", argv[1], addr, buf[0],
			    err);
		return err;
	}

	shell_print(sh, "wrote %u byte(s) to %s 0x%02lx reg 0x%02x", (unsigned int)len, argv[1],
		    addr, buf[0]);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(i2c_cmds,
	SHELL_CMD_ARG(scan, NULL,
		      "Probe every address on a bus.\n"
		      "Usage: i2c scan <ipmi0|ipmi1|psu>",
		      cmd_i2c_scan, 2, 0),
	SHELL_CMD_ARG(read, NULL,
		      "Read bytes starting at a register, 1 byte by default.\n"
		      "Usage: i2c read <ipmi0|ipmi1|psu> <addr> <reg> [len]",
		      cmd_i2c_read, 4, 1),
	SHELL_CMD_ARG(write, NULL,
		      "Write bytes starting at a register.\n"
		      "Usage: i2c write <ipmi0|ipmi1|psu> <addr> <reg> <byte> [byte ...]",
		      cmd_i2c_write, 5, I2C_MAX_WRITE_LEN - 1),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(i2c, &i2c_cmds, "I2C bus probe and register access", NULL);
