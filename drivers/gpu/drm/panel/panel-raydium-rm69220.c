// SPDX-License-Identifier: GPL-2.0-only
/*
 * Raydium RM69220 BOE 1080x2392 120Hz AMOLED DSI video-mode panel driver
 * for Nothing Phone (3a) Pro (A059P / mb003).
 *
 * Panel parameters and DCS initialization sequence sourced from stock
 * DTBO entry 65 (qcom,mdss_dsi_rm69220_fhd_plus_120hz_vid_boe).
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

struct rm69220_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct regulator_bulk_data supplies[3];
	struct gpio_desc *reset_gpio;
	bool prepared;
};

struct rm69220_cmd_pair {
	u8 cmd;
	u8 val;
};

static inline struct rm69220_panel *to_rm69220_panel(struct drm_panel *panel)
{
	return container_of(panel, struct rm69220_panel, panel);
}

static void rm69220_reset(struct rm69220_panel *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(1000, 1500);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(1000, 1500);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(32000, 33000);
}

static const struct rm69220_cmd_pair rm69220_init_cmds[] = {
	{ 0xfe, 0x76 }, { 0x9a, 0x10 }, { 0x9b, 0x00 },
	{ 0xfe, 0x77 }, { 0x9a, 0x10 }, { 0x9b, 0x00 },
	{ 0xfe, 0x78 }, { 0x9a, 0x10 }, { 0x9b, 0x00 },
	{ 0xfe, 0x79 }, { 0x9a, 0xf0 }, { 0x9b, 0x00 },
	{ 0xfe, 0x74 }, { 0x1a, 0xe0 }, { 0x1b, 0x00 },
	{ 0xfe, 0x40 }, { 0xa9, 0x68 }, { 0xab, 0x22 },
	{ 0xfe, 0x40 }, { 0xc0, 0xa6 }, { 0xbf, 0x87 },
	{ 0xfe, 0x82 }, { 0x00, 0x90 },
	{ 0xfe, 0xd4 }, { 0x61, 0x08 }, { 0xa2, 0x04 },
	{ 0xfe, 0x00 }, { 0xfa, 0x01 },
	/* Page 0xd2: internal DSC 1.2 PPS (1080x2392, 540x13 slices, 10bpc, 8bpp) */
	{ 0xfe, 0xd2 }, { 0x97, 0x08 }, { 0x36, 0x11 },
	{ 0x39, 0xab }, { 0x3a, 0x30 }, { 0x3b, 0x80 }, { 0x3d, 0x09 },
	{ 0x3f, 0x58 }, { 0x40, 0x04 }, { 0x41, 0x38 }, { 0x42, 0x00 },
	{ 0x43, 0x0d }, { 0x44, 0x02 }, { 0x45, 0x1c }, { 0x46, 0x02 },
	{ 0x47, 0x1c }, { 0x48, 0x02 }, { 0x49, 0x00 }, { 0x4a, 0x02 },
	{ 0x4b, 0x0e }, { 0x4d, 0x20 }, { 0x4e, 0x01 }, { 0x4f, 0x39 },
	{ 0x50, 0x00 }, { 0x51, 0x07 }, { 0x53, 0x0c }, { 0x54, 0x08 },
	{ 0x55, 0x00 }, { 0x56, 0x07 }, { 0x58, 0xd3 }, { 0x59, 0x18 },
	{ 0x5a, 0x00 }, { 0x5b, 0x10 }, { 0x5c, 0xf0 }, { 0x5d, 0x07 },
	{ 0x5e, 0x10 }, { 0x5f, 0x20 }, { 0x60, 0x00 }, { 0x61, 0x06 },
	{ 0x62, 0x0f }, { 0x63, 0x0f }, { 0x64, 0x33 }, { 0x65, 0x0e },
	{ 0x66, 0x1c }, { 0x67, 0x2a }, { 0x68, 0x38 }, { 0x69, 0x46 },
	{ 0x6a, 0x54 }, { 0x6b, 0x62 }, { 0x6c, 0x69 }, { 0x6d, 0x70 },
	{ 0x6e, 0x77 }, { 0x6f, 0x79 }, { 0x70, 0x7b }, { 0x71, 0x7d },
	{ 0x72, 0x7e }, { 0x73, 0x01 }, { 0x74, 0x02 }, { 0x75, 0x22 },
	{ 0x76, 0x00 }, { 0x77, 0x2a }, { 0x78, 0x40 }, { 0x79, 0x2a },
	{ 0x7a, 0xbe }, { 0x7b, 0x3a }, { 0x7c, 0xfc }, { 0x7d, 0x3a },
	{ 0x7e, 0xfa }, { 0x7f, 0x3a }, { 0x80, 0xf8 }, { 0x81, 0x3b },
	{ 0x82, 0x38 }, { 0x83, 0x3b }, { 0x84, 0x78 }, { 0x85, 0x3b },
	{ 0x86, 0xb6 }, { 0x87, 0x4b }, { 0x88, 0xf6 }, { 0x89, 0x4c },
	{ 0x8a, 0x34 }, { 0x8b, 0x4c }, { 0x8c, 0x74 }, { 0x8d, 0x5c },
	{ 0x8e, 0x74 }, { 0x8f, 0x8c }, { 0x90, 0xf4 }, { 0x91, 0x00 },
	{ 0x92, 0x00 }, { 0x93, 0x00 }, { 0x94, 0x00 }, { 0x95, 0x00 },
	{ 0x96, 0x00 },
	{ 0xfe, 0xa0 }, { 0x66, 0x06 },
	{ 0xfe, 0x49 }, { 0x87, 0x00 }, { 0x3f, 0x00 },
	{ 0xfe, 0xa0 }, { 0x04, 0x07 }, { 0x4b, 0x40 }, { 0x4d, 0x40 },
	{ 0xfe, 0xa1 }, { 0x58, 0x67 }, { 0x75, 0xa7 },
	{ 0xfe, 0x00 }, { 0x2f, 0x00 },
	{ 0xfe, 0x00 }, { 0xfa, 0x01 }, { 0xc1, 0x03 }, { 0xc2, 0x03 },
	{ 0x35, 0x00 },
};

