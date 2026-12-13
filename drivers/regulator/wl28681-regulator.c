// SPDX-License-Identifier: GPL-2.0-only
/*
 * Willsemi WL28681 7-channel camera LDO PMIC regulator driver
 *
 * Dual-PMIC configurations wire two WL28681 chips on the same I2C bus that
 * both power up at 7-bit address 0x35. The secondary device (0x61 in DT) waits
 * for 0x35 to probe, holds the 0x35 device in reset, pulses its own reset,
 * writes register 0x12 = 0x02 to remap itself to 0x61, and releases 0x35.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>

#define WL28681_NUM_LDOS		7
#define WL28681_PRIMARY_ADDR		0x35
#define WL28681_SECONDARY_ADDR		0x61

#define WL28681_REG_CHIP_ID		0x00
#define WL28681_REG_LDO_EN		0x03
#define WL28681_REG_LDO1_VOUT		0x04
#define WL28681_REG_I2C_ADDR		0x12
#define WL28681_REG_ADDR_ALT		0x02
#define WL28681_REG_INT1		0x1c
#define WL28681_REG_INT2		0x1d
#define WL28681_REG_INT3		0x1e
#define WL28681_REG_MAX			0x1e

struct wl28681 {
	struct device *dev;
	struct i2c_client *client;
	struct regmap *regmap;
	struct gpio_desc *reset_gpio;
	struct regulator_desc descs[WL28681_NUM_LDOS];
};

static DEFINE_MUTEX(wl28681_init_lock);
static struct wl28681 *default_wl28681;

static const struct regmap_config wl28681_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = WL28681_REG_MAX,
	.cache_type = REGCACHE_NONE,
};

static int wl28681_ldo_set_voltage_sel(struct regulator_dev *rdev,
				       unsigned int selector)
{
	int ret;

	mutex_lock(&wl28681_init_lock);
	ret = regulator_set_voltage_sel_regmap(rdev, selector);
	mutex_unlock(&wl28681_init_lock);

	return ret;
}

static int wl28681_ldo_get_voltage_sel(struct regulator_dev *rdev)
{
	int ret;

	mutex_lock(&wl28681_init_lock);
	ret = regulator_get_voltage_sel_regmap(rdev);
	mutex_unlock(&wl28681_init_lock);

	return ret;
}

static int wl28681_ldo_enable(struct regulator_dev *rdev)
{
	int ret;

	mutex_lock(&wl28681_init_lock);
	ret = regulator_enable_regmap(rdev);
	mutex_unlock(&wl28681_init_lock);

	return ret;
}

static int wl28681_ldo_disable(struct regulator_dev *rdev)
{
	int ret;

	mutex_lock(&wl28681_init_lock);
	ret = regulator_disable_regmap(rdev);
	mutex_unlock(&wl28681_init_lock);

	return ret;
}

static int wl28681_ldo_is_enabled(struct regulator_dev *rdev)
{
	int ret;

	mutex_lock(&wl28681_init_lock);
	ret = regulator_is_enabled_regmap(rdev);
	mutex_unlock(&wl28681_init_lock);

	return ret;
}

static const struct regulator_ops wl28681_ldo_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.set_voltage_sel = wl28681_ldo_set_voltage_sel,
	.get_voltage_sel = wl28681_ldo_get_voltage_sel,
	.enable = wl28681_ldo_enable,
	.disable = wl28681_ldo_disable,
	.is_enabled = wl28681_ldo_is_enabled,
};

static void wl28681_pulse_reset(struct gpio_desc *gpio)
{
	gpiod_set_value_cansleep(gpio, 0);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(gpio, 1);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(gpio, 0);
	usleep_range(10000, 11000);
}

static int wl28681_enable_vin_supplies(struct device *dev)
{
	static const char *const supply_names[] = {
		"vin12", "vin34", "vin5", "vin6", "vin7",
	};
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(supply_names); i++) {
		ret = devm_regulator_get_enable_optional(dev, supply_names[i]);
		if (ret && ret != -ENODEV)
			return ret;
	}

	return 0;
}

static int wl28681_remap_secondary(struct wl28681 *wl)
{
	unsigned int save_vout[WL28681_NUM_LDOS] = {};
	unsigned int save_en = 0;
	bool saved = true;
	u16 orig_addr = wl->client->addr;
	int i, ret;

	if (!default_wl28681)
		return -EPROBE_DEFER;

	if (regmap_read(default_wl28681->regmap, WL28681_REG_LDO_EN, &save_en))
		saved = false;
	for (i = 0; saved && i < WL28681_NUM_LDOS; i++) {
		if (regmap_read(default_wl28681->regmap,
				WL28681_REG_LDO1_VOUT + i, &save_vout[i]))
			saved = false;
	}

	/* Hold primary PMIC in reset while secondary powers up at 0x35 */
	gpiod_set_value_cansleep(default_wl28681->reset_gpio, 1);
	wl28681_pulse_reset(wl->reset_gpio);

	wl->client->addr = WL28681_PRIMARY_ADDR;
	ret = regmap_write(wl->regmap, WL28681_REG_I2C_ADDR, WL28681_REG_ADDR_ALT);
	wl->client->addr = orig_addr;

	gpiod_set_value_cansleep(default_wl28681->reset_gpio, 0);
	usleep_range(10000, 11000);

	if (saved) {
		for (i = 0; i < WL28681_NUM_LDOS; i++)
			regmap_write(default_wl28681->regmap,
				     WL28681_REG_LDO1_VOUT + i, save_vout[i]);
		regmap_write(default_wl28681->regmap, WL28681_REG_LDO_EN, save_en);
		regmap_write(default_wl28681->regmap, WL28681_REG_INT1, 0x00);
		regmap_write(default_wl28681->regmap, WL28681_REG_INT2, 0x00);
		regmap_write(default_wl28681->regmap, WL28681_REG_INT3, 0x00);
	}

	if (ret)
		dev_err(wl->dev, "failed to remap secondary wl28681 to 0x%02x: %d\n",
			orig_addr, ret);

	return ret;
}

