// SPDX-License-Identifier: GPL-2.0-only
/*
 * ALSA SoC codec driver for NXP TFA9873 class-D speaker amplifier
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define TFA9873_SYS_CTRL		0x00
#define TFA9873_SYS_CTRL_PWDN		BIT(0)
#define TFA9873_SYS_CTRL_AMPE		BIT(3)
#define TFA9873_SYS_CTRL_DCA		BIT(4)

#define TFA9873_MAN_STATE		0x01
#define TFA9873_MAN_STATE_MANSCONF	BIT(2)

#define TFA9873_AUDIO_CTRL		0x02
#define TFA9873_AUDIO_CTRL_AUDFS_MASK	GENMASK(3, 0)

#define TFA9873_REVISION		0x03
#define TFA9873_REV_MASK		0x00ff
#define TFA9873_REV_VALUE		0x0073

#define TFA9873_CLK_CTRL		0x04
#define TFA9873_CLK_CTRL_FSSYNCEN	BIT(8)

#define TFA9873_KEY1			0x0f
#define TFA9873_STATUS0			0x10
#define TFA9873_STATUS7			0x17

#define TFA9873_TDM_CTRL0		0x20
#define TFA9873_TDM_CTRL0_SLOTS_MASK	GENMASK(4, 1)
#define TFA9873_TDM_CTRL0_NBCK_MASK	GENMASK(15, 12)

#define TFA9873_TDM_CTRL1		0x21
#define TFA9873_TDM_CTRL1_SLLN_MASK	GENMASK(8, 4)

#define TFA9873_TDM_CTRL2		0x22
#define TFA9873_TDM_CTRL2_SSIZE_MASK	GENMASK(6, 2)

#define TFA9873_TDM_SINK		0x26
#define TFA9873_VOL_CTRL		0x52
#define TFA9873_KEY2			0xa0
#define TFA9873_KEY_SEED		0xfb

#define TFA9873_CNT_HDR_SIZE		0x2e
#define TFA9873_DSC_PROFILE		1
#define TFA9873_DSC_REGISTER		2
#define TFA9873_DSC_STRING		3
#define TFA9873_DSC_BITFIELD		16
#define TFA9873_DSC_DEFAULT		17

struct tfa9873 {
	struct i2c_client *i2c;
	struct regmap *regmap;
	struct gpio_desc *reset_gpio;
	bool fw_loaded;
	unsigned int width;
	unsigned int audfs;
};

static bool tfa9873_writeable_reg(struct device *dev, unsigned int reg)
{
	if (reg == TFA9873_REVISION ||
	    (reg >= TFA9873_STATUS0 && reg <= TFA9873_STATUS7))
		return false;
	return reg <= 0xff;
}

static bool tfa9873_volatile_reg(struct device *dev, unsigned int reg)
{
	return reg <= TFA9873_REVISION ||
	       (reg >= TFA9873_STATUS0 && reg <= TFA9873_STATUS7) ||
	       reg == TFA9873_KEY1 || reg == TFA9873_KEY2 ||
	       reg == TFA9873_KEY_SEED;
}

static const struct regmap_config tfa9873_regmap_config = {
	.reg_bits = 8,
	.val_bits = 16,
	.max_register = 0xff,
	.writeable_reg = tfa9873_writeable_reg,
	.volatile_reg = tfa9873_volatile_reg,
	.cache_type = REGCACHE_MAPLE,
};

static const struct reg_sequence tfa9873_specific_regs[] = {
	{ 0x02, 0x0628 },
	{ 0x61, 0x0183 },
	{ 0x63, 0x005a },
	{ 0x6f, 0x0082 },
	{ 0x70, 0xa3eb },
	{ 0x73, 0x0187 },
	{ 0x83, 0x071c },
	{ 0x85, 0x0380 },
	{ 0xd5, 0x004d },
};

static int tfa9873_unlock(struct tfa9873 *tfa)
{
	unsigned int seed = 0;
	int ret;

	ret = regmap_write(tfa->regmap, TFA9873_KEY1, 0x5a6b);
	if (ret)
		return ret;

	ret = regmap_read(tfa->regmap, TFA9873_KEY_SEED, &seed);
	if (ret)
		return ret;

	return regmap_write(tfa->regmap, TFA9873_KEY2, seed ^ 0x005a);
}

static int tfa9873_apply_record(struct tfa9873 *tfa, const u8 *fw_data,
				size_t fw_size, u32 desc)
{
	u32 off = desc & 0x00ffffff;
	u8 type = desc >> 24;

	if (type == TFA9873_DSC_BITFIELD) {
		u16 val, field, reg, pos, len, mask;

		if ((size_t)off + 4 > fw_size)
			return -EINVAL;

		val = get_unaligned_le16(fw_data + off);
		field = get_unaligned_le16(fw_data + off + 2);
		reg = field >> 8;
		pos = (field >> 4) & 0x0f;
		len = (field & 0x0f) + 1;
		if (pos + len > 16)
			return -EINVAL;

		mask = GENMASK(pos + len - 1, pos);
		return regmap_update_bits(tfa->regmap, reg, mask, val << pos);
	}

	if (type == TFA9873_DSC_REGISTER) {
		u8 reg;
		u16 val;

		if ((size_t)off + 3 > fw_size)
			return -EINVAL;

		reg = fw_data[off];
		val = get_unaligned_le16(fw_data + off + 1);
		return regmap_write(tfa->regmap, reg, val);
	}

	return 0;
}

static bool tfa9873_profile_is_speaker(const u8 *fw_data, size_t fw_size, u32 poff)
{
	u16 count;
	u32 desc, str_off;
	u8 type;

	if ((size_t)poff + 8 > fw_size)
		return false;

	count = get_unaligned_le16(fw_data + poff);
	if (!count)
		return false;

	desc = get_unaligned_le32(fw_data + poff + 4);
	str_off = desc & 0x00ffffff;
	type = desc >> 24;
	if (type != TFA9873_DSC_STRING || (size_t)str_off + 8 > fw_size)
		return false;

	return strncmp((const char *)(fw_data + str_off), "speaker", 8) == 0;
}

static int tfa9873_apply_container(struct tfa9873 *tfa, const struct firmware *fw)
{
	const u8 *data = fw->data;
	u16 ndev, i;
	u32 cnt_size;

	if (fw->size < TFA9873_CNT_HDR_SIZE)
		return -EINVAL;

	if (memcmp(data, "PM3_01", 6))
		return -EINVAL;

	cnt_size = get_unaligned_le32(data + 6);
	if (cnt_size > fw->size)
		return -EINVAL;

	ndev = get_unaligned_le16(data + 0x28);
	if (TFA9873_CNT_HDR_SIZE + (size_t)ndev * 4 > fw->size)
		return -EINVAL;

	for (i = 0; i < ndev; i++) {
		u32 idx = get_unaligned_le32(data + TFA9873_CNT_HDR_SIZE + i * 4);
		u32 doff = idx & 0x00ffffff;
		u16 count, j;
		u8 dev_addr;

		if ((idx >> 24) != 0 || (size_t)doff + 8 > fw->size)
			continue;

		count = get_unaligned_le16(data + doff);
		dev_addr = data[doff + 2];
		if (dev_addr != tfa->i2c->addr)
			continue;

		if ((size_t)doff + 8 + (size_t)count * 4 > fw->size)
			return -EINVAL;

		tfa9873_unlock(tfa);

		for (j = 0; j < count; j++) {
			u32 desc = get_unaligned_le32(data + doff + 8 + j * 4);
			u8 dtype = desc >> 24;

			if (dtype == TFA9873_DSC_BITFIELD ||
			    dtype == TFA9873_DSC_REGISTER) {
				int ret = tfa9873_apply_record(tfa, data, fw->size, desc);
				if (ret)
					return ret;
			} else if (dtype == TFA9873_DSC_PROFILE) {
				u32 poff = desc & 0x00ffffff;
				u16 pcnt, k;

				if (!tfa9873_profile_is_speaker(data, fw->size, poff))
					continue;

				pcnt = get_unaligned_le16(data + poff);
				if ((size_t)poff + 4 + (size_t)pcnt * 4 > fw->size)
					return -EINVAL;

				for (k = 0; k < pcnt; k++) {
					u32 pdesc = get_unaligned_le32(data + poff + 4 + k * 4);

					if ((pdesc >> 24) == TFA9873_DSC_DEFAULT)
						break;
					tfa9873_apply_record(tfa, data, fw->size, pdesc);
				}
				break;
			}
		}

		/* Keep amplifier muted and powered down until playback starts */
		regmap_update_bits(tfa->regmap, TFA9873_SYS_CTRL,
				   TFA9873_SYS_CTRL_PWDN | TFA9873_SYS_CTRL_AMPE |
				   TFA9873_SYS_CTRL_DCA,
				   TFA9873_SYS_CTRL_PWDN);
		tfa->fw_loaded = true;
		dev_info(&tfa->i2c->dev,
			 "tfa9873@0x%02x: applied tfa98xx.cnt speaker tuning\n",
			 tfa->i2c->addr);
		return 0;
	}

	return -ENOENT;
}