static int rm69220_on(struct rm69220_panel *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	size_t i;

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	for (i = 0; i < ARRAY_SIZE(rm69220_init_cmds); i++) {
		const u8 msg[2] = {
			rm69220_init_cmds[i].cmd,
			rm69220_init_cmds[i].val,
		};
		mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, msg, sizeof(msg));
	}

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
				     0x0d, 0xbb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfe, 0x00);
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 80);
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 10);

	return dsi_ctx.accum_err;
}

static int rm69220_prepare(struct drm_panel *panel)
{
	struct rm69220_panel *ctx = to_rm69220_panel(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to enable regulators: %d\n", ret);
		return ret;
	}

	usleep_range(2000, 3000);
	rm69220_reset(ctx);

	ret = rm69220_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		return ret;
	}

	ctx->prepared = true;

	return 0;
}

static int rm69220_disable(struct drm_panel *panel)
{
	struct rm69220_panel *ctx = to_rm69220_panel(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	ctx->dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 100);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 100);

	return dsi_ctx.accum_err;
}

static int rm69220_unprepare(struct drm_panel *panel)
{
	struct rm69220_panel *ctx = to_rm69220_panel(panel);

	ctx->prepared = false;
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);

	return 0;
}

static const struct drm_display_mode rm69220_mode = {
	.clock = (1080 + 36 + 4 + 36) * (2392 + 72 + 4 + 52) * 120 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 36,
	.hsync_end = 1080 + 36 + 4,
	.htotal = 1080 + 36 + 4 + 36,
	.vdisplay = 2392,
	.vsync_start = 2392 + 72,
	.vsync_end = 2392 + 72 + 4,
	.vtotal = 2392 + 72 + 4 + 52,
	.width_mm = 71,
	.height_mm = 157,
};

static int rm69220_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &rm69220_mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);

	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	connector->display_info.width_mm = mode->width_mm;
	connector->display_info.height_mm = mode->height_mm;
	drm_mode_probed_add(connector, mode);

	return 1;
}

static const struct drm_panel_funcs rm69220_panel_funcs = {
	.prepare = rm69220_prepare,
	.unprepare = rm69220_unprepare,
	.disable = rm69220_disable,
	.get_modes = rm69220_get_modes,
};

