// SPDX-License-Identifier: GPL-2.0-only
/*
 * FocalTech FTS SPI touchscreen driver (e.g. FT5662).
 *
 * Copyright (C) 2026 Omnipha
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>

#define FTS_SPI_WRITE_FLAG		0x00
#define FTS_SPI_READ_FLAG		0xA0
#define FTS_SPI_BUSY_MASK		0xA0
#define FTS_SPI_WRITE_HDR_LEN		4
#define FTS_SPI_DUMMY_LEN		3
#define FTS_SPI_CRC_LEN			2
#define FTS_SPI_RETRY_COUNT		20
#define FTS_SPI_BUF_SIZE		256

#define FTS_REG_TOUCH_DATA		0x01
#define FTS_REG_CHIP_ID_EXT		0x90
#define FTS_REG_CHIP_ID			0xA3
#define FTS_REG_FW_VER			0xA6

#define FTS_CMD_UNLOCK_H		0x55
#define FTS_CMD_UNLOCK_L		0xAA

#define FTS_HID2STD_B0			0xEB
#define FTS_HID2STD_B1			0xAA
#define FTS_HID2STD_REQ_B2		0x09
#define FTS_HID2STD_ACK_B2		0x08

#define FTS_SPI_INIT_READ_LEN		21
#define FTS_MAX_POINTS			10
#define FTS_PNT_BUF_SIZE		(FTS_MAX_POINTS * 8 + 4)

#define FTS_POINT_FMT_STD		0x00
#define FTS_POINT_FMT_PV2		0x02
#define FTS_POINT_FMT_GESTURE		0x0E

#define FTS_EVENT_DOWN			0x00
#define FTS_EVENT_UP			0x01
#define FTS_EVENT_CONTACT		0x02

#define FTS_DEFAULT_MAX_X		1080
#define FTS_DEFAULT_MAX_Y		2392
#define FTS_DEFAULT_PRESSURE		63
#define FTS_DEFAULT_TOUCH_MAJOR		9

struct fts_fts_ts {
	struct spi_device *spi;
	struct input_dev *input;
	struct touchscreen_properties prop;
	struct gpio_desc *reset_gpio;
	struct regulator *vddio;
	struct regulator *vci;
	struct mutex bus_lock;
	u8 *tx_buf;
	u8 *rx_buf;
	u8 *pnt_buf;
	u32 max_touches;
	u16 active_slots;
	bool vci_enabled;
	bool vddio_enabled;
	bool irq_disabled;
};

static u16 fts_crc16_ccitt_lsb(const u8 *data, size_t len)
{
	u16 crc = 0xffff;
	size_t i;
	int bit;

	for (i = 0; i < len; i++) {
		crc ^= data[i];
		for (bit = 0; bit < 8; bit++) {
			if (crc & 1)
				crc = (crc >> 1) ^ 0x8408;
			else
				crc >>= 1;
		}
	}

	return crc;
}

static int fts_spi_sync_buf(struct fts_fts_ts *ts, size_t len)
{
	struct spi_transfer xfer = {
		.tx_buf = ts->tx_buf,
		.rx_buf = ts->rx_buf,
		.len = len,
	};

	return spi_sync_transfer(ts->spi, &xfer, 1);
}

static int fts_spi_write(struct fts_fts_ts *ts, const u8 *buf, size_t len)
{
	size_t datalen;
	size_t xfer_len;
	int attempt;
	int ret;

	if (!len || len > FTS_SPI_BUF_SIZE - FTS_SPI_WRITE_HDR_LEN - FTS_SPI_DUMMY_LEN)
		return -EINVAL;

	datalen = len - 1;
	xfer_len = datalen ? (FTS_SPI_WRITE_HDR_LEN + FTS_SPI_DUMMY_LEN + datalen)
			   : FTS_SPI_WRITE_HDR_LEN;

	mutex_lock(&ts->bus_lock);
	for (attempt = 0; attempt < FTS_SPI_RETRY_COUNT; attempt++) {
		memset(ts->tx_buf, 0, xfer_len);
		memset(ts->rx_buf, 0, xfer_len);

		ts->tx_buf[0] = buf[0];
		ts->tx_buf[1] = FTS_SPI_WRITE_FLAG;
		ts->tx_buf[2] = datalen >> 8;
		ts->tx_buf[3] = datalen & 0xff;
		if (datalen)
			memcpy(&ts->tx_buf[FTS_SPI_WRITE_HDR_LEN + FTS_SPI_DUMMY_LEN],
			       &buf[1], datalen);

		ret = fts_spi_sync_buf(ts, xfer_len);
		if (ret)
			break;

		if (!(ts->rx_buf[3] & FTS_SPI_BUSY_MASK))
			goto out_unlock;

		usleep_range(2000, 2500);
	}
	if (!ret)
		ret = -EIO;

out_unlock:
	mutex_unlock(&ts->bus_lock);
	return ret;
}

static int fts_spi_read(struct fts_fts_ts *ts, u8 cmd, u8 *rx, size_t datalen)
{
	size_t hdr_len = FTS_SPI_WRITE_HDR_LEN + FTS_SPI_DUMMY_LEN;
	size_t xfer_len = hdr_len + datalen + FTS_SPI_CRC_LEN;
	const u8 *payload;
	u16 expected_crc;
	u16 actual_crc;
	int attempt;
	int ret;

	if (!datalen || xfer_len > FTS_SPI_BUF_SIZE)
		return -EINVAL;

	mutex_lock(&ts->bus_lock);
	for (attempt = 0; attempt < FTS_SPI_RETRY_COUNT; attempt++) {
		memset(ts->tx_buf, 0, xfer_len);
		memset(ts->rx_buf, 0, xfer_len);

		ts->tx_buf[0] = cmd;
		ts->tx_buf[1] = FTS_SPI_READ_FLAG;
		ts->tx_buf[2] = datalen >> 8;
		ts->tx_buf[3] = datalen & 0xff;

		ret = fts_spi_sync_buf(ts, xfer_len);
		if (ret) {
			if (ret == -EBUSY) {
				usleep_range(2000, 2500);
				continue;
			}
			break;
		}

		if (ts->rx_buf[3] & FTS_SPI_BUSY_MASK) {
			usleep_range(2000, 2500);
			continue;
		}

		payload = &ts->rx_buf[hdr_len];
		expected_crc = get_unaligned_le16(&payload[datalen]);
		actual_crc = fts_crc16_ccitt_lsb(payload, datalen);
		if (expected_crc == actual_crc) {
			memcpy(rx, payload, datalen);
			goto out_unlock;
		}

		dev_dbg(&ts->spi->dev,
			"SPI CRC mismatch on cmd %#02x: rx=%#04x calc=%#04x (try %d)\n",
			cmd, expected_crc, actual_crc, attempt);
		usleep_range(1000, 1500);
	}
	if (!ret)
		ret = -EIO;

out_unlock:
	mutex_unlock(&ts->bus_lock);
	return ret;
}

static void fts_hw_reset(struct fts_fts_ts *ts, unsigned int wait_ms)
{
	if (!ts->reset_gpio)
		return;

	gpiod_set_value_cansleep(ts->reset_gpio, 1);
	usleep_range(2000, 4000);
	gpiod_set_value_cansleep(ts->reset_gpio, 0);
	if (wait_ms)
		msleep(wait_ms);
}

static int fts_probe_chip(struct fts_fts_ts *ts)
{
	const u8 unlock_cmd[2] = { FTS_CMD_UNLOCK_H, FTS_CMD_UNLOCK_L };
	u8 hid_ack[3] = { 0 };
	u8 id[2] = { 0 };
	u8 chip_id = 0;
	u8 fw_ver = 0;
	int attempt;
	int ret;

	for (attempt = 0; attempt < 5; attempt++) {
		if (attempt > 0)
			fts_hw_reset(ts, 200);

		/* Switch from HID-SPI to standard SPI if controller booted in HID mode */
		ret = fts_spi_read(ts, FTS_HID2STD_B0, hid_ack, sizeof(hid_ack));
		if (!ret)
			dev_dbg(&ts->spi->dev, "hid2std ack: %*ph\n",
				(int)sizeof(hid_ack), hid_ack);

		ret = fts_spi_write(ts, unlock_cmd, sizeof(unlock_cmd));
		if (ret) {
			dev_dbg(&ts->spi->dev, "unlock write failed (try %d): %d\n",
				attempt, ret);
			continue;
		}
		usleep_range(12000, 14000);

		ret = fts_spi_read(ts, FTS_REG_CHIP_ID_EXT, id, sizeof(id));
		if (!ret && (id[0] == 0x56 || id[0] == 0x36) && id[1] != 0x00) {
			fts_spi_read(ts, FTS_REG_CHIP_ID, &chip_id, 1);
			fts_spi_read(ts, FTS_REG_FW_VER, &fw_ver, 1);
			dev_info(&ts->spi->dev,
				 "FocalTech FTS detected: id=0x%02x%02x chip=0x%02x fw=0x%02x\n",
				 id[0], id[1], chip_id, fw_ver);
			return 0;
		}

		dev_dbg(&ts->spi->dev, "chip id read retry %d: ret=%d id=%02x %02x\n",
			attempt, ret, id[0], id[1]);
	}

	/* Fall back to reading standard runtime chip ID register directly */
	ret = fts_spi_read(ts, FTS_REG_CHIP_ID, &chip_id, 1);
	if (!ret && (chip_id == 0x56 || chip_id == 0x36)) {
		fts_spi_read(ts, FTS_REG_FW_VER, &fw_ver, 1);
		dev_info(&ts->spi->dev,
			 "FocalTech FTS detected via A3: chip=0x%02x fw=0x%02x\n",
			 chip_id, fw_ver);
		return 0;
	}

	dev_err(&ts->spi->dev, "failed to detect FocalTech FTS chip (last id=%02x %02x ret=%d)\n",
		id[0], id[1], ret);
	return ret ? ret : -ENODEV;
}

