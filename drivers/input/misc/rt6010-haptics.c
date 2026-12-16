// SPDX-License-Identifier: GPL-2.0-only
/*
 * AAC RichTap / ICSense RT6010 LRA Haptic Driver
 *
 * Based on the ICSense RT6010 register programming sequence from the GPLv2
 * vendor driver (NothingOSS/android_kernel_msm-6.1_nothing_sm7635) adapted
 * for upstream regmap and input force-feedback (FF_RUMBLE).
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/fixp-arith.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#define RT6010_REG_DEV_ID		0x00
#define RT6010_REG_REV_ID		0x01
#define RT6010_REG_SOFT_RESET		0x02
#define RT6010_REG_INT_STATUS		0x05
#define RT6010_REG_RAM_CFG		0x07
#define RT6010_REG_RAM_ADDR_L		0x08
#define RT6010_REG_RAM_ADDR_H		0x09
#define RT6010_REG_RAM_DATA		0x0a
#define RT6010_REG_FIFO_AE_L		0x0c
#define RT6010_REG_FIFO_AE_H		0x0d
#define RT6010_REG_FIFO_AF_L		0x0e
#define RT6010_REG_FIFO_AF_H		0x0f
#define RT6010_REG_PLAY_MODE		0x11
#define RT6010_REG_PLAY_CTRL		0x12
#define RT6010_REG_WAVE_BASE_ADDR_L	0x1c
#define RT6010_REG_WAVE_BASE_ADDR_H	0x1d
#define RT6010_REG_LIST_BASE_ADDR_L	0x1e
#define RT6010_REG_LIST_BASE_ADDR_H	0x1f
#define RT6010_REG_GAIN_CFG		0x20
#define RT6010_REG_SYS_CFG		0x23
#define RT6010_REG_PROTECTION_STATUS1	0x26
#define RT6010_REG_PROTECTION_STATUS2	0x27
#define RT6010_REG_ANA_2A		0x2a
#define RT6010_REG_LRA_F0_CFG1		0x2d
#define RT6010_REG_LRA_F0_CFG2		0x2e
#define RT6010_REG_BEMF_CFG1		0x50
#define RT6010_REG_BEMF_CFG2		0x51
#define RT6010_REG_BOOST_CFG1		0x55
#define RT6010_REG_BOOST_CFG2		0x56
#define RT6010_REG_BOOST_CFG3		0x57
#define RT6010_REG_BOOST_CFG4		0x58
#define RT6010_REG_BOOST_CFG5		0x59
#define RT6010_REG_PA_CFG1		0x5a
#define RT6010_REG_PA_CFG2		0x5b
#define RT6010_REG_PMU_CFG2		0x5d
#define RT6010_REG_PMU_CFG3		0x5e
#define RT6010_REG_PMU_CFG4		0x5f
#define RT6010_REG_OSC_CFG1		0x60
#define RT6010_REG_EFS_RD_DATA		0x67
#define RT6010_REG_EFS_ADDR_INDEX	0x68
#define RT6010_REG_EFS_MODE_CTRL	0x69
#define RT6010_REG_MAX			0xff

#define RT6010_CHIP_ID			0x6b
#define RT6010_BIT_INTS_PLAYDONE	BIT(3)
#define RT6010_BIT_INTS_FIFO_AE		BIT(2)
#define RT6010_BIT_INTS_FIFO_AF		BIT(1)
#define RT6010_BIT_INTS_PROTECTION	BIT(0)
#define RT6010_BIT_EFS_READ		BIT(1)

#define RT6010_PLAY_MODE_RAM		0x01
#define RT6010_PLAY_CTRL_STOP		0x00
#define RT6010_PLAY_CTRL_GO		0x01

#define RT6010_LIST_BASE_ADDR		0x0400
#define RT6010_WAVE_BASE_ADDR		0x0420
#define RT6010_FIFO_AE_ADDR		0x0200
#define RT6010_FIFO_AF_ADDR		0x0300
#define RT6010_RAM_SIZE			0x0600
#define RT6010_SRAM_CHUNK_SIZE		32

#define RT6010_DEFAULT_F0_DECIHZ	1700
#define RT6010_F0_TOLERANCE_DECIHZ	150
#define RT6010_F0_CLOCK_DECIHZ		1920000
#define RT6010_WAVE_SAMPLE_RATE_HZ	6000
#define RT6010_SYNTH_CYCLES		8

#define RT6010_DEFAULT_BOOST_UV		8500000
#define RT6010_MAX_GAIN_HW		0x80
#define RT6010_FIRMWARE_NAME		"haptic_config.bin"

static unsigned int max_gain = 0x40;
module_param(max_gain, uint, 0644);
MODULE_PARM_DESC(max_gain, "Maximum playback gain ceiling (1-128, default 64)");

struct rt6010_haptics {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *reset_gpio;
	struct input_dev *input;
	struct work_struct play_work;
	struct mutex lock;
	u32 f0_decihz;
	u32 boost_reg;
	u32 gain_ceiling;
	u16 magnitude;
	bool initialized;
};

static u32 rt6010_boost_uv_to_reg(u32 microvolt)
{
	u32 mv = clamp(microvolt / 1000, 6000U, 11000U);

	if (mv >= 10500)
		return 15; /* 11.0 V */
	if (mv >= 9625)
		return 14; /* 10.0 V */

	return clamp((mv - 6000) / 250, 0U, 13U);
}