static void tfa9873_load_container(struct tfa9873 *tfa)
{
	const struct firmware *fw;
	int ret;

	if (tfa->fw_loaded)
		return;

	ret = firmware_request_nowarn(&fw, "tfa98xx.cnt", &tfa->i2c->dev);
	if (ret)
		return;

	tfa9873_apply_container(tfa, fw);
	release_firmware(fw);
}

static int tfa9873_apply_format(struct tfa9873 *tfa)
{
	unsigned int nbck, slln, ssize;
	int ret;

	switch (tfa->width) {
	case 16:
		nbck = 0;
		slln = 15;
		ssize = 15;
		break;
	case 24:
		nbck = 1;
		slln = 23;
		ssize = 23;
		break;
	case 32:
	default:
		nbck = 2;
		slln = 31;
		ssize = 31;
		break;
	}

	ret = regmap_update_bits(tfa->regmap, TFA9873_AUDIO_CTRL,
				 TFA9873_AUDIO_CTRL_AUDFS_MASK, tfa->audfs);
	if (ret)
		return ret;

	ret = regmap_update_bits(tfa->regmap, TFA9873_TDM_CTRL0,
				 TFA9873_TDM_CTRL0_NBCK_MASK, nbck << 12);
	if (ret)
		return ret;

	ret = regmap_update_bits(tfa->regmap, TFA9873_TDM_CTRL1,
				 TFA9873_TDM_CTRL1_SLLN_MASK, slln << 4);
	if (ret)
		return ret;

	return regmap_update_bits(tfa->regmap, TFA9873_TDM_CTRL2,
				  TFA9873_TDM_CTRL2_SSIZE_MASK, ssize << 2);
}