static void fts_release_all_slots(struct fts_fts_ts *ts)
{
	unsigned int i;

	if (!ts->active_slots)
		return;

	for (i = 0; i < ts->max_touches; i++) {
		if (ts->active_slots & BIT(i)) {
			input_mt_slot(ts->input, i);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		}
	}
	ts->active_slots = 0;
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static void fts_report_slot(struct fts_fts_ts *ts, u8 id, u8 event,
			    u16 x, u16 y, u8 pressure, u8 major)
{
	if (id >= ts->max_touches)
		return;

	if (event == FTS_EVENT_DOWN || event == FTS_EVENT_CONTACT) {
		input_mt_slot(ts->input, id);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR,
				 major ? major : FTS_DEFAULT_TOUCH_MAJOR);
		input_report_abs(ts->input, ABS_MT_PRESSURE,
				 pressure ? pressure : FTS_DEFAULT_PRESSURE);
		ts->active_slots |= BIT(id);
	} else if (event == FTS_EVENT_UP) {
		input_mt_slot(ts->input, id);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		ts->active_slots &= ~BIT(id);
	}
}

static void fts_release_stale_slots(struct fts_fts_ts *ts, u16 seen_active)
{
	u16 stale = ts->active_slots & ~seen_active;
	unsigned int i;

	if (!stale)
		return;

	for (i = 0; i < ts->max_touches; i++) {
		if (stale & BIT(i)) {
			input_mt_slot(ts->input, i);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		}
	}
	ts->active_slots &= seen_active;
}