static void rt6010_hw_reset(struct rt6010_haptics *rt)
{
	if (!rt->reset_gpio)
		return;

	gpiod_set_value_cansleep(rt->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(rt->reset_gpio, 0);
	usleep_range(1000, 2000);
}

static int rt6010_write_sram(struct rt6010_haptics *rt, u16 base_addr,
			     const u8 *data, size_t len)
{
	size_t offset = 0;
	int ret;

	if (base_addr + len > RT6010_RAM_SIZE)
		return -EINVAL;

	while (offset < len) {
		size_t chunk = min_t(size_t, len - offset, RT6010_SRAM_CHUNK_SIZE);
		u16 addr = base_addr + offset;

		ret = regmap_write(rt->regmap, RT6010_REG_RAM_ADDR_H, addr >> 8);
		if (ret)
			return ret;

		ret = regmap_write(rt->regmap, RT6010_REG_RAM_ADDR_L, addr & 0xff);
		if (ret)
			return ret;

		ret = regmap_raw_write(rt->regmap, RT6010_REG_RAM_DATA,
				       data + offset, chunk);
		if (ret)
			return ret;

		offset += chunk;
	}

	return 0;
}

static int rt6010_efuse_read_byte(struct rt6010_haptics *rt, u8 index, u8 *out)
{
	unsigned int val;
	int i, ret;

	ret = regmap_write(rt->regmap, RT6010_REG_EFS_ADDR_INDEX, index);
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_EFS_MODE_CTRL, RT6010_BIT_EFS_READ);
	if (ret)
		return ret;

	for (i = 0; i < 10; i++) {
		usleep_range(10, 20);
		ret = regmap_read(rt->regmap, RT6010_REG_EFS_MODE_CTRL, &val);
		if (ret)
			return ret;

		if (!(val & RT6010_BIT_EFS_READ)) {
			ret = regmap_read(rt->regmap, RT6010_REG_EFS_RD_DATA, &val);
			if (ret)
				return ret;
			*out = val & 0xff;
			return 0;
		}
	}

	return -ETIMEDOUT;
}

static int rt6010_clear_protection(struct rt6010_haptics *rt)
{
	unsigned int val;
	int ret;

	ret = regmap_read(rt->regmap, RT6010_REG_PROTECTION_STATUS1, &val);
	if (ret)
		return ret;
	if (val)
		dev_warn_ratelimited(rt->dev, "protection status1: 0x%02x\n", val);

	ret = regmap_read(rt->regmap, RT6010_REG_PROTECTION_STATUS2, &val);
	if (ret)
		return ret;
	if (val)
		dev_warn_ratelimited(rt->dev, "protection status2: 0x%02x\n", val);

	ret = regmap_read(rt->regmap, RT6010_REG_BEMF_CFG2, &val);
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_BEMF_CFG2, val | BIT(1));
	if (ret)
		return ret;

	return regmap_write(rt->regmap, RT6010_REG_BEMF_CFG2, val & ~BIT(1));
}

