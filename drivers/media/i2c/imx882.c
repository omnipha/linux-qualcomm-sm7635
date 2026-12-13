// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026
/*
 * Driver for Sony IMX882 (LYT-600) 50MP raw CMOS image sensor.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-mediabus.h>

#define IMX882_EXT_CLK			19200000

#define IMX882_REG_CHIP_ID		CCI_REG16(0x0016)
#define IMX882_CHIP_ID_8202		0x8202
#define IMX882_CHIP_ID_0882		0x0882

#define IMX882_REG_MODE_SELECT		CCI_REG8(0x0100)
#define IMX882_MODE_STANDBY		0x00
#define IMX882_MODE_STREAMING		0x01

#define IMX882_REG_ORIENTATION		CCI_REG8(0x0101)
#define IMX882_ORIENTATION_MASK		0x03

#define IMX882_REG_EXPOSURE		CCI_REG16(0x0202)
#define IMX882_EXPOSURE_MIN		4
#define IMX882_EXPOSURE_STEP		1
#define IMX882_EXPOSURE_DEFAULT		0x03e8
#define IMX882_EXPOSURE_MARGIN		24

#define IMX882_REG_AGAIN		CCI_REG16(0x0204)
#define IMX882_AGAIN_MIN		0
#define IMX882_AGAIN_MAX		16128
#define IMX882_AGAIN_STEP		1
#define IMX882_AGAIN_DEFAULT		0

#define IMX882_REG_VTS			CCI_REG16(0x0340)
#define IMX882_VTS_MAX			0xffff

#define IMX882_REG_TEST_PATTERN		CCI_REG16(0x0600)

#define IMX882_NATIVE_WIDTH		8192U
#define IMX882_NATIVE_HEIGHT		6144U
#define IMX882_PIXEL_RATE_4096		698227200ULL

static const s64 imx882_link_freq_menu[] = {
	1020800000ULL,
};

static const u32 imx882_mbus_codes[] = {
	MEDIA_BUS_FMT_SRGGB10_1X10,
	MEDIA_BUS_FMT_SGRBG10_1X10,
	MEDIA_BUS_FMT_SGBRG10_1X10,
	MEDIA_BUS_FMT_SBGGR10_1X10,
};

static const char * const imx882_test_pattern_menu[] = {
	"Disabled",
	"Solid Color",
	"100% Color Bars",
	"Fade to Grey Color Bars",
	"PN9",
};

struct imx882_reg_list {
	u32 num_regs;
	const struct cci_reg_sequence *regs;
};

struct imx882_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vts;
	struct imx882_reg_list reg_list;
};

struct imx882 {
	struct device *dev;
	struct regmap *regmap;

	struct v4l2_subdev sd;
	struct media_pad pad;

	struct clk *mclk;
	struct gpio_desc *reset_gpio;
	struct regulator *vdda;
	struct regulator *vddd;
	struct regulator *vddio;

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *hflip;
	struct v4l2_ctrl *vflip;

	const struct imx882_mode *mode;
	ktime_t power_off_ts;
	bool streaming;
};

static const struct cci_reg_sequence imx882_init_regs[] = {
	{ CCI_REG8(0x0136), 0x13 }, { CCI_REG8(0x0137), 0x33 }, { CCI_REG8(0x961c), 0x04 },
	{ CCI_REG8(0xf800), 0x18 }, { CCI_REG8(0xf801), 0x18 }, { CCI_REG8(0xf802), 0xc5 },
	{ CCI_REG8(0xf803), 0x26 }, { CCI_REG8(0xf804), 0x55 }, { CCI_REG8(0xf805), 0xc4 },
	{ CCI_REG8(0xf806), 0x3f }, { CCI_REG8(0xf807), 0x00 }, { CCI_REG8(0xf808), 0x17 },
	{ CCI_REG8(0xf809), 0xfa }, { CCI_REG8(0xf80a), 0x84 }, { CCI_REG8(0xf80b), 0xbe },
	{ CCI_REG8(0xf80c), 0x55 }, { CCI_REG8(0xf80d), 0xc8 }, { CCI_REG8(0xf80e), 0x3f },
	{ CCI_REG8(0xf80f), 0x00 }, { CCI_REG8(0xf810), 0x40 }, { CCI_REG8(0xf811), 0x80 },
	{ CCI_REG8(0xf812), 0x3a }, { CCI_REG8(0xf813), 0xc4 }, { CCI_REG8(0xfa00), 0x23 },
	{ CCI_REG8(0xfa01), 0x23 }, { CCI_REG8(0xfa02), 0xc5 }, { CCI_REG8(0xfa03), 0x2b },
	{ CCI_REG8(0xfa04), 0x55 }, { CCI_REG8(0xfa05), 0xc4 }, { CCI_REG8(0xfa06), 0x3f },
	{ CCI_REG8(0xfa07), 0x00 }, { CCI_REG8(0xfa08), 0x17 }, { CCI_REG8(0xfa09), 0xfa },
	{ CCI_REG8(0xfa0a), 0x84 }, { CCI_REG8(0xfa0b), 0xbe }, { CCI_REG8(0xfa0c), 0x55 },
	{ CCI_REG8(0xfa0d), 0xc8 }, { CCI_REG8(0xfa0e), 0x3f }, { CCI_REG8(0xfa0f), 0x00 },
	{ CCI_REG8(0xfa10), 0x40 }, { CCI_REG8(0xfa11), 0x80 }, { CCI_REG8(0xfa12), 0x3a },
	{ CCI_REG8(0xfa13), 0xc4 }, { CCI_REG8(0xfc00), 0x4f }, { CCI_REG8(0xfc01), 0x06 },
	{ CCI_REG8(0xfc02), 0xac }, { CCI_REG8(0xfc03), 0x27 }, { CCI_REG8(0xfc04), 0xac },
	{ CCI_REG8(0xfc05), 0x1d }, { CCI_REG8(0xfc06), 0xac }, { CCI_REG8(0xfc07), 0x14 },
	{ CCI_REG8(0xfc08), 0xfa }, { CCI_REG8(0xfc09), 0xe8 }, { CCI_REG8(0xfc0a), 0xeb },
	{ CCI_REG8(0xfc0b), 0x2e }, { CCI_REG8(0xfc0c), 0xd0 }, { CCI_REG8(0xfc0d), 0x20 },
	{ CCI_REG8(0xfc0e), 0x40 }, { CCI_REG8(0xfc0f), 0x4f }, { CCI_REG8(0xfc10), 0x1e },
	{ CCI_REG8(0xfc11), 0x05 }, { CCI_REG8(0xfc12), 0xd4 }, { CCI_REG8(0xfc13), 0x18 },
	{ CCI_REG8(0xfc14), 0x08 }, { CCI_REG8(0xfc15), 0x00 }, { CCI_REG8(0xfc16), 0xf6 },
	{ CCI_REG8(0xfc17), 0x40 }, { CCI_REG8(0xfc18), 0x06 }, { CCI_REG8(0xfc19), 0xb7 },
	{ CCI_REG8(0xfc1a), 0xbe }, { CCI_REG8(0xfc1b), 0x06 }, { CCI_REG8(0xfc1c), 0xf0 },
	{ CCI_REG8(0xfc1d), 0x40 }, { CCI_REG8(0xfc1e), 0x06 }, { CCI_REG8(0xfc1f), 0xb8 },
	{ CCI_REG8(0xfc20), 0x29 }, { CCI_REG8(0xfc21), 0x25 }, { CCI_REG8(0xfc22), 0x90 },
	{ CCI_REG8(0xfc23), 0x2c }, { CCI_REG8(0xfc24), 0x80 }, { CCI_REG8(0xfc25), 0x22 },
	{ CCI_REG8(0xfc26), 0xf6 }, { CCI_REG8(0xfc27), 0x41 }, { CCI_REG8(0xfc28), 0x05 },
	{ CCI_REG8(0xfc29), 0x1c }, { CCI_REG8(0xfc2a), 0xb8 }, { CCI_REG8(0xfc2b), 0x8b },
	{ CCI_REG8(0xfc2c), 0xd0 }, { CCI_REG8(0xfc2d), 0x18 }, { CCI_REG8(0xfc2e), 0x27 },
	{ CCI_REG8(0xfc2f), 0x6c }, { CCI_REG8(0xfc30), 0xf0 }, { CCI_REG8(0xfc31), 0x02 },
	{ CCI_REG8(0xfc32), 0x02 }, { CCI_REG8(0xfc33), 0x74 }, { CCI_REG8(0xfc34), 0xf6 },
	{ CCI_REG8(0xfc35), 0x40 }, { CCI_REG8(0xfc36), 0x07 }, { CCI_REG8(0xfc37), 0x10 },
	{ CCI_REG8(0xfc38), 0x0f }, { CCI_REG8(0xfc39), 0x20 }, { CCI_REG8(0xfc3a), 0xfa },
	{ CCI_REG8(0xfc3b), 0xe8 }, { CCI_REG8(0xfc3c), 0x03 }, { CCI_REG8(0xfc3d), 0x8a },
	{ CCI_REG8(0xfc3e), 0x80 }, { CCI_REG8(0xfc3f), 0x04 }, { CCI_REG8(0xfc40), 0x5f },
	{ CCI_REG8(0xfc41), 0xf0 }, { CCI_REG8(0xfc42), 0x29 }, { CCI_REG8(0xfc43), 0x25 },
	{ CCI_REG8(0xfc44), 0x90 }, { CCI_REG8(0xfc45), 0x0a }, { CCI_REG8(0xfc46), 0x50 },
	{ CCI_REG8(0xfc47), 0x31 }, { CCI_REG8(0xfc48), 0xfa }, { CCI_REG8(0xfc49), 0xe8 },
	{ CCI_REG8(0xfc4a), 0x03 }, { CCI_REG8(0xfc4b), 0x7c }, { CCI_REG8(0xfc4c), 0x80 },
	{ CCI_REG8(0xfc4d), 0x04 }, { CCI_REG8(0xfc4e), 0x09 }, { CCI_REG8(0xfc4f), 0x50 },
	{ CCI_REG8(0xfc50), 0xf4 }, { CCI_REG8(0xfc51), 0x40 }, { CCI_REG8(0xfc52), 0x06 },
	{ CCI_REG8(0xfc53), 0xbc }, { CCI_REG8(0xfc54), 0x50 }, { CCI_REG8(0xfc55), 0xa1 },
	{ CCI_REG8(0xfc56), 0xfa }, { CCI_REG8(0xfc57), 0xe8 }, { CCI_REG8(0xfc58), 0x03 },
	{ CCI_REG8(0xfc59), 0x6e }, { CCI_REG8(0xfc5a), 0xfa }, { CCI_REG8(0xfc5b), 0xe8 },
	{ CCI_REG8(0xfc5c), 0x02 }, { CCI_REG8(0xfc5d), 0x9e }, { CCI_REG8(0xfc5e), 0xa8 },
	{ CCI_REG8(0xfc5f), 0x14 }, { CCI_REG8(0xfc60), 0xa8 }, { CCI_REG8(0xfc61), 0x1d },
	{ CCI_REG8(0xfc62), 0xa8 }, { CCI_REG8(0xfc63), 0x27 }, { CCI_REG8(0xfc64), 0xa0 },
	{ CCI_REG8(0xfc65), 0x09 }, { CCI_REG8(0xfc66), 0x00 }, { CCI_REG8(0xfc67), 0x00 },
	{ CCI_REG8(0x4331), 0x01 }, { CCI_REG8(0x3304), 0x00 }, { CCI_REG8(0x33f0), 0x01 },
	{ CCI_REG8(0x33f1), 0x06 }, { CCI_REG8(0x0111), 0x03 }, { CCI_REG8(0x3855), 0x01 },
	{ CCI_REG8(0x0d06), 0x82 }, { CCI_REG8(0x0d07), 0x02 }, { CCI_REG8(0x0d12), 0x78 },
	{ CCI_REG8(0x0d13), 0x01 }, { CCI_REG8(0x0d0d), 0x00 }, { CCI_REG8(0x0d08), 0x01 },
	{ CCI_REG8(0x1012), 0x00 }, { CCI_REG8(0x2edf), 0x07 }, { CCI_REG8(0x3953), 0x01 },
	{ CCI_REG8(0x3954), 0x01 }, { CCI_REG8(0x3955), 0x01 }, { CCI_REG8(0x3b30), 0x01 },
	{ CCI_REG8(0x3b32), 0x12 }, { CCI_REG8(0x3b33), 0x04 }, { CCI_REG8(0x3b34), 0x0a },
	{ CCI_REG8(0x3b36), 0xb2 }, { CCI_REG8(0x3b40), 0x00 }, { CCI_REG8(0x3b42), 0x0a },
	{ CCI_REG8(0x3b43), 0x04 }, { CCI_REG8(0x3b45), 0x0d }, { CCI_REG8(0x3b46), 0x40 },
	{ CCI_REG8(0x5a1d), 0x52 }, { CCI_REG8(0x5a27), 0x19 }, { CCI_REG8(0x5a37), 0xc8 },
	{ CCI_REG8(0x5a39), 0x25 }, { CCI_REG8(0x5a3d), 0x0e }, { CCI_REG8(0x5a41), 0x19 },
	{ CCI_REG8(0x5a47), 0x62 }, { CCI_REG8(0x5a51), 0x52 }, { CCI_REG8(0x5a5b), 0x19 },
	{ CCI_REG8(0x5a69), 0xc8 }, { CCI_REG8(0x5a6b), 0x25 }, { CCI_REG8(0x5a6f), 0x11 },
	{ CCI_REG8(0x5a73), 0x19 }, { CCI_REG8(0x5a79), 0x8a }, { CCI_REG8(0x5a83), 0x52 },
	{ CCI_REG8(0x5a8d), 0x19 }, { CCI_REG8(0x5a9b), 0xc8 }, { CCI_REG8(0x5a9d), 0x25 },
	{ CCI_REG8(0x5aa1), 0x52 }, { CCI_REG8(0x5aa5), 0x19 }, { CCI_REG8(0x5aab), 0x93 },
	{ CCI_REG8(0x5ab5), 0x52 }, { CCI_REG8(0x5abf), 0x19 }, { CCI_REG8(0x5acd), 0xc8 },
	{ CCI_REG8(0x5acf), 0x25 }, { CCI_REG8(0x5ad3), 0x11 }, { CCI_REG8(0x5ad7), 0x19 },
	{ CCI_REG8(0x5add), 0x4b }, { CCI_REG8(0x5ae7), 0x52 }, { CCI_REG8(0x5af1), 0x19 },
	{ CCI_REG8(0x5af5), 0x2d }, { CCI_REG8(0x5aff), 0xc8 }, { CCI_REG8(0x5b01), 0x25 },
	{ CCI_REG8(0x5b05), 0x0e }, { CCI_REG8(0x5b09), 0x19 }, { CCI_REG8(0x5b0d), 0x9e },
	{ CCI_REG8(0x5b0f), 0x34 }, { CCI_REG8(0x5b21), 0x19 }, { CCI_REG8(0x5b27), 0x2d },
	{ CCI_REG8(0x5b33), 0x19 }, { CCI_REG8(0x5b39), 0x9e }, { CCI_REG8(0x5b3f), 0x52 },
	{ CCI_REG8(0x5b49), 0x19 }, { CCI_REG8(0x5b4d), 0x87 }, { CCI_REG8(0x5b57), 0xc8 },
	{ CCI_REG8(0x5b59), 0x25 }, { CCI_REG8(0x5b5d), 0x0e }, { CCI_REG8(0x5b61), 0x19 },
	{ CCI_REG8(0x5b65), 0xda }, { CCI_REG8(0x5b6d), 0x52 }, { CCI_REG8(0x5b79), 0x19 },
	{ CCI_REG8(0x5b7f), 0x2d }, { CCI_REG8(0x5b8b), 0x19 }, { CCI_REG8(0x5b91), 0x9e },
	{ CCI_REG8(0x5b97), 0x52 }, { CCI_REG8(0x5ba1), 0x19 }, { CCI_REG8(0x5ba5), 0x2d },
	{ CCI_REG8(0x5baf), 0xc8 }, { CCI_REG8(0x5bb1), 0x25 }, { CCI_REG8(0x5bb5), 0x11 },
	{ CCI_REG8(0x5bb9), 0x19 }, { CCI_REG8(0x5bbd), 0x9e }, { CCI_REG8(0x5bbf), 0x5c },
	{ CCI_REG8(0x5bd1), 0x19 }, { CCI_REG8(0x5bd7), 0x2d }, { CCI_REG8(0x5be3), 0x19 },
	{ CCI_REG8(0x5be9), 0x9e }, { CCI_REG8(0x5bef), 0x52 }, { CCI_REG8(0x5bf9), 0x19 },
	{ CCI_REG8(0x5bfd), 0x87 }, { CCI_REG8(0x5c07), 0xc8 }, { CCI_REG8(0x5c09), 0x25 },
	{ CCI_REG8(0x5c0d), 0x11 }, { CCI_REG8(0x5c11), 0x19 }, { CCI_REG8(0x5c15), 0xda },
	{ CCI_REG8(0x5c29), 0x19 }, { CCI_REG8(0x5c2f), 0x2d }, { CCI_REG8(0x5c3b), 0x19 },
	{ CCI_REG8(0x5c41), 0x9e }, { CCI_REG8(0x5c47), 0x52 }, { CCI_REG8(0x5c51), 0x19 },
	{ CCI_REG8(0x5c57), 0x41 }, { CCI_REG8(0x5c5f), 0xc8 }, { CCI_REG8(0x5c61), 0x25 },
	{ CCI_REG8(0x5c65), 0x11 }, { CCI_REG8(0x5c69), 0x19 }, { CCI_REG8(0x5c6e), 0x01 },
	{ CCI_REG8(0x5c6f), 0x13 }, { CCI_REG8(0x5c85), 0xc8 }, { CCI_REG8(0x5c87), 0x25 },
	{ CCI_REG8(0x5c8b), 0x1b }, { CCI_REG8(0x5c8f), 0x19 }, { CCI_REG8(0x5c95), 0x41 },
	{ CCI_REG8(0x5c9b), 0x52 }, { CCI_REG8(0x5ca5), 0x19 }, { CCI_REG8(0x5caa), 0x03 },
	{ CCI_REG8(0x5cab), 0xde }, { CCI_REG8(0x5cb3), 0xc8 }, { CCI_REG8(0x5cb5), 0x25 },
	{ CCI_REG8(0x5cb9), 0x11 }, { CCI_REG8(0x5cbd), 0x19 }, { CCI_REG8(0x5cc3), 0xb8 },
	{ CCI_REG8(0x5cd9), 0xc8 }, { CCI_REG8(0x5cdb), 0x25 }, { CCI_REG8(0x5cdf), 0x1b },
	{ CCI_REG8(0x5ce3), 0x19 }, { CCI_REG8(0x5ce8), 0x03 }, { CCI_REG8(0x5ce9), 0xde },
	{ CCI_REG8(0x5cef), 0x52 }, { CCI_REG8(0x5cf9), 0x19 }, { CCI_REG8(0x5cff), 0x79 },
	{ CCI_REG8(0x5d07), 0xc8 }, { CCI_REG8(0x5d09), 0x25 }, { CCI_REG8(0x5d0c), 0x00 },
	{ CCI_REG8(0x5d0d), 0x52 }, { CCI_REG8(0x5d11), 0x19 }, { CCI_REG8(0x5d16), 0x01 },
	{ CCI_REG8(0x5d17), 0x28 }, { CCI_REG8(0x5d2d), 0xc8 }, { CCI_REG8(0x5d2f), 0x25 },
	{ CCI_REG8(0x5d33), 0x53 }, { CCI_REG8(0x5d37), 0x19 }, { CCI_REG8(0x5d3d), 0x79 },
	{ CCI_REG8(0x5d43), 0x52 }, { CCI_REG8(0x5d4d), 0x19 }, { CCI_REG8(0x5d51), 0x2d },
	{ CCI_REG8(0x5d53), 0x41 }, { CCI_REG8(0x5d55), 0x6b }, { CCI_REG8(0x5d5b), 0xc8 },
	{ CCI_REG8(0x5d5d), 0x25 }, { CCI_REG8(0x5d61), 0x11 }, { CCI_REG8(0x5d65), 0x19 },
	{ CCI_REG8(0x5d69), 0x9e }, { CCI_REG8(0x5d6b), 0xd0 }, { CCI_REG8(0x5d7d), 0x19 },
	{ CCI_REG8(0x5d83), 0x2d }, { CCI_REG8(0x5d95), 0xc8 }, { CCI_REG8(0x5d97), 0x25 },
	{ CCI_REG8(0x5d9b), 0x1b }, { CCI_REG8(0x5d9f), 0x19 }, { CCI_REG8(0x5da5), 0x41 },
	{ CCI_REG8(0x5db1), 0x19 }, { CCI_REG8(0x5db7), 0x6b }, { CCI_REG8(0x5dc3), 0x19 },
	{ CCI_REG8(0x5dc9), 0x9e }, { CCI_REG8(0x5dcf), 0x52 }, { CCI_REG8(0x5dd9), 0x19 },
	{ CCI_REG8(0x5ddd), 0x87 }, { CCI_REG8(0x5ddf), 0x41 }, { CCI_REG8(0x5de1), 0x41 },
	{ CCI_REG8(0x5de7), 0xc8 }, { CCI_REG8(0x5de9), 0x25 }, { CCI_REG8(0x5ded), 0x11 },
	{ CCI_REG8(0x5df1), 0x19 }, { CCI_REG8(0x5df5), 0xda }, { CCI_REG8(0x5df7), 0x4a },
	{ CCI_REG8(0x5e09), 0x19 }, { CCI_REG8(0x5e0f), 0x2d }, { CCI_REG8(0x5e21), 0xc8 },
	{ CCI_REG8(0x5e23), 0x25 }, { CCI_REG8(0x5e27), 0x1b }, { CCI_REG8(0x5e2b), 0x19 },
	{ CCI_REG8(0x5e31), 0x41 }, { CCI_REG8(0x5e3d), 0x19 }, { CCI_REG8(0x5e43), 0x6b },
	{ CCI_REG8(0x5e4f), 0x19 }, { CCI_REG8(0x5e55), 0x9e }, { CCI_REG8(0x5e5b), 0x52 },
	{ CCI_REG8(0x5e65), 0x19 }, { CCI_REG8(0x5e69), 0x2d }, { CCI_REG8(0x5e6b), 0x41 },
	{ CCI_REG8(0x5e73), 0xc8 }, { CCI_REG8(0x5e75), 0x25 }, { CCI_REG8(0x5e79), 0x11 },
	{ CCI_REG8(0x5e7d), 0x19 }, { CCI_REG8(0x5e81), 0x9e }, { CCI_REG8(0x5e83), 0xfb },
	{ CCI_REG8(0x5e95), 0x19 }, { CCI_REG8(0x5e9b), 0x2d }, { CCI_REG8(0x5ead), 0xc8 },
	{ CCI_REG8(0x5eaf), 0x25 }, { CCI_REG8(0x5eb3), 0x1b }, { CCI_REG8(0x5eb7), 0x19 },
	{ CCI_REG8(0x5ebd), 0x41 }, { CCI_REG8(0x5ec9), 0x19 }, { CCI_REG8(0x5ecf), 0x9e },
	{ CCI_REG8(0x5ed5), 0x52 }, { CCI_REG8(0x5edf), 0x19 }, { CCI_REG8(0x5ee3), 0x2d },
	{ CCI_REG8(0x5ee5), 0x5a }, { CCI_REG8(0x5ee7), 0x41 }, { CCI_REG8(0x5eef), 0xc8 },
	{ CCI_REG8(0x5ef1), 0x25 }, { CCI_REG8(0x5ef5), 0x11 }, { CCI_REG8(0x5ef9), 0x19 },
	{ CCI_REG8(0x5efd), 0xda }, { CCI_REG8(0x5eff), 0xcb }, { CCI_REG8(0x5f11), 0x19 },
	{ CCI_REG8(0x5f17), 0x2d }, { CCI_REG8(0x5f23), 0x19 }, { CCI_REG8(0x5f29), 0x2d },
	{ CCI_REG8(0x5f3b), 0xc8 }, { CCI_REG8(0x5f3d), 0x25 }, { CCI_REG8(0x5f41), 0x1b },
	{ CCI_REG8(0x5f45), 0x19 }, { CCI_REG8(0x5f4b), 0x41 }, { CCI_REG8(0x5f57), 0x19 },
	{ CCI_REG8(0x5f5d), 0x9e }, { CCI_REG8(0x5f63), 0x52 }, { CCI_REG8(0x5f6d), 0x19 },
	{ CCI_REG8(0x5f7f), 0x55 }, { CCI_REG8(0x5f83), 0x0e }, { CCI_REG8(0x5f87), 0x19 },
	{ CCI_REG8(0x5f93), 0x12 }, { CCI_REG8(0x6c06), 0xff }, { CCI_REG8(0x6c07), 0xff },
	{ CCI_REG8(0x6c0e), 0x00 }, { CCI_REG8(0x6c0f), 0x02 }, { CCI_REG8(0x6c11), 0xd9 },
	{ CCI_REG8(0x6c12), 0xff }, { CCI_REG8(0x6c13), 0xff }, { CCI_REG8(0x6c1a), 0x00 },
	{ CCI_REG8(0x6c1b), 0x02 }, { CCI_REG8(0x6c1d), 0xd9 }, { CCI_REG8(0x6c1e), 0xff },
	{ CCI_REG8(0x6c1f), 0xff }, { CCI_REG8(0x6c26), 0x00 }, { CCI_REG8(0x6c27), 0x02 },
	{ CCI_REG8(0x6c29), 0xd9 }, { CCI_REG8(0x6c2a), 0xff }, { CCI_REG8(0x6c2b), 0xff },
	{ CCI_REG8(0x6c32), 0x00 }, { CCI_REG8(0x6c33), 0x02 }, { CCI_REG8(0x6c35), 0xd9 },
	{ CCI_REG8(0x6c36), 0xff }, { CCI_REG8(0x6c37), 0xff }, { CCI_REG8(0x6c3e), 0x00 },
	{ CCI_REG8(0x6c3f), 0x02 }, { CCI_REG8(0x6c41), 0xd9 }, { CCI_REG8(0x6c42), 0xff },
	{ CCI_REG8(0x6c43), 0xff }, { CCI_REG8(0x6c4a), 0x00 }, { CCI_REG8(0x6c4b), 0x02 },
	{ CCI_REG8(0x6c4d), 0xd9 }, { CCI_REG8(0x6c4e), 0xff }, { CCI_REG8(0x6c4f), 0xff },
	{ CCI_REG8(0x6c5a), 0xff }, { CCI_REG8(0x6c5b), 0xff }, { CCI_REG8(0x6c66), 0xff },
	{ CCI_REG8(0x6c67), 0xff }, { CCI_REG8(0x6c72), 0xff }, { CCI_REG8(0x6c73), 0xff },
	{ CCI_REG8(0x6c7e), 0xff }, { CCI_REG8(0x6c7f), 0xff }, { CCI_REG8(0x6caa), 0x00 },
	{ CCI_REG8(0x6cab), 0x02 }, { CCI_REG8(0x6cad), 0xd9 }, { CCI_REG8(0x6cae), 0x00 },
	{ CCI_REG8(0x6caf), 0x02 }, { CCI_REG8(0x6cb1), 0xd9 }, { CCI_REG8(0x6cb2), 0x00 },
	{ CCI_REG8(0x6cb3), 0x02 }, { CCI_REG8(0x6cb5), 0xd9 }, { CCI_REG8(0x6cb6), 0x00 },
	{ CCI_REG8(0x6cb7), 0x02 }, { CCI_REG8(0x6cb9), 0xd9 }, { CCI_REG8(0x6cba), 0x00 },
	{ CCI_REG8(0x6cbb), 0x02 }, { CCI_REG8(0x6cbd), 0xd9 }, { CCI_REG8(0x6e3f), 0xde },
	{ CCI_REG8(0x6e47), 0xde }, { CCI_REG8(0x6e4f), 0xde }, { CCI_REG8(0x6e57), 0xde },
	{ CCI_REG8(0x6e5f), 0xde }, { CCI_REG8(0x6e67), 0xde }, { CCI_REG8(0x6eb3), 0xde },
	{ CCI_REG8(0x6eb7), 0xde }, { CCI_REG8(0x6ebb), 0xde }, { CCI_REG8(0x6ebf), 0xde },
	{ CCI_REG8(0x6ec3), 0xde }, { CCI_REG8(0x7476), 0x00 }, { CCI_REG8(0x7477), 0x00 },
	{ CCI_REG8(0x7478), 0x00 }, { CCI_REG8(0x7509), 0x00 }, { CCI_REG8(0x750b), 0x00 },
	{ CCI_REG8(0x7516), 0x01 }, { CCI_REG8(0x7524), 0x0c }, { CCI_REG8(0x7528), 0x02 },
	{ CCI_REG8(0x7530), 0x03 }, { CCI_REG8(0x7616), 0x0c }, { CCI_REG8(0x7619), 0x0c },
	{ CCI_REG8(0x761c), 0x0c }, { CCI_REG8(0x761d), 0x0c }, { CCI_REG8(0x761e), 0x0c },
	{ CCI_REG8(0x761f), 0x0c }, { CCI_REG8(0x7620), 0x00 }, { CCI_REG8(0x7623), 0x00 },
	{ CCI_REG8(0x7624), 0x00 }, { CCI_REG8(0x7625), 0x00 }, { CCI_REG8(0x7626), 0x00 },
	{ CCI_REG8(0x7627), 0x00 }, { CCI_REG8(0x7628), 0x00 }, { CCI_REG8(0x7629), 0x00 },
	{ CCI_REG8(0x762a), 0x00 }, { CCI_REG8(0x762b), 0x00 }, { CCI_REG8(0x762c), 0x00 },
	{ CCI_REG8(0x762d), 0x00 }, { CCI_REG8(0x762e), 0x00 }, { CCI_REG8(0x762f), 0x00 },
	{ CCI_REG8(0x7631), 0x07 }, { CCI_REG8(0x7632), 0x07 }, { CCI_REG8(0x7634), 0x07 },
	{ CCI_REG8(0x7635), 0x07 }, { CCI_REG8(0x76fc), 0x44 }, { CCI_REG8(0x76fd), 0x2a },
	{ CCI_REG8(0x76fe), 0x2c }, { CCI_REG8(0x76ff), 0x26 }, { CCI_REG8(0x7700), 0x43 },
	{ CCI_REG8(0x7701), 0x2a }, { CCI_REG8(0x7702), 0x2a }, { CCI_REG8(0x7703), 0x26 },
	{ CCI_REG8(0x7704), 0x2c }, { CCI_REG8(0x7705), 0x2a }, { CCI_REG8(0x7706), 0x2a },
	{ CCI_REG8(0x7707), 0x65 }, { CCI_REG8(0x7708), 0x44 }, { CCI_REG8(0x7709), 0x48 },
	{ CCI_REG8(0x770a), 0x40 }, { CCI_REG8(0x770b), 0x64 }, { CCI_REG8(0x770c), 0x44 },
	{ CCI_REG8(0x770d), 0x44 }, { CCI_REG8(0x770e), 0x40 }, { CCI_REG8(0x770f), 0x48 },
	{ CCI_REG8(0x7710), 0x44 }, { CCI_REG8(0x7711), 0x44 }, { CCI_REG8(0x7712), 0x45 },
	{ CCI_REG8(0x7713), 0x43 }, { CCI_REG8(0x7714), 0x47 }, { CCI_REG8(0x7715), 0x40 },
	{ CCI_REG8(0x7716), 0x42 }, { CCI_REG8(0x7717), 0x43 }, { CCI_REG8(0x7718), 0x43 },
	{ CCI_REG8(0x7719), 0x40 }, { CCI_REG8(0x771a), 0x47 }, { CCI_REG8(0x771b), 0x43 },
	{ CCI_REG8(0x771c), 0x43 }, { CCI_REG8(0x771d), 0x5d }, { CCI_REG8(0x771e), 0x43 },
	{ CCI_REG8(0x771f), 0x46 }, { CCI_REG8(0x7720), 0x40 }, { CCI_REG8(0x7721), 0x62 },
	{ CCI_REG8(0x7722), 0x43 }, { CCI_REG8(0x7723), 0x43 }, { CCI_REG8(0x7724), 0x40 },
	{ CCI_REG8(0x7725), 0x46 }, { CCI_REG8(0x7726), 0x43 }, { CCI_REG8(0x7727), 0x43 },
	{ CCI_REG8(0x7728), 0x41 }, { CCI_REG8(0x7729), 0x43 }, { CCI_REG8(0x772a), 0x3f },
	{ CCI_REG8(0x772b), 0x41 }, { CCI_REG8(0x772c), 0x41 }, { CCI_REG8(0x772d), 0x3f },
	{ CCI_REG8(0x772e), 0x43 }, { CCI_REG8(0x772f), 0x41 }, { CCI_REG8(0x7730), 0x41 },
	{ CCI_REG8(0x7731), 0x40 }, { CCI_REG8(0x7732), 0x42 }, { CCI_REG8(0x7733), 0x3f },
	{ CCI_REG8(0x7734), 0x40 }, { CCI_REG8(0x7735), 0x40 }, { CCI_REG8(0x7736), 0x3f },
	{ CCI_REG8(0x7737), 0x42 }, { CCI_REG8(0x7738), 0x40 }, { CCI_REG8(0x7739), 0x40 },
	{ CCI_REG8(0x773a), 0x40 }, { CCI_REG8(0x773b), 0x15 }, { CCI_REG8(0x773c), 0x16 },
	{ CCI_REG8(0x773d), 0x09 }, { CCI_REG8(0x773e), 0x3b }, { CCI_REG8(0x773f), 0x15 },
	{ CCI_REG8(0x7740), 0x15 }, { CCI_REG8(0x7741), 0x09 }, { CCI_REG8(0x7742), 0x16 },
	{ CCI_REG8(0x7743), 0x15 }, { CCI_REG8(0x7744), 0x15 }, { CCI_REG8(0x7745), 0x63 },
	{ CCI_REG8(0x7746), 0x2f }, { CCI_REG8(0x7747), 0x2f }, { CCI_REG8(0x7748), 0x19 },
	{ CCI_REG8(0x7749), 0x5d }, { CCI_REG8(0x774a), 0x2f }, { CCI_REG8(0x774b), 0x2f },
	{ CCI_REG8(0x774c), 0x19 }, { CCI_REG8(0x774d), 0x2f }, { CCI_REG8(0x774e), 0x2f },
	{ CCI_REG8(0x774f), 0x2f }, { CCI_REG8(0x7750), 0x45 }, { CCI_REG8(0x7751), 0x2f },
	{ CCI_REG8(0x7752), 0x2f }, { CCI_REG8(0x7753), 0x24 }, { CCI_REG8(0x7754), 0x43 },
	{ CCI_REG8(0x7755), 0x2f }, { CCI_REG8(0x7756), 0x2f }, { CCI_REG8(0x7757), 0x24 },
	{ CCI_REG8(0x7758), 0x2f }, { CCI_REG8(0x7759), 0x2f }, { CCI_REG8(0x775a), 0x2f },
	{ CCI_REG8(0x775b), 0x57 }, { CCI_REG8(0x775c), 0x39 }, { CCI_REG8(0x775d), 0x36 },
	{ CCI_REG8(0x775e), 0x32 }, { CCI_REG8(0x775f), 0x64 }, { CCI_REG8(0x7760), 0x39 },
	{ CCI_REG8(0x7761), 0x39 }, { CCI_REG8(0x7762), 0x32 }, { CCI_REG8(0x7763), 0x36 },
	{ CCI_REG8(0x7764), 0x39 }, { CCI_REG8(0x7765), 0x39 }, { CCI_REG8(0x7766), 0x3b },
	{ CCI_REG8(0x7767), 0x3b }, { CCI_REG8(0x7768), 0x3b }, { CCI_REG8(0x7769), 0x3b },
	{ CCI_REG8(0x776a), 0x3b }, { CCI_REG8(0x776b), 0x3b }, { CCI_REG8(0x776c), 0x3b },
	{ CCI_REG8(0x776d), 0x3b }, { CCI_REG8(0x776e), 0x3b }, { CCI_REG8(0x776f), 0x41 },
	{ CCI_REG8(0x7770), 0x40 }, { CCI_REG8(0x7771), 0x3f }, { CCI_REG8(0x7772), 0x41 },
	{ CCI_REG8(0x7773), 0x41 }, { CCI_REG8(0x7774), 0x3f }, { CCI_REG8(0x7775), 0x40 },
	{ CCI_REG8(0x7776), 0x41 }, { CCI_REG8(0x7777), 0x41 }, { CCI_REG8(0x7778), 0x0f },
	{ CCI_REG8(0x7779), 0x0a }, { CCI_REG8(0x777a), 0x0a }, { CCI_REG8(0x777b), 0x0a },
	{ CCI_REG8(0x777c), 0x0f }, { CCI_REG8(0x777d), 0x0a }, { CCI_REG8(0x777e), 0x0a },
	{ CCI_REG8(0x777f), 0x0a }, { CCI_REG8(0x7780), 0x0a }, { CCI_REG8(0x7781), 0x0a },
	{ CCI_REG8(0x7782), 0x0a }, { CCI_REG8(0x7783), 0x0f }, { CCI_REG8(0x7784), 0x0a },
	{ CCI_REG8(0x7785), 0x0a }, { CCI_REG8(0x7786), 0x0a }, { CCI_REG8(0x7787), 0x0f },
	{ CCI_REG8(0x7788), 0x0a }, { CCI_REG8(0x7789), 0x0a }, { CCI_REG8(0x778a), 0x0a },
	{ CCI_REG8(0x778b), 0x0a }, { CCI_REG8(0x778c), 0x0a }, { CCI_REG8(0x778d), 0x0a },
	{ CCI_REG8(0x778e), 0x14 }, { CCI_REG8(0x778f), 0x0a }, { CCI_REG8(0x7790), 0x0a },
	{ CCI_REG8(0x7791), 0x0a }, { CCI_REG8(0x7792), 0x0f }, { CCI_REG8(0x7793), 0x0a },
	{ CCI_REG8(0x7794), 0x0a }, { CCI_REG8(0x7795), 0x0a }, { CCI_REG8(0x7796), 0x0a },
	{ CCI_REG8(0x7797), 0x0a }, { CCI_REG8(0x7798), 0x0a }, { CCI_REG8(0x7799), 0x14 },
	{ CCI_REG8(0x779a), 0x0a }, { CCI_REG8(0x779b), 0x0a }, { CCI_REG8(0x779c), 0x0a },
	{ CCI_REG8(0x779d), 0x0f }, { CCI_REG8(0x779e), 0x0a }, { CCI_REG8(0x779f), 0x0a },
	{ CCI_REG8(0x77a0), 0x0a }, { CCI_REG8(0x77a1), 0x0a }, { CCI_REG8(0x77a2), 0x0a },
	{ CCI_REG8(0x77a3), 0x0a }, { CCI_REG8(0x77a4), 0x0a }, { CCI_REG8(0x77a5), 0x0a },
	{ CCI_REG8(0x77a6), 0x0a }, { CCI_REG8(0x77a7), 0x0a }, { CCI_REG8(0x77a8), 0x0a },
	{ CCI_REG8(0x77a9), 0x0a }, { CCI_REG8(0x77aa), 0x0a }, { CCI_REG8(0x77ab), 0x0a },
	{ CCI_REG8(0x77ac), 0x0a }, { CCI_REG8(0x77ad), 0x0b }, { CCI_REG8(0x77ae), 0x0a },
	{ CCI_REG8(0x77af), 0x0a }, { CCI_REG8(0x77b0), 0x0b }, { CCI_REG8(0x77b1), 0x0b },
	{ CCI_REG8(0x77b2), 0x0a }, { CCI_REG8(0x77b3), 0x0a }, { CCI_REG8(0x77b4), 0x0b },
	{ CCI_REG8(0x77b5), 0x0b }, { CCI_REG8(0x77b6), 0x01 }, { CCI_REG8(0x77b7), 0x01 },
	{ CCI_REG8(0x77b8), 0x01 }, { CCI_REG8(0x77b9), 0x01 }, { CCI_REG8(0x77ba), 0x01 },
	{ CCI_REG8(0x77bb), 0x01 }, { CCI_REG8(0x77bc), 0x01 }, { CCI_REG8(0x7814), 0x2a },
	{ CCI_REG8(0x7815), 0x01 }, { CCI_REG8(0x7816), 0x01 }, { CCI_REG8(0x7818), 0x2a },
	{ CCI_REG8(0x7819), 0x01 }, { CCI_REG8(0x781a), 0x01 }, { CCI_REG8(0x781c), 0x01 },
	{ CCI_REG8(0x781d), 0x01 }, { CCI_REG8(0x781e), 0x01 }, { CCI_REG8(0x781f), 0x2a },
	{ CCI_REG8(0x7820), 0x01 }, { CCI_REG8(0x7821), 0x01 }, { CCI_REG8(0x7823), 0x2a },
	{ CCI_REG8(0x7824), 0x01 }, { CCI_REG8(0x7825), 0x01 }, { CCI_REG8(0x7827), 0x01 },
	{ CCI_REG8(0x7828), 0x01 }, { CCI_REG8(0x7829), 0x01 }, { CCI_REG8(0x782a), 0x2a },
	{ CCI_REG8(0x782b), 0x0a }, { CCI_REG8(0x782c), 0x0a }, { CCI_REG8(0x782e), 0x2a },
	{ CCI_REG8(0x782f), 0x0a }, { CCI_REG8(0x7830), 0x0a }, { CCI_REG8(0x7832), 0x0a },
	{ CCI_REG8(0x7833), 0x0a }, { CCI_REG8(0x7834), 0x0a }, { CCI_REG8(0x7835), 0x2a },
	{ CCI_REG8(0x7836), 0x19 }, { CCI_REG8(0x7837), 0x19 }, { CCI_REG8(0x7838), 0x2a },
	{ CCI_REG8(0x7839), 0x2a }, { CCI_REG8(0x783a), 0x19 }, { CCI_REG8(0x783b), 0x19 },
	{ CCI_REG8(0x783c), 0x2a }, { CCI_REG8(0x783d), 0x19 }, { CCI_REG8(0x783e), 0x19 },
	{ CCI_REG8(0x783f), 0x19 }, { CCI_REG8(0x7840), 0x1d }, { CCI_REG8(0x7841), 0x1d },
	{ CCI_REG8(0x7842), 0x2a }, { CCI_REG8(0x7843), 0x1d }, { CCI_REG8(0x7844), 0x1d },
	{ CCI_REG8(0x7845), 0x2a }, { CCI_REG8(0x7846), 0x1d }, { CCI_REG8(0x7847), 0x1d },
	{ CCI_REG8(0x7848), 0x1d }, { CCI_REG8(0x7849), 0x2a }, { CCI_REG8(0x784a), 0x2a },
	{ CCI_REG8(0x784b), 0x2a }, { CCI_REG8(0x784c), 0x2a }, { CCI_REG8(0x784d), 0x2a },
	{ CCI_REG8(0x784e), 0x2a }, { CCI_REG8(0x784f), 0x2a }, { CCI_REG8(0x7850), 0x2a },
	{ CCI_REG8(0x7851), 0x2a }, { CCI_REG8(0x7853), 0x50 }, { CCI_REG8(0x7856), 0x50 },
	{ CCI_REG8(0x7857), 0x50 }, { CCI_REG8(0x785a), 0x50 }, { CCI_REG8(0x785b), 0x50 },
	{ CCI_REG8(0x785d), 0x50 }, { CCI_REG8(0x7860), 0x50 }, { CCI_REG8(0x7861), 0x50 },
	{ CCI_REG8(0x7864), 0x50 }, { CCI_REG8(0x7865), 0x50 }, { CCI_REG8(0x7867), 0x50 },
	{ CCI_REG8(0x786a), 0x50 }, { CCI_REG8(0x786b), 0x50 }, { CCI_REG8(0x7902), 0x15 },
	{ CCI_REG8(0x7904), 0x13 }, { CCI_REG8(0x7905), 0x15 }, { CCI_REG8(0x7908), 0x13 },
	{ CCI_REG8(0x7909), 0x08 }, { CCI_REG8(0x790b), 0x11 }, { CCI_REG8(0x790d), 0x0c },
	{ CCI_REG8(0x790e), 0x08 }, { CCI_REG8(0x790f), 0x08 }, { CCI_REG8(0x7912), 0x0b },
	{ CCI_REG8(0x7919), 0x06 }, { CCI_REG8(0x791e), 0x06 }, { CCI_REG8(0x791f), 0x06 },
	{ CCI_REG8(0x7929), 0x00 }, { CCI_REG8(0x792e), 0x00 }, { CCI_REG8(0x792f), 0x00 },
	{ CCI_REG8(0x7a2a), 0x19 }, { CCI_REG8(0x7a2b), 0xf1 }, { CCI_REG8(0x7a2c), 0x0f },
	{ CCI_REG8(0x7a48), 0x0f }, { CCI_REG8(0x7a49), 0x01 }, { CCI_REG8(0x7a4a), 0x03 },
	{ CCI_REG8(0x7a51), 0x09 }, { CCI_REG8(0x7a58), 0x0f }, { CCI_REG8(0x7a5d), 0x32 },
	{ CCI_REG8(0x7a63), 0x32 }, { CCI_REG8(0x7a6b), 0x3e }, { CCI_REG8(0x7a71), 0x3e },
	{ CCI_REG8(0x7aad), 0x99 }, { CCI_REG8(0x7ab3), 0x99 }, { CCI_REG8(0x7abb), 0xa5 },
	{ CCI_REG8(0x7ac1), 0xa5 }, { CCI_REG8(0x7afd), 0x66 }, { CCI_REG8(0x7b05), 0x72 },
	{ CCI_REG8(0x7b26), 0x12 }, { CCI_REG8(0x7b27), 0x12 }, { CCI_REG8(0x7b28), 0x12 },
	{ CCI_REG8(0x7b29), 0x12 }, { CCI_REG8(0x7b2a), 0x12 }, { CCI_REG8(0x7b2b), 0x12 },
	{ CCI_REG8(0x7b2c), 0x12 }, { CCI_REG8(0x7b2d), 0x12 }, { CCI_REG8(0x7b2e), 0x12 },
	{ CCI_REG8(0x7b2f), 0x12 }, { CCI_REG8(0x7b30), 0x12 }, { CCI_REG8(0x7b31), 0x12 },
	{ CCI_REG8(0x7b32), 0x12 }, { CCI_REG8(0x7b33), 0x12 }, { CCI_REG8(0x7b34), 0x12 },
	{ CCI_REG8(0x7b35), 0x12 }, { CCI_REG8(0x7b36), 0x12 }, { CCI_REG8(0x7b37), 0x12 },
	{ CCI_REG8(0x7b38), 0x12 }, { CCI_REG8(0x7b39), 0x12 }, { CCI_REG8(0x7b3a), 0x12 },
	{ CCI_REG8(0x7b3b), 0x12 }, { CCI_REG8(0x7b3c), 0x12 }, { CCI_REG8(0x7b3d), 0x12 },
	{ CCI_REG8(0x7b3e), 0x12 }, { CCI_REG8(0x7b3f), 0x12 }, { CCI_REG8(0x7b40), 0x12 },
	{ CCI_REG8(0x7b41), 0x12 }, { CCI_REG8(0x7b42), 0x12 }, { CCI_REG8(0x7b43), 0x12 },
	{ CCI_REG8(0x7b44), 0x12 }, { CCI_REG8(0x7b45), 0x12 }, { CCI_REG8(0x7b46), 0x12 },
	{ CCI_REG8(0x7b47), 0x12 }, { CCI_REG8(0x7b48), 0x12 }, { CCI_REG8(0x7b49), 0x12 },
	{ CCI_REG8(0x7b4a), 0x12 }, { CCI_REG8(0x7b4b), 0x12 }, { CCI_REG8(0x7b4c), 0x12 },
	{ CCI_REG8(0x7b4d), 0x12 }, { CCI_REG8(0x7c73), 0x0b }, { CCI_REG8(0x7c74), 0x0b },
	{ CCI_REG8(0x7c75), 0x0b }, { CCI_REG8(0x7c76), 0x0b }, { CCI_REG8(0x7c77), 0x0b },
	{ CCI_REG8(0x7c78), 0x0b }, { CCI_REG8(0x7c79), 0x0b }, { CCI_REG8(0x7c7c), 0x0b },
	{ CCI_REG8(0x7c7d), 0x0b }, { CCI_REG8(0x7c7e), 0x0b }, { CCI_REG8(0x7c7f), 0x0b },
	{ CCI_REG8(0x7c80), 0x0b }, { CCI_REG8(0x7c81), 0x0b }, { CCI_REG8(0x7c83), 0x0b },
	{ CCI_REG8(0x7c84), 0x0b }, { CCI_REG8(0x7c85), 0x0b }, { CCI_REG8(0x7c86), 0x0b },
	{ CCI_REG8(0x7c87), 0x0b }, { CCI_REG8(0x7c88), 0x0b }, { CCI_REG8(0x7ca5), 0x01 },
	{ CCI_REG8(0x7caa), 0x01 }, { CCI_REG8(0x7cb0), 0x01 }, { CCI_REG8(0x7cb5), 0x01 },
	{ CCI_REG8(0x7cbb), 0x01 }, { CCI_REG8(0x7cc0), 0x01 }, { CCI_REG8(0x7cd1), 0x01 },
	{ CCI_REG8(0x7cd6), 0x01 }, { CCI_REG8(0x7cdc), 0x01 }, { CCI_REG8(0x7ce1), 0x01 },
	{ CCI_REG8(0x7ce7), 0x01 }, { CCI_REG8(0x7cec), 0x01 }, { CCI_REG8(0x90b3), 0x80 },
	{ CCI_REG8(0x974a), 0x09 }, { CCI_REG8(0x974b), 0x08 }, { CCI_REG8(0x9752), 0x0e },
	{ CCI_REG8(0x9753), 0xb4 }, { CCI_REG8(0x975b), 0x0c }, { CCI_REG8(0x9762), 0x09 },
	{ CCI_REG8(0x9763), 0x08 }, { CCI_REG8(0x976a), 0x09 }, { CCI_REG8(0x976b), 0x08 },
	{ CCI_REG8(0x9772), 0x0f }, { CCI_REG8(0x9773), 0x7c }, { CCI_REG8(0x978a), 0x09 },
	{ CCI_REG8(0x978b), 0xe8 }, { CCI_REG8(0xdda9), 0x4e }, { CCI_REG8(0xde8d), 0x01 },
	{ CCI_REG8(0xe24e), 0x00 }, { CCI_REG8(0x7854), 0x50 }, { CCI_REG8(0x7859), 0x50 },
	{ CCI_REG8(0x785e), 0x50 }, { CCI_REG8(0x7863), 0x50 }, { CCI_REG8(0x7869), 0x50 },
	{ CCI_REG8(0x7a5e), 0x00 }, { CCI_REG8(0x7a5f), 0x32 }, { CCI_REG8(0x7a66), 0x00 },
	{ CCI_REG8(0x7a67), 0x32 }, { CCI_REG8(0x7a6c), 0x00 }, { CCI_REG8(0x7a6d), 0x3e },
	{ CCI_REG8(0x7a74), 0x00 }, { CCI_REG8(0x7a75), 0x3e }, { CCI_REG8(0x7aae), 0x00 },
	{ CCI_REG8(0x7aaf), 0x99 }, { CCI_REG8(0x7ab6), 0x00 }, { CCI_REG8(0x7ab7), 0x99 },
	{ CCI_REG8(0x7abc), 0x00 }, { CCI_REG8(0x7abd), 0xa5 }, { CCI_REG8(0x7ac4), 0x00 },
	{ CCI_REG8(0x7ac5), 0xa5 }, { CCI_REG8(0x7b00), 0x00 }, { CCI_REG8(0x7b01), 0x66 },
	{ CCI_REG8(0x7b08), 0x00 }, { CCI_REG8(0x7b09), 0x72 }, { CCI_REG8(0x7ca6), 0x01 },
	{ CCI_REG8(0x7ca9), 0x01 }, { CCI_REG8(0x7cac), 0x01 }, { CCI_REG8(0x7cad), 0x01 },
	{ CCI_REG8(0x7cae), 0x01 }, { CCI_REG8(0x7cb1), 0x01 }, { CCI_REG8(0x7cb4), 0x01 },
	{ CCI_REG8(0x7cb7), 0x01 }, { CCI_REG8(0x7cb8), 0x01 }, { CCI_REG8(0x7cb9), 0x01 },
	{ CCI_REG8(0x7cbc), 0x01 }, { CCI_REG8(0x7cbf), 0x01 }, { CCI_REG8(0x7cc2), 0x01 },
	{ CCI_REG8(0x7cc3), 0x01 }, { CCI_REG8(0x7cc4), 0x01 }, { CCI_REG8(0x7cd2), 0x01 },
	{ CCI_REG8(0x7cd5), 0x01 }, { CCI_REG8(0x7cd8), 0x01 }, { CCI_REG8(0x7cd9), 0x01 },
	{ CCI_REG8(0x7cda), 0x01 }, { CCI_REG8(0x7cdd), 0x01 }, { CCI_REG8(0x7ce0), 0x01 },
	{ CCI_REG8(0x7ce3), 0x01 }, { CCI_REG8(0x7ce4), 0x01 }, { CCI_REG8(0x7ce5), 0x01 },
	{ CCI_REG8(0x7ce8), 0x01 }, { CCI_REG8(0x7ceb), 0x01 }, { CCI_REG8(0x7cee), 0x01 },
	{ CCI_REG8(0x7cef), 0x01 }, { CCI_REG8(0x7cf0), 0x01 }, { CCI_REG8(0xab30), 0x00 },
	{ CCI_REG8(0xab31), 0x3c }, { CCI_REG8(0xab32), 0x00 }, { CCI_REG8(0xab33), 0x3c },
	{ CCI_REG8(0xab34), 0x00 }, { CCI_REG8(0xab35), 0x3c }, { CCI_REG8(0xae24), 0x01 },
	{ CCI_REG8(0xae25), 0x61 }, { CCI_REG8(0xae26), 0x01 }, { CCI_REG8(0xae27), 0xdf },
	{ CCI_REG8(0xae28), 0x02 }, { CCI_REG8(0xae29), 0xd0 }, { CCI_REG8(0xab55), 0x23 },
	{ CCI_REG8(0xab57), 0x23 }, { CCI_REG8(0xab59), 0x23 }, { CCI_REG8(0xab5b), 0x0a },
	{ CCI_REG8(0xab5d), 0x0a }, { CCI_REG8(0xab5f), 0x0a }, { CCI_REG8(0xab73), 0x23 },
	{ CCI_REG8(0xab75), 0x23 }, { CCI_REG8(0xab77), 0x23 }, { CCI_REG8(0xab79), 0x0a },
	{ CCI_REG8(0xab7b), 0x0a }, { CCI_REG8(0xab7d), 0x0a }, { CCI_REG8(0x0d08), 0x00 },
};

static const struct cci_reg_sequence imx882_mode_4096x3072_regs[] = {
	{ CCI_REG8(0x0112), 0x0a }, { CCI_REG8(0x0113), 0x0a }, { CCI_REG8(0x0114), 0x02 },
	{ CCI_REG8(0x0342), 0x1d }, { CCI_REG8(0x0343), 0x4c }, { CCI_REG8(0x3850), 0x00 },
	{ CCI_REG8(0x3851), 0xa4 }, { CCI_REG8(0x0340), 0x0f }, { CCI_REG8(0x0341), 0x30 },
	{ CCI_REG8(0x0344), 0x00 }, { CCI_REG8(0x0345), 0x00 }, { CCI_REG8(0x0346), 0x00 },
	{ CCI_REG8(0x0347), 0x00 }, { CCI_REG8(0x0348), 0x1f }, { CCI_REG8(0x0349), 0xff },
	{ CCI_REG8(0x034a), 0x17 }, { CCI_REG8(0x034b), 0xff }, { CCI_REG8(0x0900), 0x01 },
	{ CCI_REG8(0x0901), 0x22 }, { CCI_REG8(0x0902), 0x00 }, { CCI_REG8(0x3005), 0x02 },
	{ CCI_REG8(0x3006), 0x02 }, { CCI_REG8(0x3140), 0x0a }, { CCI_REG8(0x3144), 0x00 },
	{ CCI_REG8(0x3148), 0x04 }, { CCI_REG8(0x31c0), 0x41 }, { CCI_REG8(0x31c1), 0x41 },
	{ CCI_REG8(0x3205), 0x00 }, { CCI_REG8(0x323c), 0x01 }, { CCI_REG8(0x39ac), 0x01 },
	{ CCI_REG8(0x0408), 0x00 }, { CCI_REG8(0x0409), 0x00 }, { CCI_REG8(0x040a), 0x00 },
	{ CCI_REG8(0x040b), 0x00 }, { CCI_REG8(0x040c), 0x10 }, { CCI_REG8(0x040d), 0x00 },
	{ CCI_REG8(0x040e), 0x0c }, { CCI_REG8(0x040f), 0x00 }, { CCI_REG8(0x034c), 0x10 },
	{ CCI_REG8(0x034d), 0x00 }, { CCI_REG8(0x034e), 0x0c }, { CCI_REG8(0x034f), 0x00 },
	{ CCI_REG8(0x0301), 0x05 }, { CCI_REG8(0x0303), 0x02 }, { CCI_REG8(0x0305), 0x03 },
	{ CCI_REG8(0x0306), 0x01 }, { CCI_REG8(0x0307), 0x57 }, { CCI_REG8(0x030b), 0x02 },
	{ CCI_REG8(0x030d), 0x0c }, { CCI_REG8(0x030e), 0x04 }, { CCI_REG8(0x030f), 0xfc },
	{ CCI_REG8(0x3104), 0x01 }, { CCI_REG8(0x38a0), 0x00 }, { CCI_REG8(0x38a1), 0x14 },
	{ CCI_REG8(0x38a2), 0x00 }, { CCI_REG8(0x38a3), 0x20 }, { CCI_REG8(0x38a8), 0x00 },
	{ CCI_REG8(0x38a9), 0xe0 }, { CCI_REG8(0x38aa), 0x00 }, { CCI_REG8(0x38ab), 0xe8 },
	{ CCI_REG8(0x38b0), 0x03 }, { CCI_REG8(0x38b1), 0xff }, { CCI_REG8(0x38b4), 0x03 },
	{ CCI_REG8(0x38b5), 0xff }, { CCI_REG8(0x38b8), 0x03 }, { CCI_REG8(0x38b9), 0xff },
	{ CCI_REG8(0x38bc), 0x03 }, { CCI_REG8(0x38bd), 0xff }, { CCI_REG8(0x38d0), 0x08 },
	{ CCI_REG8(0x38d1), 0x78 }, { CCI_REG8(0x38d2), 0x01 }, { CCI_REG8(0x38d3), 0x38 },
	{ CCI_REG8(0x38d8), 0x14 }, { CCI_REG8(0x38e0), 0x04 }, { CCI_REG8(0x38e1), 0x56 },
	{ CCI_REG8(0x38e2), 0x04 }, { CCI_REG8(0x38e3), 0x56 }, { CCI_REG8(0x38e4), 0x04 },
	{ CCI_REG8(0x38e5), 0x56 }, { CCI_REG8(0x38e6), 0x04 }, { CCI_REG8(0x38e7), 0x56 },
	{ CCI_REG8(0x3b00), 0x07 }, { CCI_REG8(0x3b01), 0x1a }, { CCI_REG8(0x3b04), 0x07 },
	{ CCI_REG8(0x3b05), 0x91 }, { CCI_REG8(0x9c20), 0x3f }, { CCI_REG8(0x9c21), 0x00 },
	{ CCI_REG8(0x9c22), 0x19 }, { CCI_REG8(0x9c23), 0xf4 }, { CCI_REG8(0x9c24), 0x19 },
	{ CCI_REG8(0x9c25), 0xf0 }, { CCI_REG8(0x9c26), 0x00 }, { CCI_REG8(0x9c27), 0x00 },
	{ CCI_REG8(0x3c90), 0x00 }, { CCI_REG8(0x3c91), 0x55 }, { CCI_REG8(0x3c92), 0x00 },
	{ CCI_REG8(0x3c93), 0x55 }, { CCI_REG8(0x3c94), 0xaa }, { CCI_REG8(0x3c95), 0xff },
	{ CCI_REG8(0x3c96), 0xaa }, { CCI_REG8(0x3c97), 0xff }, { CCI_REG8(0x3c98), 0x00 },
	{ CCI_REG8(0x3c99), 0x55 }, { CCI_REG8(0x3c9a), 0x00 }, { CCI_REG8(0x3c9b), 0x55 },
	{ CCI_REG8(0x3c9c), 0xaa }, { CCI_REG8(0x3c9d), 0xff }, { CCI_REG8(0x3c9e), 0xaa },
	{ CCI_REG8(0x3c9f), 0xff }, { CCI_REG8(0x3c80), 0xfd }, { CCI_REG8(0x3c81), 0xfe },
	{ CCI_REG8(0x3c82), 0x04 }, { CCI_REG8(0x3c83), 0x04 }, { CCI_REG8(0x3c84), 0xfc },
	{ CCI_REG8(0x3c85), 0xfd }, { CCI_REG8(0x3c86), 0x01 }, { CCI_REG8(0x3c87), 0x01 },
	{ CCI_REG8(0x3c88), 0x04 }, { CCI_REG8(0x3c89), 0x01 }, { CCI_REG8(0x3c8a), 0xfe },
	{ CCI_REG8(0x3c8b), 0xfe }, { CCI_REG8(0x3c8c), 0x03 }, { CCI_REG8(0x3c8d), 0x03 },
	{ CCI_REG8(0x3c8e), 0xfd }, { CCI_REG8(0x3c8f), 0xfd }, { CCI_REG8(0x9bc8), 0x01 },
	{ CCI_REG8(0x3b40), 0x01 }, { CCI_REG8(0x3b49), 0x78 }, { CCI_REG8(0x0202), 0x03 },
	{ CCI_REG8(0x0203), 0xe8 }, { CCI_REG8(0x0204), 0x13 }, { CCI_REG8(0x0205), 0x34 },
	{ CCI_REG8(0x020e), 0x01 }, { CCI_REG8(0x020f), 0x00 }, { CCI_REG8(0x3103), 0x00 },
	{ CCI_REG8(0x3422), 0x01 }, { CCI_REG8(0x3423), 0xfc }, { CCI_REG8(0x30a4), 0x00 },
	{ CCI_REG8(0x30a6), 0x00 }, { CCI_REG8(0x30f2), 0x01 }, { CCI_REG8(0x30f3), 0x01 },
	{ CCI_REG8(0x30a5), 0x30 }, { CCI_REG8(0x30a7), 0x30 }, { CCI_REG8(0x30a2), 0x00 },
	{ CCI_REG8(0x30f1), 0x01 }, { CCI_REG8(0x30a3), 0x30 },
};

static const struct imx882_mode imx882_supported_modes[] = {
	{
		.width = 4096,
		.height = 3072,
		.hts = 7500,
		.vts = 3888,
		.reg_list = {
			.num_regs = ARRAY_SIZE(imx882_mode_4096x3072_regs),
			.regs = imx882_mode_4096x3072_regs,
		},
	},
};

static inline struct imx882 *to_imx882(struct v4l2_subdev *sd)
{
	return container_of(sd, struct imx882, sd);
}

static u32 imx882_get_mbus_code(struct imx882 *imx882)
{
	unsigned int index = 0;

	if (imx882->hflip && imx882->hflip->val)
		index |= BIT(0);
	if (imx882->vflip && imx882->vflip->val)
		index |= BIT(1);

	return imx882_mbus_codes[index];
}

static int imx882_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct imx882 *imx882 = container_of(ctrl->handler, struct imx882,
					     ctrl_handler);
	const struct imx882_mode *mode = imx882->mode;
	s64 exposure_max;
	u64 orientation;
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		exposure_max = mode->height + ctrl->val - IMX882_EXPOSURE_MARGIN;
		__v4l2_ctrl_modify_range(imx882->exposure,
					 imx882->exposure->minimum,
					 exposure_max,
					 imx882->exposure->step,
					 imx882->exposure->default_value);
	}

	if (!pm_runtime_get_if_active(imx882->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_ANALOGUE_GAIN:
		ret = cci_write(imx882->regmap, IMX882_REG_AGAIN,
				ctrl->val, NULL);
		break;
	case V4L2_CID_EXPOSURE:
		ret = cci_write(imx882->regmap, IMX882_REG_EXPOSURE,
				ctrl->val, NULL);
		break;
	case V4L2_CID_VBLANK:
		ret = cci_write(imx882->regmap, IMX882_REG_VTS,
				ctrl->val + mode->height, NULL);
		break;
	case V4L2_CID_HFLIP:
	case V4L2_CID_VFLIP:
		orientation = ((u64)imx882->hflip->val) |
			      ((u64)imx882->vflip->val << 1);
		ret = cci_update_bits(imx882->regmap, IMX882_REG_ORIENTATION,
				      IMX882_ORIENTATION_MASK, orientation,
				      NULL);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = cci_write(imx882->regmap, IMX882_REG_TEST_PATTERN,
				ctrl->val, NULL);
		break;
	default:
		dev_dbg(imx882->dev, "Unhandled control %d\n", ctrl->id);
		ret = -EINVAL;
		break;
	}

	pm_runtime_mark_last_busy(imx882->dev);
	pm_runtime_put_autosuspend(imx882->dev);

	return ret;
}

static const struct v4l2_ctrl_ops imx882_ctrl_ops = {
	.s_ctrl = imx882_set_ctrl,
};

static int imx882_init_controls(struct imx882 *imx882,
				struct v4l2_fwnode_device_properties *props)
{
	struct v4l2_ctrl_handler *ctrl_hdlr = &imx882->ctrl_handler;
	const struct imx882_mode *mode = imx882->mode;
	u64 vblank_def, exposure_max;
	int ret;

	ret = v4l2_ctrl_handler_init(ctrl_hdlr, 10);
	if (ret)
		return ret;

	imx882->link_freq = v4l2_ctrl_new_int_menu(ctrl_hdlr, &imx882_ctrl_ops,
						   V4L2_CID_LINK_FREQ,
						   ARRAY_SIZE(imx882_link_freq_menu) - 1,
						   0, imx882_link_freq_menu);
	if (imx882->link_freq)
		imx882->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	imx882->pixel_rate = v4l2_ctrl_new_std(ctrl_hdlr, &imx882_ctrl_ops,
					       V4L2_CID_PIXEL_RATE,
					       IMX882_PIXEL_RATE_4096,
					       IMX882_PIXEL_RATE_4096, 1,
					       IMX882_PIXEL_RATE_4096);

	imx882->hblank = v4l2_ctrl_new_std(ctrl_hdlr, &imx882_ctrl_ops,
					   V4L2_CID_HBLANK,
					   mode->hts - mode->width,
					   mode->hts - mode->width, 1,
					   mode->hts - mode->width);
	if (imx882->hblank)
		imx882->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	vblank_def = mode->vts - mode->height;
	imx882->vblank = v4l2_ctrl_new_std(ctrl_hdlr, &imx882_ctrl_ops,
					   V4L2_CID_VBLANK,
					   vblank_def,
					   IMX882_VTS_MAX - mode->height, 1,
					   vblank_def);

	exposure_max = mode->vts - IMX882_EXPOSURE_MARGIN;
	imx882->exposure = v4l2_ctrl_new_std(ctrl_hdlr, &imx882_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     IMX882_EXPOSURE_MIN, exposure_max,
					     IMX882_EXPOSURE_STEP,
					     IMX882_EXPOSURE_DEFAULT);

	v4l2_ctrl_new_std(ctrl_hdlr, &imx882_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  IMX882_AGAIN_MIN, IMX882_AGAIN_MAX,
			  IMX882_AGAIN_STEP, IMX882_AGAIN_DEFAULT);

	imx882->hflip = v4l2_ctrl_new_std(ctrl_hdlr, &imx882_ctrl_ops,
					  V4L2_CID_HFLIP, 0, 1, 1, 0);
	if (imx882->hflip)
		imx882->hflip->flags |= V4L2_CTRL_FLAG_MODIFY_LAYOUT;

	imx882->vflip = v4l2_ctrl_new_std(ctrl_hdlr, &imx882_ctrl_ops,
					  V4L2_CID_VFLIP, 0, 1, 1, 0);
	if (imx882->vflip)
		imx882->vflip->flags |= V4L2_CTRL_FLAG_MODIFY_LAYOUT;

	v4l2_ctrl_new_std_menu_items(ctrl_hdlr, &imx882_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(imx882_test_pattern_menu) - 1,
				     0, 0, imx882_test_pattern_menu);

	v4l2_ctrl_new_fwnode_properties(ctrl_hdlr, &imx882_ctrl_ops, props);

	if (ctrl_hdlr->error) {
		ret = ctrl_hdlr->error;
		dev_err(imx882->dev, "Failed to init controls: %d\n", ret);
		goto error;
	}

	imx882->sd.ctrl_handler = ctrl_hdlr;
	return 0;

error:
	v4l2_ctrl_handler_free(ctrl_hdlr);
	return ret;
}

static void imx882_update_pad_format(struct imx882 *imx882,
				     const struct imx882_mode *mode,
				     struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->code = imx882_get_mbus_code(imx882);
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_601;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int imx882_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *sd_state)
{
	struct imx882 *imx882 = to_imx882(sd);
	struct v4l2_mbus_framefmt *fmt;

	fmt = v4l2_subdev_state_get_format(sd_state, 0);
	imx882_update_pad_format(imx882, &imx882_supported_modes[0], fmt);

	return 0;
}

static int imx882_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	struct imx882 *imx882 = to_imx882(sd);

	if (code->index > 0)
		return -EINVAL;

	code->code = imx882_get_mbus_code(imx882);

	return 0;
}

static int imx882_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	struct imx882 *imx882 = to_imx882(sd);
	const struct imx882_mode *mode;

	if (fse->index >= ARRAY_SIZE(imx882_supported_modes))
		return -EINVAL;

	if (fse->code != imx882_get_mbus_code(imx882))
		return -EINVAL;

	mode = &imx882_supported_modes[fse->index];
	fse->min_width = mode->width;
	fse->max_width = mode->width;
	fse->min_height = mode->height;
	fse->max_height = mode->height;

	return 0;
}

static int imx882_set_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_format *fmt)
{
	struct imx882 *imx882 = to_imx882(sd);
	const struct imx882_mode *mode;
	struct v4l2_mbus_framefmt *format;
	u64 vblank_def, hblank, exposure_max;

	mode = v4l2_find_nearest_size(imx882_supported_modes,
				      ARRAY_SIZE(imx882_supported_modes),
				      width, height,
				      fmt->format.width, fmt->format.height);

	imx882_update_pad_format(imx882, mode, &fmt->format);

	format = v4l2_subdev_state_get_format(sd_state, 0);
	*format = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		return 0;

	imx882->mode = mode;

	vblank_def = mode->vts - mode->height;
	__v4l2_ctrl_modify_range(imx882->vblank, vblank_def,
				 IMX882_VTS_MAX - mode->height, 1, vblank_def);
	__v4l2_ctrl_s_ctrl(imx882->vblank, vblank_def);

	exposure_max = mode->vts - IMX882_EXPOSURE_MARGIN;
	__v4l2_ctrl_modify_range(imx882->exposure, IMX882_EXPOSURE_MIN,
				 exposure_max, IMX882_EXPOSURE_STEP,
				 IMX882_EXPOSURE_DEFAULT);
	__v4l2_ctrl_s_ctrl(imx882->exposure, IMX882_EXPOSURE_DEFAULT);

	hblank = mode->hts - mode->width;
	__v4l2_ctrl_modify_range(imx882->hblank, hblank, hblank, 1, hblank);

	return 0;
}

static int imx882_get_selection(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *sd_state,
				struct v4l2_subdev_selection *sel)
{
	switch (sel->target) {
	case V4L2_SEL_TGT_NATIVE_SIZE:
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_CROP:
	case V4L2_SEL_TGT_CROP_DEFAULT:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = IMX882_NATIVE_WIDTH;
		sel->r.height = IMX882_NATIVE_HEIGHT;
		return 0;
	}

	return -EINVAL;
}

static int imx882_start_streaming(struct imx882 *imx882)
{
	const struct imx882_mode *mode = imx882->mode;
	int ret;

	ret = cci_multi_reg_write(imx882->regmap, imx882_init_regs,
				  ARRAY_SIZE(imx882_init_regs), NULL);
	if (ret) {
		dev_err(imx882->dev, "Failed to write init sequence: %d\n", ret);
		return ret;
	}

	ret = cci_multi_reg_write(imx882->regmap, mode->reg_list.regs,
				  mode->reg_list.num_regs, NULL);
	if (ret) {
		dev_err(imx882->dev, "Failed to write mode registers: %d\n", ret);
		return ret;
	}

	ret = __v4l2_ctrl_handler_setup(&imx882->ctrl_handler);
	if (ret)
		return ret;

	return cci_write(imx882->regmap, IMX882_REG_MODE_SELECT,
			 IMX882_MODE_STREAMING, NULL);
}

static int imx882_stop_streaming(struct imx882 *imx882)
{
	int ret;

	ret = cci_write(imx882->regmap, IMX882_REG_MODE_SELECT,
			IMX882_MODE_STANDBY, NULL);
	if (ret)
		dev_err(imx882->dev, "Failed to stop streaming: %d\n", ret);

	fsleep(10000);

	return ret;
}

static int imx882_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct imx882 *imx882 = to_imx882(sd);
	struct v4l2_subdev_state *sd_state;
	int ret = 0;

	sd_state = v4l2_subdev_lock_and_get_active_state(sd);

	if (imx882->streaming == enable)
		goto unlock;

	if (enable) {
		ret = pm_runtime_resume_and_get(imx882->dev);
		if (ret < 0)
			goto unlock;

		ret = imx882_start_streaming(imx882);
		if (ret) {
			pm_runtime_mark_last_busy(imx882->dev);
			pm_runtime_put_autosuspend(imx882->dev);
			goto unlock;
		}
	} else {
		imx882_stop_streaming(imx882);
		pm_runtime_mark_last_busy(imx882->dev);
		pm_runtime_put_autosuspend(imx882->dev);
	}

	imx882->streaming = enable;
	__v4l2_ctrl_grab(imx882->hflip, enable);
	__v4l2_ctrl_grab(imx882->vflip, enable);

unlock:
	v4l2_subdev_unlock_state(sd_state);
	return ret;
}

static int imx882_identify_module(struct imx882 *imx882)
{
	u64 chip_id;
	int ret;

	ret = cci_read(imx882->regmap, IMX882_REG_CHIP_ID, &chip_id, NULL);
	if (ret) {
		dev_err(imx882->dev, "Failed to read chip ID: %d\n", ret);
		return ret;
	}

	if (chip_id != IMX882_CHIP_ID_8202 && chip_id != IMX882_CHIP_ID_0882) {
		dev_err(imx882->dev, "Chip ID mismatch: got 0x%04llx\n",
			chip_id);
		return -ENODEV;
	}

	dev_info(imx882->dev, "IMX882 sensor probed (chip_id 0x%04llx)\n",
		 chip_id);
	return 0;
}

static int imx882_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx882 *imx882 = to_imx882(sd);
	int ret;

	/* Allow WL28681 LDO rails to bleed down between power cycles. */
	if (imx882->power_off_ts) {
		s64 off_ms = ktime_ms_delta(ktime_get(), imx882->power_off_ts);

		if (off_ms >= 0 && off_ms < 300)
			msleep(300 - off_ms);
	}

	if (imx882->vddd) {
		ret = regulator_enable(imx882->vddd);
		if (ret)
			return ret;
		fsleep(1000);
	}

	if (imx882->vdda) {
		ret = regulator_enable(imx882->vdda);
		if (ret)
			goto disable_vddd;
	}

	if (imx882->vddio) {
		ret = regulator_enable(imx882->vddio);
		if (ret)
			goto disable_vdda;
	}

	ret = clk_prepare_enable(imx882->mclk);
	if (ret)
		goto disable_vddio;

	/* Ensure supplies and MCLK settle before releasing XCLR. */
	fsleep(2000);
	gpiod_set_value_cansleep(imx882->reset_gpio, 0);
	fsleep(12000);

	return 0;