static void fts_parse_and_report_std(struct fts_fts_ts *ts)
{
	const u8 *buf = ts->pnt_buf;
	u8 point_num = buf[1] & 0x0f;
	u16 seen_active = 0;
	unsigned int i;

	if (point_num > ts->max_touches)
		return;

	for (i = 0; i < ts->max_touches; i++) {
		size_t off = i * 6;
		u8 b2 = buf[2 + off];
		u8 b4 = buf[4 + off];
		u8 event;
		u8 id;
		u16 x;
		u16 y;

		if (b4 == 0xff && b2 == 0xff)
			break;

		id = b4 >> 4;
		if (id >= ts->max_touches)
			continue;

		event = b2 >> 6;
		x = ((u16)(b2 & 0x0f) << 8) | buf[3 + off];
		y = ((u16)(b4 & 0x0f) << 8) | buf[5 + off];

		fts_report_slot(ts, id, event, x, y, buf[6 + off], buf[7 + off]);
		if (event == FTS_EVENT_DOWN || event == FTS_EVENT_CONTACT)
			seen_active |= BIT(id);
	}

	/* Release any slots missing from this frame (e.g. silent lift) */
	fts_release_stale_slots(ts, seen_active);

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static void fts_parse_and_report_pv2(struct fts_fts_ts *ts)
{
	const u8 *buf = ts->pnt_buf;
	u8 count = buf[1] & 0x0f;
	u16 seen_active = 0;
	unsigned int i;

	if (count > ts->max_touches)
		return;

	for (i = 0; i < count; i++) {
		size_t off = 4 + i * 8;
		u8 b4 = buf[off];
		u8 b6 = buf[off + 2];
		u8 event = b4 >> 6;
		u8 id = b6 >> 4;
		u16 x = ((u16)(b4 & 0x0f) << 8) | buf[off + 1];
		u16 y = ((u16)(b6 & 0x0f) << 8) | buf[off + 3];

		fts_report_slot(ts, id, event, x, y, FTS_DEFAULT_PRESSURE, buf[off + 5]);
		if (event == FTS_EVENT_DOWN || event == FTS_EVENT_CONTACT)
			seen_active |= BIT(id);
	}

	fts_release_stale_slots(ts, seen_active);

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static irqreturn_t fts_irq_thread(int irq, void *data)
{
	struct fts_fts_ts *ts = data;
	size_t init_len = FTS_SPI_INIT_READ_LEN;
	size_t total_len;
	u8 fmt;
	int ret;

	memset(ts->pnt_buf, 0xff, FTS_PNT_BUF_SIZE);

	ret = fts_spi_read(ts, FTS_REG_TOUCH_DATA, ts->pnt_buf, init_len);
	if (ret) {
		dev_dbg(&ts->spi->dev, "touch read failed: %d\n", ret);
		return IRQ_HANDLED;
	}

	fmt = ts->pnt_buf[1] >> 4;
	if (fmt == FTS_POINT_FMT_STD) {
		if (ts->pnt_buf[init_len - 1] != 0xff) {
			total_len = ts->max_touches * 6 + 2;
			if (total_len > init_len && total_len <= FTS_PNT_BUF_SIZE) {
				ret = fts_spi_read(ts, FTS_REG_TOUCH_DATA + init_len,
						   ts->pnt_buf + init_len,
						   total_len - init_len);
				if (ret)
					return IRQ_HANDLED;
			}
		}
	} else if (fmt == FTS_POINT_FMT_PV2) {
		u8 count = ts->pnt_buf[1] & 0x0f;

		total_len = count * 8 + 4;
		if (total_len > init_len && total_len <= FTS_PNT_BUF_SIZE) {
			ret = fts_spi_read(ts, FTS_REG_TOUCH_DATA + init_len,
					   ts->pnt_buf + init_len,
					   total_len - init_len);
			if (ret)
				return IRQ_HANDLED;
		}
	}

	if (ts->pnt_buf[1] == 0xff && ts->pnt_buf[2] == 0xff &&
	    ts->pnt_buf[3] == 0xff && ts->pnt_buf[4] == 0xff) {
		fts_release_all_slots(ts);
		return IRQ_HANDLED;
	}

	if (fmt == FTS_POINT_FMT_GESTURE)
		return IRQ_HANDLED;

	if (fmt == FTS_POINT_FMT_PV2)
		fts_parse_and_report_pv2(ts);
	else if (fmt == FTS_POINT_FMT_STD)
		fts_parse_and_report_std(ts);

	return IRQ_HANDLED;
}

static void fts_disable_regulators(void *data)
{
	struct fts_fts_ts *ts = data;

	if (ts->vddio && ts->vddio_enabled) {
		regulator_disable(ts->vddio);
		ts->vddio_enabled = false;
	}
	if (ts->vci && ts->vci_enabled) {
		regulator_disable(ts->vci);
		ts->vci_enabled = false;
	}
}

static int fts_fts_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct fts_fts_ts *ts;
	struct input_dev *input;
	int ret;

	if (spi->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "missing IRQ\n");

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->tx_buf = devm_kmalloc(dev, FTS_SPI_BUF_SIZE, GFP_KERNEL);
	ts->rx_buf = devm_kmalloc(dev, FTS_SPI_BUF_SIZE, GFP_KERNEL);
	ts->pnt_buf = devm_kzalloc(dev, FTS_PNT_BUF_SIZE, GFP_KERNEL);
	if (!ts->tx_buf || !ts->rx_buf || !ts->pnt_buf)
		return -ENOMEM;

	ts->spi = spi;
	mutex_init(&ts->bus_lock);
	spi_set_drvdata(spi, ts);

	spi->mode = SPI_MODE_0;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		return dev_err_probe(dev, ret, "spi_setup failed\n");

	ts->max_touches = FTS_MAX_POINTS;
	device_property_read_u32(dev, "focaltech,max-touch-number", &ts->max_touches);
	if (!ts->max_touches || ts->max_touches > FTS_MAX_POINTS)
		ts->max_touches = FTS_MAX_POINTS;

	ts->vci = devm_regulator_get_optional(dev, "vci");
	if (IS_ERR(ts->vci)) {
		if (PTR_ERR(ts->vci) == -ENODEV)
			ts->vci = NULL;
		else
			return dev_err_probe(dev, PTR_ERR(ts->vci), "get vci failed\n");
	}

	ts->vddio = devm_regulator_get_optional(dev, "vddio");
	if (IS_ERR(ts->vddio)) {
		if (PTR_ERR(ts->vddio) == -ENODEV)
			ts->vddio = NULL;
		else
			return dev_err_probe(dev, PTR_ERR(ts->vddio), "get vddio failed\n");
	}

	ts->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->reset_gpio), "get reset gpio failed\n");

	ret = devm_add_action_or_reset(dev, fts_disable_regulators, ts);
	if (ret)
		return ret;

	if (ts->vci) {
		ret = regulator_enable(ts->vci);
		if (ret)
			return dev_err_probe(dev, ret, "enable vci failed\n");
		ts->vci_enabled = true;
	}
	if (ts->vddio) {
		ret = regulator_enable(ts->vddio);
		if (ret)
			return dev_err_probe(dev, ret, "enable vddio failed\n");
		ts->vddio_enabled = true;
	}

	usleep_range(2000, 4000);
	fts_hw_reset(ts, 200);

	ret = fts_probe_chip(ts);
	if (ret)
		return ret;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	input->name = "focaltech_ts";
	input->phys = "input/ts";
	input->id.bustype = BUS_SPI;
	input->dev.parent = dev;

	input_set_capability(input, EV_KEY, BTN_TOUCH);
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, FTS_DEFAULT_MAX_X - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, FTS_DEFAULT_MAX_Y - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(input, ABS_MT_PRESSURE, 0, 255, 0, 0);

	touchscreen_parse_properties(input, true, &ts->prop);

	{
		u32 x_mm = 0, y_mm = 0;

		if (!device_property_read_u32(dev, "touchscreen-x-mm", &x_mm) &&
		    !device_property_read_u32(dev, "touchscreen-y-mm", &y_mm) &&
		    x_mm > 0 && y_mm > 0) {
			u32 phys_x = ts->prop.swap_x_y ? y_mm : x_mm;
			u32 phys_y = ts->prop.swap_x_y ? x_mm : y_mm;
			u32 span_x = input_abs_get_max(input, ABS_MT_POSITION_X) -
				     input_abs_get_min(input, ABS_MT_POSITION_X) + 1;
			u32 span_y = input_abs_get_max(input, ABS_MT_POSITION_Y) -
				     input_abs_get_min(input, ABS_MT_POSITION_Y) + 1;

			input_abs_set_res(input, ABS_MT_POSITION_X,
					  DIV_ROUND_CLOSEST(span_x, phys_x));
			input_abs_set_res(input, ABS_MT_POSITION_Y,
					  DIV_ROUND_CLOSEST(span_y, phys_y));
		}
	}

	ret = input_mt_init_slots(input, ts->max_touches, INPUT_MT_DIRECT);
	if (ret)
		return dev_err_probe(dev, ret, "input_mt_init_slots failed\n");

	ret = input_register_device(input);
	if (ret)
		return dev_err_probe(dev, ret, "input_register_device failed\n");

	ts->input = input;

	ret = devm_request_threaded_irq(dev, spi->irq, NULL, fts_irq_thread,
					IRQF_ONESHOT, dev_name(dev), ts);
	if (ret)
		return dev_err_probe(dev, ret, "request_threaded_irq failed\n");

	return 0;
}