static int rt6010_apply_trim(struct rt6010_haptics *rt)
{
	unsigned int val;
	u32 efs = 0;
	u8 byte;
	int i, ret;

	ret = regmap_write(rt->regmap, RT6010_REG_SOFT_RESET, 0x01);
	if (ret)
		return ret;

	usleep_range(1000, 2000);

	for (i = 0; i < 4; i++) {
		ret = rt6010_efuse_read_byte(rt, i, &byte);
		if (ret)
			return ret;
		efs |= (u32)byte << (8 * i);
	}

	dev_dbg(rt->dev, "efuse trim: 0x%08x (ver=%u)\n", efs, efs >> 30);

	ret = regmap_read(rt->regmap, RT6010_REG_PMU_CFG3, &val);
	if (ret)
		return ret;

	val = (val & 0x4f) | (((efs >> 9) & 1) << 7) | (((efs >> 8) & 1) << 4);
	ret = regmap_write(rt->regmap, RT6010_REG_PMU_CFG3, val);
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_PMU_CFG4,
			   ((efs & 0x0f) << 4) | ((efs & 0xf0) >> 4));
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_OSC_CFG1,
			   ((efs >> 10) & 0xff) ^ 0x80);
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_BOOST_CFG1, 0x01);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_BOOST_CFG2, 0x05);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_BOOST_CFG3, 0x0a);
	if (ret)
		return ret;

	if ((efs >> 30) == 0x01) {
		ret = regmap_write(rt->regmap, RT6010_REG_ANA_2A, 0x0f);
		if (ret)
			return ret;
		ret = regmap_write(rt->regmap, RT6010_REG_BEMF_CFG1, 0x00);
		if (ret)
			return ret;
		ret = regmap_write(rt->regmap, RT6010_REG_BOOST_CFG4, 0x50);
	} else {
		ret = regmap_write(rt->regmap, RT6010_REG_ANA_2A, 0x0b);
		if (ret)
			return ret;
		ret = regmap_write(rt->regmap, RT6010_REG_BEMF_CFG1, 0x06);
		if (ret)
			return ret;
		ret = regmap_write(rt->regmap, RT6010_REG_BOOST_CFG4, 0x58);
	}
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_BOOST_CFG5, 0x1c);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_PA_CFG1, 0x2c);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_PA_CFG2, 0x03);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_PMU_CFG2, 0x1c);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_BEMF_CFG2, 0x03);
	if (ret)
		return ret;

	return regmap_write(rt->regmap, RT6010_REG_BEMF_CFG2, 0x01);
}

static int rt6010_upload_synth_waveform(struct rt6010_haptics *rt)
{
	u8 buf[RT6010_RAM_SIZE - RT6010_WAVE_BASE_ADDR];
	const u32 twopi = RT6010_WAVE_SAMPLE_RATE_HZ * 10;
	u16 start_addr = RT6010_WAVE_BASE_ADDR + 4;
	size_t max_samples = sizeof(buf) - 4;
	size_t samples, i;

	samples = DIV_ROUND_CLOSEST(RT6010_SYNTH_CYCLES * twopi, rt->f0_decihz);
	samples = clamp(samples, 32UL, max_samples);

	/* Single-entry RT6010 waveform table: 4-byte descriptor + 8-bit PCM */
	buf[0] = start_addr >> 8;
	buf[1] = start_addr & 0xff;
	buf[2] = samples >> 8;
	buf[3] = samples & 0xff;

	for (i = 0; i < samples; i++) {
		u32 angle = ((u32)i * rt->f0_decihz) % twopi;
		s32 sin_val = fixp_sin32_rad(angle, twopi);

		buf[4 + i] = (u8)(s8)(((s64)sin_val * 126) >> 31);
	}

	return rt6010_write_sram(rt, RT6010_WAVE_BASE_ADDR, buf, 4 + samples);
}

static int rt6010_load_waveforms(struct rt6010_haptics *rt)
{
	const struct firmware *fw;
	size_t max_wave_bytes = RT6010_RAM_SIZE - RT6010_WAVE_BASE_ADDR;
	int ret;

	ret = firmware_request_nowarn(&fw, RT6010_FIRMWARE_NAME, rt->dev);
	if (!ret) {
		if (fw->size > 4 && fw->size <= max_wave_bytes) {
			ret = rt6010_write_sram(rt, RT6010_WAVE_BASE_ADDR,
						fw->data, fw->size);
			release_firmware(fw);
			return ret;
		}
		dev_warn(rt->dev, "ignoring invalid %s (%zu B)\n",
			 RT6010_FIRMWARE_NAME, fw->size);
		release_firmware(fw);
	}

	return rt6010_upload_synth_waveform(rt);
}