disable_vddio:
	if (imx882->vddio)
		regulator_disable(imx882->vddio);
disable_vdda:
	if (imx882->vdda)
		regulator_disable(imx882->vdda);
disable_vddd:
	if (imx882->vddd)
		regulator_disable(imx882->vddd);
	return ret;
}

static int imx882_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx882 *imx882 = to_imx882(sd);

	gpiod_set_value_cansleep(imx882->reset_gpio, 1);
	fsleep(1000);
	clk_disable_unprepare(imx882->mclk);

	if (imx882->vddio)
		regulator_disable(imx882->vddio);
	if (imx882->vdda)
		regulator_disable(imx882->vdda);
	if (imx882->vddd)
		regulator_disable(imx882->vddd);

	imx882->power_off_ts = ktime_get();

	return 0;
}

static int imx882_check_hwcfg(struct imx882 *imx882)
{
	struct fwnode_handle *endpoint;
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_UNKNOWN,
	};
	unsigned long link_freq_bitmap;
	u32 mclk_freq;
	int ret;

	imx882->mclk = devm_v4l2_sensor_clk_get(imx882->dev, NULL);
	if (IS_ERR(imx882->mclk))
		return dev_err_probe(imx882->dev, PTR_ERR(imx882->mclk),
				     "Failed to get mclk\n");

	ret = clk_set_rate(imx882->mclk, IMX882_EXT_CLK);
	if (ret)
		return dev_err_probe(imx882->dev, ret,
				     "Failed to set mclk rate\n");

	mclk_freq = clk_get_rate(imx882->mclk);
	if (mclk_freq != IMX882_EXT_CLK) {
		dev_err(imx882->dev, "Unsupported mclk frequency %u\n",
			mclk_freq);
		return -EINVAL;
	}

	imx882->reset_gpio = devm_gpiod_get(imx882->dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(imx882->reset_gpio))
		return dev_err_probe(imx882->dev, PTR_ERR(imx882->reset_gpio),
				     "Failed to get reset GPIO\n");

	imx882->vdda = devm_regulator_get_optional(imx882->dev, "avdd");
	if (IS_ERR(imx882->vdda)) {
		ret = PTR_ERR(imx882->vdda);
		if (ret != -ENODEV)
			return dev_err_probe(imx882->dev, ret,
					     "Failed to get avdd\n");
		imx882->vdda = NULL;
	}

	imx882->vddd = devm_regulator_get_optional(imx882->dev, "dvdd");
	if (IS_ERR(imx882->vddd)) {
		ret = PTR_ERR(imx882->vddd);
		if (ret != -ENODEV)
			return dev_err_probe(imx882->dev, ret,
					     "Failed to get dvdd\n");
		imx882->vddd = NULL;
	}

	imx882->vddio = devm_regulator_get_optional(imx882->dev, "dovdd");
	if (IS_ERR(imx882->vddio)) {
		ret = PTR_ERR(imx882->vddio);
		if (ret != -ENODEV)
			return dev_err_probe(imx882->dev, ret,
					     "Failed to get dovdd\n");
		imx882->vddio = NULL;
	}

	endpoint = fwnode_graph_get_next_endpoint(dev_fwnode(imx882->dev), NULL);
	if (!endpoint)
		return dev_err_probe(imx882->dev, -EINVAL,
				     "Endpoint node not found\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(endpoint, &bus_cfg);
	fwnode_handle_put(endpoint);
	if (ret)
		return dev_err_probe(imx882->dev, ret,
				     "Failed to parse endpoint\n");

	if (bus_cfg.bus_type == V4L2_MBUS_CSI2_CPHY) {
		if (bus_cfg.bus.mipi_csi2.num_data_lanes != 3) {
			dev_err(imx882->dev, "Unsupported C-PHY trios %u\n",
				bus_cfg.bus.mipi_csi2.num_data_lanes);
			ret = -EINVAL;
			goto out_free_ep;
		}
	} else if (bus_cfg.bus_type == V4L2_MBUS_CSI2_DPHY) {
		if (bus_cfg.bus.mipi_csi2.num_data_lanes != 4) {
			dev_err(imx882->dev, "Unsupported D-PHY lanes %u\n",
				bus_cfg.bus.mipi_csi2.num_data_lanes);
			ret = -EINVAL;
			goto out_free_ep;
		}
	} else {
		dev_err(imx882->dev, "Unsupported bus type %d\n",
			bus_cfg.bus_type);
		ret = -EINVAL;
		goto out_free_ep;
	}

	ret = v4l2_link_freq_to_bitmap(imx882->dev, bus_cfg.link_frequencies,
				       bus_cfg.nr_of_link_frequencies,
				       imx882_link_freq_menu,
				       ARRAY_SIZE(imx882_link_freq_menu),
				       &link_freq_bitmap);
	if (ret)
		dev_err(imx882->dev, "Unsupported link frequencies\n");

out_free_ep:
	v4l2_fwnode_endpoint_free(&bus_cfg);
	return ret;
}