static int tfa9873_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct tfa9873 *tfa = snd_soc_component_get_drvdata(dai->component);

	switch (params_rate(params)) {
	case 16000:
		tfa->audfs = 3;
		break;
	case 32000:
		tfa->audfs = 6;
		break;
	case 44100:
		tfa->audfs = 7;
		break;
	case 48000:
	default:
		tfa->audfs = 8;
		break;
	}

	tfa->width = params_width(params);
	tfa9873_load_container(tfa);

	return tfa9873_apply_format(tfa);
}

static int tfa9873_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	switch (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) {
	case SND_SOC_DAIFMT_BC_FC:
		break;
	default:
		return -EINVAL;
	}

	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
	case SND_SOC_DAIFMT_DSP_A:
	case SND_SOC_DAIFMT_DSP_B:
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int tfa9873_mute_stream(struct snd_soc_dai *dai, int mute, int direction)
{
	struct tfa9873 *tfa = snd_soc_component_get_drvdata(dai->component);
	int ret;

	if (mute) {
		regmap_update_bits(tfa->regmap, TFA9873_SYS_CTRL,
				   TFA9873_SYS_CTRL_PWDN | TFA9873_SYS_CTRL_AMPE |
				   TFA9873_SYS_CTRL_DCA,
				   TFA9873_SYS_CTRL_PWDN);
		regmap_update_bits(tfa->regmap, TFA9873_MAN_STATE,
				   TFA9873_MAN_STATE_MANSCONF, 0);
		return 0;
	}

	tfa9873_load_container(tfa);
	tfa9873_apply_format(tfa);

	ret = regmap_update_bits(tfa->regmap, TFA9873_SYS_CTRL,
				 TFA9873_SYS_CTRL_PWDN, 0);
	if (ret)
		return ret;

	ret = regmap_update_bits(tfa->regmap, TFA9873_MAN_STATE,
				 TFA9873_MAN_STATE_MANSCONF,
				 TFA9873_MAN_STATE_MANSCONF);
	if (ret)
		return ret;

	usleep_range(1000, 2000);

	return regmap_update_bits(tfa->regmap, TFA9873_SYS_CTRL,
				  TFA9873_SYS_CTRL_DCA | TFA9873_SYS_CTRL_AMPE,
				  TFA9873_SYS_CTRL_DCA | TFA9873_SYS_CTRL_AMPE);
}

static const struct snd_soc_dai_ops tfa9873_dai_ops = {
	.hw_params = tfa9873_hw_params,
	.set_fmt = tfa9873_set_fmt,
	.mute_stream = tfa9873_mute_stream,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver tfa9873_dai = {
	.name = "tfa9873-hifi",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 1,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_16000 | SNDRV_PCM_RATE_32000 |
			 SNDRV_PCM_RATE_44100 | SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE |
			   SNDRV_PCM_FMTBIT_S32_LE,
	},
	.ops = &tfa9873_dai_ops,
};

static const struct snd_kcontrol_new tfa9873_controls[] = {
	SOC_SINGLE("Amp Gain Volume", TFA9873_VOL_CTRL, 5, 255, 0),
};