static u32 rt6010_read_bootloader_f0(struct rt6010_haptics *rt, u32 dt_f0)
{
	struct device_node *chosen;
	const char *bootargs;
	const char *p;
	unsigned long parsed;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return dt_f0;

	if (of_property_read_string(chosen, "bootargs", &bootargs)) {
		of_node_put(chosen);
		return dt_f0;
	}

	p = strstr(bootargs, "haptic_f0=");
	if (p) {
		p += strlen("haptic_f0=");
		if (sscanf(p, "%lu", &parsed) == 1 &&
		    abs((int)parsed - (int)dt_f0) <= RT6010_F0_TOLERANCE_DECIHZ) {
			of_node_put(chosen);
			return parsed;
		}
	}

	of_node_put(chosen);
	return dt_f0;
}

static int rt6010_chip_init(struct rt6010_haptics *rt)
{
	unsigned int val, f0_reg;
	int ret;

	ret = rt6010_apply_trim(rt);
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_RAM_CFG, 0x08);
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_LIST_BASE_ADDR_H,
			   RT6010_LIST_BASE_ADDR >> 8);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_LIST_BASE_ADDR_L,
			   RT6010_LIST_BASE_ADDR & 0xff);
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_WAVE_BASE_ADDR_H,
			   RT6010_WAVE_BASE_ADDR >> 8);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_WAVE_BASE_ADDR_L,
			   RT6010_WAVE_BASE_ADDR & 0xff);
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_FIFO_AE_H,
			   RT6010_FIFO_AE_ADDR >> 8);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_FIFO_AE_L,
			   RT6010_FIFO_AE_ADDR & 0xff);
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_FIFO_AF_H,
			   RT6010_FIFO_AF_ADDR >> 8);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_FIFO_AF_L,
			   RT6010_FIFO_AF_ADDR & 0xff);
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_SYS_CFG, 0x06);
	if (ret)
		return ret;

	ret = regmap_read(rt->regmap, RT6010_REG_BOOST_CFG3, &val);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_BOOST_CFG3,
			   (val & 0xf0) | rt->boost_reg);
	if (ret)
		return ret;

	ret = regmap_write(rt->regmap, RT6010_REG_GAIN_CFG, rt->gain_ceiling);
	if (ret)
		return ret;

	f0_reg = RT6010_F0_CLOCK_DECIHZ / rt->f0_decihz;
	ret = regmap_write(rt->regmap, RT6010_REG_LRA_F0_CFG2, (f0_reg >> 8) & 0x3f);
	if (ret)
		return ret;
	ret = regmap_write(rt->regmap, RT6010_REG_LRA_F0_CFG1, f0_reg & 0xff);
	if (ret)
		return ret;

	ret = rt6010_load_waveforms(rt);
	if (ret)
		return ret;

	ret = rt6010_clear_protection(rt);
	if (ret)
		return ret;

	/* Clear any pending interrupt latched before driver init */
	return regmap_read(rt->regmap, RT6010_REG_INT_STATUS, &val);
}

static void rt6010_play_work(struct work_struct *work)
{
	struct rt6010_haptics *rt = container_of(work, struct rt6010_haptics, play_work);
	static const u8 playlist[] = { 0x01, 0x00, 0x7f, 0x00, 0x00, 0x00 };
	u32 gain_limit, gain;
	u16 magnitude;
	int ret;

	mutex_lock(&rt->lock);

	magnitude = READ_ONCE(rt->magnitude);
	ret = regmap_write(rt->regmap, RT6010_REG_PLAY_CTRL, RT6010_PLAY_CTRL_STOP);
	if (ret || !magnitude || !rt->initialized)
		goto out_unlock;

	ret = rt6010_write_sram(rt, RT6010_LIST_BASE_ADDR, playlist, sizeof(playlist));
	if (ret)
		goto out_unlock;

	gain_limit = min(clamp(READ_ONCE(max_gain), 1U, (u32)RT6010_MAX_GAIN_HW),
			 rt->gain_ceiling);
	gain = max(1U, DIV_ROUND_CLOSEST(gain_limit * magnitude, 0xffff));

	ret = regmap_write(rt->regmap, RT6010_REG_GAIN_CFG, gain);
	if (ret)
		goto out_unlock;

	ret = regmap_write(rt->regmap, RT6010_REG_PLAY_MODE, RT6010_PLAY_MODE_RAM);
	if (ret)
		goto out_unlock;

	regmap_write(rt->regmap, RT6010_REG_PLAY_CTRL, RT6010_PLAY_CTRL_GO);

out_unlock:
	mutex_unlock(&rt->lock);
}