static const struct v4l2_subdev_video_ops imx882_video_ops = {
	.s_stream = imx882_set_stream,
};

static const struct v4l2_subdev_pad_ops imx882_pad_ops = {
	.enum_mbus_code = imx882_enum_mbus_code,
	.enum_frame_size = imx882_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = imx882_set_pad_format,
	.get_selection = imx882_get_selection,
};

static const struct v4l2_subdev_core_ops imx882_core_ops = {
	.subscribe_event = v4l2_ctrl_subdev_subscribe_event,
	.unsubscribe_event = v4l2_event_subdev_unsubscribe,
};

static const struct v4l2_subdev_ops imx882_subdev_ops = {
	.core = &imx882_core_ops,
	.video = &imx882_video_ops,
	.pad = &imx882_pad_ops,
};

static const struct v4l2_subdev_internal_ops imx882_internal_ops = {
	.init_state = imx882_init_state,
};

static const struct media_entity_operations imx882_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static int imx882_probe(struct i2c_client *client)
{
	struct v4l2_fwnode_device_properties props;
	struct imx882 *imx882;
	int ret;

	imx882 = devm_kzalloc(&client->dev, sizeof(*imx882), GFP_KERNEL);
	if (!imx882)
		return -ENOMEM;

	imx882->dev = &client->dev;
	imx882->mode = &imx882_supported_modes[0];

	imx882->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(imx882->regmap))
		return dev_err_probe(imx882->dev, PTR_ERR(imx882->regmap),
				     "Failed to init CCI regmap\n");

	ret = imx882_check_hwcfg(imx882);
	if (ret)
		return ret;

	ret = v4l2_fwnode_device_parse(imx882->dev, &props);
	if (ret)
		return ret;

	v4l2_i2c_subdev_init(&imx882->sd, client, &imx882_subdev_ops);
	imx882->sd.internal_ops = &imx882_internal_ops;
	imx882->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE |
			    V4L2_SUBDEV_FL_HAS_EVENTS;
	imx882->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	imx882->sd.entity.ops = &imx882_entity_ops;

	imx882->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&imx882->sd.entity, 1, &imx882->pad);
	if (ret)
		return ret;

	ret = imx882_init_controls(imx882, &props);
	if (ret)
		goto error_media_entity;

	imx882->sd.state_lock = imx882->ctrl_handler.lock;
	ret = v4l2_subdev_init_finalize(&imx882->sd);
	if (ret)
		goto error_ctrl_handler;

	ret = imx882_power_on(imx882->dev);
	if (ret)
		goto error_subdev;

	ret = imx882_identify_module(imx882);
	if (ret)
		goto error_power_off;

	pm_runtime_set_active(imx882->dev);
	pm_runtime_enable(imx882->dev);

	ret = v4l2_async_register_subdev_sensor(&imx882->sd);
	if (ret)
		goto error_pm_runtime;

	pm_runtime_set_autosuspend_delay(imx882->dev, 1000);
	pm_runtime_use_autosuspend(imx882->dev);
	pm_runtime_mark_last_busy(imx882->dev);
	pm_runtime_idle(imx882->dev);

	return 0;