static int wl28681_register_regulators(struct wl28681 *wl)
{
	struct regulator_config cfg = {
		.dev = wl->dev,
		.regmap = wl->regmap,
		.driver_data = wl,
	};
	const char *suffix = (wl->client->addr == WL28681_SECONDARY_ADDR) ? "_j" : "";
	int i;

	for (i = 0; i < WL28681_NUM_LDOS; i++) {
		struct regulator_desc *desc = &wl->descs[i];
		struct regulator_dev *rdev;
		char *name;

		name = devm_kasprintf(wl->dev, GFP_KERNEL, "WL_LDO%d%s", i + 1, suffix);
		if (!name)
			return -ENOMEM;

		desc->name = name;
		desc->of_match = name;
		desc->regulators_node = "regulators";
		desc->id = i;
		desc->ops = &wl28681_ldo_ops;
		desc->type = REGULATOR_VOLTAGE;
		desc->owner = THIS_MODULE;
		desc->vsel_reg = WL28681_REG_LDO1_VOUT + i;
		desc->vsel_mask = 0xff;
		desc->enable_reg = WL28681_REG_LDO_EN;
		desc->enable_mask = BIT(i);
		desc->uV_step = 8000;

		if (i < 2) {
			desc->min_uV = 496000;
			desc->linear_min_sel = 61;
			desc->n_voltages = 255;
		} else {
			desc->min_uV = 1372000;
			desc->linear_min_sel = 1;
			desc->n_voltages = 256;
		}

		rdev = devm_regulator_register(wl->dev, desc, &cfg);
		if (IS_ERR(rdev)) {
			dev_err(wl->dev, "failed to register %s: %ld\n",
				desc->name, PTR_ERR(rdev));
			return PTR_ERR(rdev);
		}
	}

	return 0;
}

static int wl28681_i2c_probe(struct i2c_client *client)
{
	struct wl28681 *wl;
	unsigned int val[WL28681_NUM_LDOS] = {};
	unsigned int chip_id = 0, en = 0;
	int i, ret;

	wl = devm_kzalloc(&client->dev, sizeof(*wl), GFP_KERNEL);
	if (!wl)
		return -ENOMEM;

	wl->dev = &client->dev;
	wl->client = client;
	i2c_set_clientdata(client, wl);

	ret = wl28681_enable_vin_supplies(wl->dev);
	if (ret)
		return ret;

	wl->regmap = devm_regmap_init_i2c(client, &wl28681_regmap_config);
	if (IS_ERR(wl->regmap))
		return PTR_ERR(wl->regmap);

	wl->reset_gpio = devm_gpiod_get(wl->dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(wl->reset_gpio))
		return dev_err_probe(wl->dev, PTR_ERR(wl->reset_gpio),
				     "failed to get reset gpio\n");

	mutex_lock(&wl28681_init_lock);
	if (client->addr == WL28681_PRIMARY_ADDR) {
		wl28681_pulse_reset(wl->reset_gpio);
		ret = regmap_read(wl->regmap, WL28681_REG_CHIP_ID, &chip_id);
		if (!ret)
			default_wl28681 = wl;
	} else {
		ret = wl28681_remap_secondary(wl);
		if (!ret)
			ret = regmap_read(wl->regmap, WL28681_REG_CHIP_ID, &chip_id);
	}
	mutex_unlock(&wl28681_init_lock);
	if (ret)
		return ret;

	regmap_read(wl->regmap, WL28681_REG_LDO_EN, &en);
	for (i = 0; i < WL28681_NUM_LDOS; i++)
		regmap_read(wl->regmap, WL28681_REG_LDO1_VOUT + i, &val[i]);

	dev_info(wl->dev,
		 "wl28681@%02x id=0x%02x en=0x%02x vout=[%02x %02x %02x %02x %02x %02x %02x]\n",
		 client->addr, chip_id, en,
		 val[0], val[1], val[2], val[3], val[4], val[5], val[6]);

	regmap_write(wl->regmap, WL28681_REG_INT1, 0x00);
	regmap_write(wl->regmap, WL28681_REG_INT2, 0x00);
	regmap_write(wl->regmap, WL28681_REG_INT3, 0x00);

	return wl28681_register_regulators(wl);
}

static void wl28681_i2c_remove(struct i2c_client *client)
{
	struct wl28681 *wl = i2c_get_clientdata(client);

	mutex_lock(&wl28681_init_lock);
	if (default_wl28681 == wl)
		default_wl28681 = NULL;
	mutex_unlock(&wl28681_init_lock);

	gpiod_set_value_cansleep(wl->reset_gpio, 1);
}

static const struct of_device_id wl28681_of_match[] = {
	{ .compatible = "willsemi,wl28681" },
	{ }
};
MODULE_DEVICE_TABLE(of, wl28681_of_match);

static const struct i2c_device_id wl28681_i2c_id[] = {
	{ "wl28681" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, wl28681_i2c_id);

static struct i2c_driver wl28681_i2c_driver = {
	.driver = {
		.name = "wl28681",
		.of_match_table = wl28681_of_match,
	},
	.probe = wl28681_i2c_probe,
	.remove = wl28681_i2c_remove,
	.id_table = wl28681_i2c_id,
};
module_i2c_driver(wl28681_i2c_driver);

MODULE_DESCRIPTION("Willsemi WL28681 7-LDO camera PMIC regulator driver");
MODULE_LICENSE("GPL");