static int rt6010_play_effect(struct input_dev *input, void *data,
			      struct ff_effect *effect)
{
	struct rt6010_haptics *rt = input_get_drvdata(input);

	WRITE_ONCE(rt->magnitude, max(effect->u.rumble.strong_magnitude,
				      effect->u.rumble.weak_magnitude));
	schedule_work(&rt->play_work);
	return 0;
}

static void rt6010_close(struct input_dev *input)
{
	struct rt6010_haptics *rt = input_get_drvdata(input);

	WRITE_ONCE(rt->magnitude, 0);
	cancel_work_sync(&rt->play_work);

	mutex_lock(&rt->lock);
	regmap_write(rt->regmap, RT6010_REG_PLAY_CTRL, RT6010_PLAY_CTRL_STOP);
	mutex_unlock(&rt->lock);
}

static irqreturn_t rt6010_irq_handler(int irq, void *data)
{
	struct rt6010_haptics *rt = data;
	unsigned int status;
	int ret;

	mutex_lock(&rt->lock);
	ret = regmap_read(rt->regmap, RT6010_REG_INT_STATUS, &status);
	if (!ret && (status & RT6010_BIT_INTS_PROTECTION))
		rt6010_clear_protection(rt);
	mutex_unlock(&rt->lock);

	if (ret)
		return IRQ_NONE;

	return IRQ_HANDLED;
}

static int rt6010_suspend(struct device *dev)
{
	struct rt6010_haptics *rt = dev_get_drvdata(dev);

	WRITE_ONCE(rt->magnitude, 0);
	cancel_work_sync(&rt->play_work);

	mutex_lock(&rt->lock);
	regmap_write(rt->regmap, RT6010_REG_PLAY_CTRL, RT6010_PLAY_CTRL_STOP);
	mutex_unlock(&rt->lock);

	return 0;
}

static int rt6010_resume(struct device *dev)
{
	struct rt6010_haptics *rt = dev_get_drvdata(dev);
	unsigned int id;
	int ret;

	mutex_lock(&rt->lock);
	rt6010_hw_reset(rt);
	ret = regmap_read(rt->regmap, RT6010_REG_DEV_ID, &id);
	if (!ret && id == RT6010_CHIP_ID)
		ret = rt6010_chip_init(rt);
	else if (!ret)
		ret = -ENODEV;
	rt->initialized = !ret;
	mutex_unlock(&rt->lock);

	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(rt6010_pm_ops, rt6010_suspend, rt6010_resume);

static const struct regmap_config rt6010_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = RT6010_REG_MAX,
};