static int fts_fts_suspend(struct device *dev)
{
	struct fts_fts_ts *ts = dev_get_drvdata(dev);

	if (!ts->irq_disabled) {
		disable_irq(ts->spi->irq);
		ts->irq_disabled = true;
	}
	fts_release_all_slots(ts);
	return 0;
}

static int fts_fts_resume(struct device *dev)
{
	struct fts_fts_ts *ts = dev_get_drvdata(dev);

	if (ts->irq_disabled) {
		enable_irq(ts->spi->irq);
		ts->irq_disabled = false;
	}
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(fts_fts_pm_ops, fts_fts_suspend, fts_fts_resume);

static const struct of_device_id fts_fts_of_match[] = {
	{ .compatible = "focaltech,fts_ts" },
	{ .compatible = "focaltech,ft5662" },
	{ }
};
MODULE_DEVICE_TABLE(of, fts_fts_of_match);

static const struct spi_device_id fts_fts_id_table[] = {
	{ "fts_ts", 0 },
	{ "ft5662", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, fts_fts_id_table);

static struct spi_driver fts_fts_driver = {
	.driver = {
		.name = "focaltech-fts-spi",
		.of_match_table = fts_fts_of_match,
		.pm = pm_sleep_ptr(&fts_fts_pm_ops),
	},
	.probe = fts_fts_probe,
	.id_table = fts_fts_id_table,
};
module_spi_driver(fts_fts_driver);

MODULE_DESCRIPTION("FocalTech FTS SPI touchscreen driver");
MODULE_LICENSE("GPL");