static const struct snd_soc_dapm_widget tfa9873_dapm_widgets[] = {
	SND_SOC_DAPM_DAC("DAC", "Playback", SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_OUTPUT("OUT"),
};

static const struct snd_soc_dapm_route tfa9873_dapm_routes[] = {
	{ "OUT", NULL, "DAC" },
};

static int tfa9873_component_probe(struct snd_soc_component *component)
{
	struct tfa9873 *tfa = snd_soc_component_get_drvdata(component);

	tfa9873_load_container(tfa);
	return 0;
}

static const struct snd_soc_component_driver tfa9873_component_driver = {
	.probe = tfa9873_component_probe,
	.controls = tfa9873_controls,
	.num_controls = ARRAY_SIZE(tfa9873_controls),
	.dapm_widgets = tfa9873_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(tfa9873_dapm_widgets),
	.dapm_routes = tfa9873_dapm_routes,
	.num_dapm_routes = ARRAY_SIZE(tfa9873_dapm_routes),
	.endianness = 1,
};

static int tfa9873_hw_init(struct tfa9873 *tfa)
{
	unsigned int val;
	int ret;

	ret = regmap_read(tfa->regmap, TFA9873_REVISION, &val);
	if (ret)
		return ret;

	if ((val & TFA9873_REV_MASK) != TFA9873_REV_VALUE) {
		dev_err(&tfa->i2c->dev, "unexpected revision 0x%04x\n", val);
		return -ENODEV;
	}

	ret = tfa9873_unlock(tfa);
	if (ret)
		return ret;

	ret = regmap_multi_reg_write(tfa->regmap, tfa9873_specific_regs,
				     ARRAY_SIZE(tfa9873_specific_regs));
	if (ret)
		return ret;

	regmap_update_bits(tfa->regmap, TFA9873_CLK_CTRL,
			   TFA9873_CLK_CTRL_FSSYNCEN, 0);

	/* Safe stereo fallback TDM routing (0x34 left ch0, 0x35 right ch1) */
	regmap_update_bits(tfa->regmap, TFA9873_TDM_CTRL0,
			   TFA9873_TDM_CTRL0_SLOTS_MASK, 1 << 1);
	regmap_write(tfa->regmap, TFA9873_TDM_SINK,
		     tfa->i2c->addr == 0x34 ? 0x0010 : 0x1001);

	regmap_update_bits(tfa->regmap, TFA9873_SYS_CTRL,
			   TFA9873_SYS_CTRL_PWDN | TFA9873_SYS_CTRL_AMPE |
			   TFA9873_SYS_CTRL_DCA,
			   TFA9873_SYS_CTRL_PWDN);

	tfa->width = 16;
	tfa->audfs = 8;

	dev_info(&tfa->i2c->dev, "NXP TFA9873 detected (rev=0x%04x)\n", val);
	return 0;
}

static int tfa9873_i2c_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct tfa9873 *tfa;
	int ret;

	tfa = devm_kzalloc(dev, sizeof(*tfa), GFP_KERNEL);
	if (!tfa)
		return -ENOMEM;

	tfa->i2c = i2c;
	i2c_set_clientdata(i2c, tfa);

	tfa->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(tfa->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(tfa->reset_gpio),
				     "failed to acquire reset GPIO\n");

	if (tfa->reset_gpio) {
		gpiod_set_value_cansleep(tfa->reset_gpio, 1);
		usleep_range(2000, 3000);
		gpiod_set_value_cansleep(tfa->reset_gpio, 0);
		usleep_range(2000, 3000);
	}

	tfa->regmap = devm_regmap_init_i2c(i2c, &tfa9873_regmap_config);
	if (IS_ERR(tfa->regmap))
		return PTR_ERR(tfa->regmap);

	ret = tfa9873_hw_init(tfa);
	if (ret)
		return ret;

	tfa9873_load_container(tfa);

	return devm_snd_soc_register_component(dev, &tfa9873_component_driver,
					       &tfa9873_dai, 1);
}

static const struct of_device_id tfa9873_of_match[] = {
	{ .compatible = "nxp,tfa9873" },
	{ }
};
MODULE_DEVICE_TABLE(of, tfa9873_of_match);

static const struct i2c_device_id tfa9873_i2c_id[] = {
	{ "tfa9873", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, tfa9873_i2c_id);

static struct i2c_driver tfa9873_i2c_driver = {
	.driver = {
		.name = "tfa9873",
		.of_match_table = tfa9873_of_match,
	},
	.probe = tfa9873_i2c_probe,
	.id_table = tfa9873_i2c_id,
};
module_i2c_driver(tfa9873_i2c_driver);

MODULE_DESCRIPTION("ALSA SoC NXP TFA9873 speaker amplifier driver");
MODULE_LICENSE("GPL");