static int rm69220_bl_update_status(struct backlight_device *bl)
{
	struct rm69220_panel *ctx = bl_get_data(bl);
	struct mipi_dsi_device *dsi = ctx->dsi;
	u16 brightness = backlight_get_brightness(bl);
	int ret;

	if (!ctx->prepared)
		return 0;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return ret < 0 ? ret : 0;
}

static int rm69220_bl_get_brightness(struct backlight_device *bl)
{
	struct rm69220_panel *ctx = bl_get_data(bl);
	struct mipi_dsi_device *dsi = ctx->dsi;
	u16 brightness;
	int ret;

	if (!ctx->prepared)
		return bl->props.brightness;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_get_display_brightness_large(dsi, &brightness);
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return ret < 0 ? ret : brightness;
}

static const struct backlight_ops rm69220_bl_ops = {
	.update_status = rm69220_bl_update_status,
	.get_brightness = rm69220_bl_get_brightness,
};

static struct backlight_device *
rm69220_create_backlight(struct rm69220_panel *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 3515,
		.max_brightness = 4095,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, ctx,
					      &rm69220_bl_ops, &props);
}

static ssize_t panel_state_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct rm69220_panel *ctx = dev_get_drvdata(dev);
	struct mipi_dsi_device *dsi = ctx->dsi;
	u8 pmode = 0;
	u16 dbv = 0;
	int ret_pm, ret_dbv;

	if (!ctx->prepared)
		return sysfs_emit(buf, "prepared=0\n");

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	ret_pm = mipi_dsi_dcs_get_power_mode(dsi, &pmode);
	ret_dbv = mipi_dsi_dcs_get_display_brightness_large(dsi, &dbv);
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return sysfs_emit(buf, "prepared=1 power_mode=%#x (rc=%d) dbv=%#x (rc=%d)\n",
			  pmode, ret_pm, dbv, ret_dbv);
}
static DEVICE_ATTR_RO(panel_state);

static struct attribute *rm69220_attrs[] = {
	&dev_attr_panel_state.attr,
	NULL,
};

static const struct attribute_group rm69220_group = {
	.attrs = rm69220_attrs,
};

static int rm69220_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct rm69220_panel *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct rm69220_panel, panel,
				   &rm69220_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->supplies[0].supply = "vddio";
	ctx->supplies[1].supply = "vddic";
	ctx->supplies[2].supply = "vci";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies),
				      ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB101010;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO |
			  MIPI_DSI_MODE_NO_EOT_PACKET |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS |
			  MIPI_DSI_MODE_LPM |
			  MIPI_DSI_MODE_DSC_ALL_SLICES_IN_PKT;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = rm69220_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	dsi->dsc = &ctx->dsc;
	ctx->dsc.dsc_version_major = 1;
	ctx->dsc.dsc_version_minor = 2;
	ctx->dsc.slice_height = 13;
	ctx->dsc.slice_width = 540;
	ctx->dsc.slice_count = 1080 / ctx->dsc.slice_width;
	ctx->dsc.bits_per_component = 10;
	ctx->dsc.bits_per_pixel = 8 << 4;
	ctx->dsc.block_pred_enable = true;
	ctx->dsc.first_line_bpg_offset = 12;

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		dev_err(dev, "Failed to attach to DSI host: %d\n", ret);
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	ret = devm_device_add_group(dev, &rm69220_group);
	if (ret)
		dev_warn(dev, "Failed to add sysfs group: %d\n", ret);

	return 0;
}

static void rm69220_remove(struct mipi_dsi_device *dsi)
{
	struct rm69220_panel *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id rm69220_of_match[] = {
	{ .compatible = "nothing,asteroids-pro-rm69220" },
	{ .compatible = "raydium,rm69220" },
	{ }
};
MODULE_DEVICE_TABLE(of, rm69220_of_match);

static struct mipi_dsi_driver rm69220_driver = {
	.probe = rm69220_probe,
	.remove = rm69220_remove,
	.driver = {
		.name = "panel-raydium-rm69220",
		.of_match_table = rm69220_of_match,
	},
};
module_mipi_dsi_driver(rm69220_driver);

MODULE_DESCRIPTION("Raydium RM69220 BOE 1080x2392 120Hz AMOLED DSI panel driver");
MODULE_LICENSE("GPL");