static int rt6010_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct rt6010_haptics *rt;
	unsigned int id = 0;
	u32 boost_uv = RT6010_DEFAULT_BOOST_UV;
	u32 dt_f0 = RT6010_DEFAULT_F0_DECIHZ;
	u32 dt_gain = RT6010_MAX_GAIN_HW;
	int ret;

	rt = devm_kzalloc(dev, sizeof(*rt), GFP_KERNEL);
	if (!rt)
		return -ENOMEM;

	rt->dev = dev;
	mutex_init(&rt->lock);
	INIT_WORK(&rt->play_work, rt6010_play_work);
	dev_set_drvdata(dev, rt);

	rt->regmap = devm_regmap_init_i2c(client, &rt6010_regmap_config);
	if (IS_ERR(rt->regmap))
		return dev_err_probe(dev, PTR_ERR(rt->regmap),
				     "failed to init regmap\n");

	ret = devm_regulator_get_enable_optional(dev, "vdd");
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "failed to enable vdd supply\n");

	ret = devm_regulator_get_enable_optional(dev, "vio");
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "failed to enable vio supply\n");

	rt->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(rt->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(rt->reset_gpio),
				     "failed to get reset gpio\n");

	of_property_read_u32(dev->of_node, "ics,f0-decihz", &dt_f0);
	if (!dt_f0)
		dt_f0 = RT6010_DEFAULT_F0_DECIHZ;
	rt->f0_decihz = rt6010_read_bootloader_f0(rt, dt_f0);

	of_property_read_u32(dev->of_node, "ics,boost-microvolt", &boost_uv);
	rt->boost_reg = rt6010_boost_uv_to_reg(boost_uv);

	of_property_read_u32(dev->of_node, "ics,max-gain", &dt_gain);
	rt->gain_ceiling = clamp(dt_gain, 1U, (u32)RT6010_MAX_GAIN_HW);

	rt6010_hw_reset(rt);

	ret = regmap_read(rt->regmap, RT6010_REG_DEV_ID, &id);
	if (ret) {
		msleep(50);
		rt6010_hw_reset(rt);
		ret = regmap_read(rt->regmap, RT6010_REG_DEV_ID, &id);
	}
	if (ret)
		return dev_err_probe(dev, ret, "failed to read RT6010 device ID\n");
	if (id != RT6010_CHIP_ID)
		return dev_err_probe(dev, -ENODEV,
				     "unexpected chip ID 0x%02x (expected 0x%02x)\n",
				     id, RT6010_CHIP_ID);

	ret = rt6010_chip_init(rt);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialize RT6010\n");

	rt->initialized = true;

	if (client->irq > 0) {
		ret = devm_request_threaded_irq(dev, client->irq, NULL,
						rt6010_irq_handler,
						IRQF_TRIGGER_LOW | IRQF_ONESHOT,
						"rt6010-haptics", rt);
		if (ret)
			return dev_err_probe(dev, ret, "failed to request IRQ\n");
	}

	rt->input = devm_input_allocate_device(dev);
	if (!rt->input)
		return -ENOMEM;

	rt->input->name = "rt6010-haptics";
	rt->input->id.bustype = BUS_I2C;
	rt->input->close = rt6010_close;
	input_set_drvdata(rt->input, rt);
	input_set_capability(rt->input, EV_FF, FF_RUMBLE);

	ret = input_ff_create_memless(rt->input, NULL, rt6010_play_effect);
	if (ret)
		return dev_err_probe(dev, ret, "failed to create FF device\n");

	ret = input_register_device(rt->input);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register input device\n");

	dev_info(dev, "RT6010 LRA haptics ready (f0=%u.%u Hz, boost_reg=0x%x)\n",
		 rt->f0_decihz / 10, rt->f0_decihz % 10, rt->boost_reg);

	return 0;
}

static void rt6010_remove(struct i2c_client *client)
{
	struct rt6010_haptics *rt = i2c_get_clientdata(client);

	if (!rt)
		return;

	WRITE_ONCE(rt->magnitude, 0);
	cancel_work_sync(&rt->play_work);
	mutex_lock(&rt->lock);
	regmap_write(rt->regmap, RT6010_REG_PLAY_CTRL, RT6010_PLAY_CTRL_STOP);
	rt->initialized = false;
	mutex_unlock(&rt->lock);
}

static const struct i2c_device_id rt6010_id[] = {
	{ "rt6010" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, rt6010_id);

static const struct of_device_id rt6010_of_match[] = {
	{ .compatible = "ics,rt6010" },
	{ .compatible = "ics,haptic_rt" },
	{ }
};
MODULE_DEVICE_TABLE(of, rt6010_of_match);

static struct i2c_driver rt6010_driver = {
	.driver = {
		.name = "rt6010-haptics",
		.of_match_table = rt6010_of_match,
		.pm = pm_sleep_ptr(&rt6010_pm_ops),
	},
	.probe = rt6010_probe,
	.remove = rt6010_remove,
	.id_table = rt6010_id,
};
module_i2c_driver(rt6010_driver);

MODULE_DESCRIPTION("AAC RichTap / ICSense RT6010 LRA Haptic Driver");
MODULE_LICENSE("GPL");