error_pm_runtime:
	pm_runtime_disable(imx882->dev);
	pm_runtime_set_suspended(imx882->dev);
error_power_off:
	imx882_power_off(imx882->dev);
error_subdev:
	v4l2_subdev_cleanup(&imx882->sd);
error_ctrl_handler:
	v4l2_ctrl_handler_free(&imx882->ctrl_handler);
error_media_entity:
	media_entity_cleanup(&imx882->sd.entity);
	return ret;
}

static void imx882_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct imx882 *imx882 = to_imx882(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&imx882->ctrl_handler);

	pm_runtime_disable(imx882->dev);
	if (!pm_runtime_status_suspended(imx882->dev))
		imx882_power_off(imx882->dev);
	pm_runtime_set_suspended(imx882->dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(imx882_pm_ops, imx882_power_off,
				 imx882_power_on, NULL);

static const struct of_device_id imx882_dt_ids[] = {
	{ .compatible = "sony,imx882" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, imx882_dt_ids);

static struct i2c_driver imx882_i2c_driver = {
	.driver = {
		.name = "imx882",
		.pm = pm_ptr(&imx882_pm_ops),
		.of_match_table = imx882_dt_ids,
	},
	.probe = imx882_probe,
	.remove = imx882_remove,
};

module_i2c_driver(imx882_i2c_driver);

MODULE_DESCRIPTION("Sony IMX882 camera sensor driver");
MODULE_LICENSE("GPL");
