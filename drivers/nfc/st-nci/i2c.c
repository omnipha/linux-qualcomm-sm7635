// SPDX-License-Identifier: GPL-2.0-only
/*
 * I2C Link Layer for ST NCI NFC controller familly based Driver
 * Copyright (C) 2014-2015 STMicroelectronics SAS. All rights reserved.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/gpio/consumer.h>
#include <linux/acpi.h>
#include <linux/interrupt.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/nfc.h>
#include <linux/of.h>
#include <linux/property.h>
#include <net/nfc/nci.h>
#include <net/nfc/nci_core.h>

#include "st-nci.h"

#define DRIVER_DESC "NCI NFC driver for ST_NCI"

/* ndlc header */
#define ST_NCI_FRAME_HEADROOM 1
#define ST_NCI_FRAME_TAILROOM 0

#define ST_NCI_I2C_MIN_SIZE 4   /* PCB(1) + NCI Packet header(3) */
#define ST_NCI_I2C_MAX_SIZE 250 /* req 4.2.1 */

#define ST_NCI_DRIVER_NAME "st_nci"
#define ST_NCI_I2C_DRIVER_NAME "st_nci_i2c"
#define ST_NCI_RAW_IDLE_BYTE 0x7e

#define ST_NCI_RAW_PROTOCOLS (NFC_PROTO_JEWEL_MASK | \
			      NFC_PROTO_MIFARE_MASK | \
			      NFC_PROTO_FELICA_MASK | \
			      NFC_PROTO_ISO14443_MASK | \
			      NFC_PROTO_ISO14443_B_MASK | \
			      NFC_PROTO_ISO15693_MASK | \
			      NFC_PROTO_NFC_DEP_MASK)

struct st_nci_i2c_phy {
	struct i2c_client *i2c_dev;
	struct llt_ndlc *ndlc;
	struct nci_dev *ndev;

	struct mutex io_lock;
	bool raw_nci;
	bool powered;
	bool irq_active;

	struct gpio_desc *gpiod_reset;

	struct st_nci_se_status se_status;
};

static int st_nci_i2c_enable(void *phy_id)
{
	struct st_nci_i2c_phy *phy = phy_id;

	gpiod_set_value(phy->gpiod_reset, 0);
	usleep_range(10000, 15000);
	gpiod_set_value(phy->gpiod_reset, 1);
	usleep_range(80000, 85000);

	if (phy->ndlc->powered == 0 && phy->irq_active == 0) {
		enable_irq(phy->i2c_dev->irq);
		phy->irq_active = true;
	}

	return 0;
}

static void st_nci_i2c_disable(void *phy_id)
{
	struct st_nci_i2c_phy *phy = phy_id;

	disable_irq_nosync(phy->i2c_dev->irq);
	phy->irq_active = false;
}

/*
 * Writing a frame must not return the number of written bytes.
 * It must return either zero for success, or <0 for error.
 * In addition, it must not alter the skb
 */
static int st_nci_i2c_write(void *phy_id, struct sk_buff *skb)
{
	int r;
	struct st_nci_i2c_phy *phy = phy_id;
	struct i2c_client *client = phy->i2c_dev;

	if (phy->ndlc->hard_fault != 0)
		return phy->ndlc->hard_fault;

	r = i2c_master_send(client, skb->data, skb->len);
	if (r < 0) {  /* Retry, chip was in standby */
		usleep_range(1000, 4000);
		r = i2c_master_send(client, skb->data, skb->len);
	}

	if (r >= 0) {
		if (r != skb->len)
			r = -EREMOTEIO;
		else
			r = 0;
	}

	return r;
}

/*
 * Reads an ndlc frame and returns it in a newly allocated sk_buff.
 * returns:
 * 0 : if received frame is complete
 * -EREMOTEIO : i2c read error (fatal)
 * -EBADMSG : frame was incorrect and discarded
 * -ENOMEM : cannot allocate skb, frame dropped
 */
static int st_nci_i2c_read(struct st_nci_i2c_phy *phy,
				 struct sk_buff **skb)
{
	int r;
	u8 len;
	u8 buf[ST_NCI_I2C_MAX_SIZE];
	struct i2c_client *client = phy->i2c_dev;

	r = i2c_master_recv(client, buf, ST_NCI_I2C_MIN_SIZE);
	if (r < 0) {  /* Retry, chip was in standby */
		usleep_range(1000, 4000);
		r = i2c_master_recv(client, buf, ST_NCI_I2C_MIN_SIZE);
	}

	if (r != ST_NCI_I2C_MIN_SIZE)
		return -EREMOTEIO;

	len = be16_to_cpu(*(__be16 *) (buf + 2));
	if (len > ST_NCI_I2C_MAX_SIZE) {
		nfc_err(&client->dev, "invalid frame len\n");
		return -EBADMSG;
	}

	*skb = alloc_skb(ST_NCI_I2C_MIN_SIZE + len, GFP_KERNEL);
	if (*skb == NULL)
		return -ENOMEM;

	skb_reserve(*skb, ST_NCI_I2C_MIN_SIZE);
	skb_put(*skb, ST_NCI_I2C_MIN_SIZE);
	memcpy((*skb)->data, buf, ST_NCI_I2C_MIN_SIZE);

	if (!len)
		return 0;

	r = i2c_master_recv(client, buf, len);
	if (r != len) {
		kfree_skb(*skb);
		return -EREMOTEIO;
	}

	skb_put(*skb, len);
	memcpy((*skb)->data + ST_NCI_I2C_MIN_SIZE, buf, len);

	return 0;
}

/*
 * Reads an ndlc frame from the chip.
 *
 * On ST_NCI, IRQ goes in idle state when read starts.
 */
static irqreturn_t st_nci_irq_thread_fn(int irq, void *phy_id)
{
	struct st_nci_i2c_phy *phy = phy_id;
	struct sk_buff *skb = NULL;
	int r;

	if (!phy || !phy->ndlc || irq != phy->i2c_dev->irq) {
		WARN_ON_ONCE(1);
		return IRQ_NONE;
	}

	if (phy->ndlc->hard_fault)
		return IRQ_HANDLED;

	if (!phy->ndlc->powered) {
		st_nci_i2c_disable(phy);
		return IRQ_HANDLED;
	}

	r = st_nci_i2c_read(phy, &skb);
	if (r == -EREMOTEIO || r == -ENOMEM || r == -EBADMSG)
		return IRQ_HANDLED;

	ndlc_recv(phy->ndlc, skb);

	return IRQ_HANDLED;
}

static const struct nfc_phy_ops i2c_phy_ops = {
	.write = st_nci_i2c_write,
	.enable = st_nci_i2c_enable,
	.disable = st_nci_i2c_disable,
};

static int st_nci_i2c_xfer_retry(struct i2c_client *client, u8 *buf,
				 int len, bool recv)
{
	int attempt, r;

	for (attempt = 0; attempt < 3; attempt++) {
		r = recv ? i2c_master_recv(client, buf, len)
			 : i2c_master_send(client, buf, len);
		if (r == len)
			return 0;
		if (r >= 0)
			return -EREMOTEIO;
		if (r != -ENXIO && r != -EAGAIN && r != -EREMOTEIO)
			return r;
		usleep_range(1000, 4000);
	}

	return r;
}

static void st_nci_i2c_raw_reset_pulse(struct st_nci_i2c_phy *phy)
{
	gpiod_set_value_cansleep(phy->gpiod_reset, 0);
	usleep_range(10000, 15000);
	gpiod_set_value_cansleep(phy->gpiod_reset, 1);
	usleep_range(85000, 90000);
}

static int st_nci_i2c_raw_read_packet(struct st_nci_i2c_phy *phy,
				      struct sk_buff **skb)
{
	struct i2c_client *client = phy->i2c_dev;
	u8 hdr[NCI_CTRL_HDR_SIZE];
	u8 plen;
	int r;

	r = st_nci_i2c_xfer_retry(client, hdr, sizeof(hdr), true);
	if (r < 0)
		return r;

	if (hdr[0] == ST_NCI_RAW_IDLE_BYTE) {
		usleep_range(1000, 2000);
		r = st_nci_i2c_xfer_retry(client, hdr, sizeof(hdr), true);
		if (r < 0)
			return r;
		if (hdr[0] == ST_NCI_RAW_IDLE_BYTE)
			return -ENODATA;
	}

	plen = hdr[2];
	*skb = nci_skb_alloc(phy->ndev, NCI_CTRL_HDR_SIZE + plen, GFP_KERNEL);
	if (!*skb)
		return -ENOMEM;

	skb_put_data(*skb, hdr, NCI_CTRL_HDR_SIZE);

	if (plen) {
		r = st_nci_i2c_xfer_retry(client, skb_put(*skb, plen), plen,
					  true);
		if (r < 0) {
			kfree_skb(*skb);
			*skb = NULL;
			return r;
		}
	}

	return 0;
}

static void st_nci_i2c_raw_drain_rx(struct st_nci_i2c_phy *phy)
{
	u8 hdr[NCI_CTRL_HDR_SIZE];
	u8 buf[ST_NCI_I2C_MAX_SIZE];
	int i, r;

	for (i = 0; i < 4; i++) {
		r = st_nci_i2c_xfer_retry(phy->i2c_dev, hdr, sizeof(hdr), true);
		if (r < 0 || hdr[0] == ST_NCI_RAW_IDLE_BYTE)
			break;
		if (hdr[2]) {
			r = st_nci_i2c_xfer_retry(phy->i2c_dev, buf, hdr[2],
						  true);
			if (r < 0)
				break;
		}
	}
}

static bool st_nci_i2c_detect_raw_nci(struct st_nci_i2c_phy *phy)
{
	struct i2c_client *client = phy->i2c_dev;
	u8 hdr[NCI_CTRL_HDR_SIZE];
	u8 buf[ST_NCI_I2C_MAX_SIZE];
	bool detected = false;
	int i, r;

	st_nci_i2c_raw_reset_pulse(phy);

	for (i = 0; i < 3; i++) {
		r = st_nci_i2c_xfer_retry(client, hdr, sizeof(hdr), true);
		if (r < 0)
			break;
		if (hdr[0] != ST_NCI_RAW_IDLE_BYTE) {
			if (hdr[0] == 0x60 && hdr[1] == 0x00 && hdr[2] >= 4) {
				r = st_nci_i2c_xfer_retry(client, buf, hdr[2],
							  true);
				if (!r) {
					dev_info(&client->dev,
						 "detected raw NCI v%u.%u controller\n",
						 buf[2] >> 4, buf[2] & 0xf);
					detected = true;
				}
			}
			break;
		}
		usleep_range(5000, 10000);
	}

	if (detected) {
		st_nci_i2c_raw_drain_rx(phy);
		gpiod_set_value_cansleep(phy->gpiod_reset, 0);
	}

	return detected;
}

static int st_nci_i2c_raw_open(struct nci_dev *ndev)
{
	struct st_nci_i2c_phy *phy = nci_get_drvdata(ndev);

	mutex_lock(&phy->io_lock);
	st_nci_i2c_raw_reset_pulse(phy);
	st_nci_i2c_raw_drain_rx(phy);
	WRITE_ONCE(phy->powered, true);
	if (!phy->irq_active) {
		enable_irq(phy->i2c_dev->irq);
		phy->irq_active = true;
	}
	mutex_unlock(&phy->io_lock);

	return 0;
}

static int st_nci_i2c_raw_close(struct nci_dev *ndev)
{
	struct st_nci_i2c_phy *phy = nci_get_drvdata(ndev);

	WRITE_ONCE(phy->powered, false);
	if (phy->irq_active) {
		disable_irq(phy->i2c_dev->irq);
		phy->irq_active = false;
	}

	mutex_lock(&phy->io_lock);
	gpiod_set_value_cansleep(phy->gpiod_reset, 0);
	mutex_unlock(&phy->io_lock);

	return 0;
}

static int st_nci_i2c_raw_send(struct nci_dev *ndev, struct sk_buff *skb)
{
	struct st_nci_i2c_phy *phy = nci_get_drvdata(ndev);
	int r;

	if (!READ_ONCE(phy->powered)) {
		kfree_skb(skb);
		return -EBUSY;
	}

	mutex_lock(&phy->io_lock);
	r = st_nci_i2c_xfer_retry(phy->i2c_dev, skb->data, skb->len, false);
	mutex_unlock(&phy->io_lock);
	if (r < 0) {
		kfree_skb(skb);
		return r;
	}

	consume_skb(skb);
	return 0;
}

static irqreturn_t st_nci_raw_irq_thread_fn(int irq, void *phy_id)
{
	struct st_nci_i2c_phy *phy = phy_id;
	struct sk_buff *skb = NULL;
	int r;

	if (!phy || !phy->ndev || irq != phy->i2c_dev->irq) {
		WARN_ON_ONCE(1);
		return IRQ_NONE;
	}

	if (!READ_ONCE(phy->powered))
		return IRQ_HANDLED;

	mutex_lock(&phy->io_lock);
	if (READ_ONCE(phy->powered))
		r = st_nci_i2c_raw_read_packet(phy, &skb);
	else
		r = -ESHUTDOWN;
	mutex_unlock(&phy->io_lock);

	if (r < 0) {
		if (r != -ENODATA && r != -ESHUTDOWN)
			nfc_err(&phy->i2c_dev->dev,
				"raw NCI read failed: %d\n", r);
		return IRQ_HANDLED;
	}

	nci_recv_frame(phy->ndev, skb);
	return IRQ_HANDLED;
}

static const struct nci_ops st_nci_raw_i2c_ops = {
	.open = st_nci_i2c_raw_open,
	.close = st_nci_i2c_raw_close,
	.send = st_nci_i2c_raw_send,
};

static const struct acpi_gpio_params reset_gpios = { 1, 0, false };

static const struct acpi_gpio_mapping acpi_st_nci_gpios[] = {
	{ "reset-gpios", &reset_gpios, 1 },
	{},
};

static int st_nci_i2c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct st_nci_i2c_phy *phy;
	int r;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C)) {
		nfc_err(&client->dev, "Need I2C_FUNC_I2C\n");
		return -ENODEV;
	}

	phy = devm_kzalloc(dev, sizeof(struct st_nci_i2c_phy), GFP_KERNEL);
	if (!phy)
		return -ENOMEM;

	phy->i2c_dev = client;
	mutex_init(&phy->io_lock);

	i2c_set_clientdata(client, phy);

	r = devm_acpi_dev_add_driver_gpios(dev, acpi_st_nci_gpios);
	if (r)
		dev_dbg(dev, "Unable to add GPIO mapping table\n");

	/* Get RESET GPIO */
	phy->gpiod_reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(phy->gpiod_reset)) {
		nfc_err(dev, "Unable to get RESET GPIO\n");
		return -ENODEV;
	}

	phy->raw_nci = (bool)device_get_match_data(dev) ||
		       device_property_read_bool(dev, "st,raw-nci");
	if (!phy->raw_nci)
		phy->raw_nci = st_nci_i2c_detect_raw_nci(phy);
	else
		gpiod_set_value_cansleep(phy->gpiod_reset, 0);

	if (phy->raw_nci) {
		phy->ndev = nci_allocate_device(&st_nci_raw_i2c_ops,
						ST_NCI_RAW_PROTOCOLS, 0, 0);
		if (!phy->ndev)
			return -ENOMEM;

		nci_set_parent_dev(phy->ndev, dev);
		nci_set_drvdata(phy->ndev, phy);

		r = devm_request_threaded_irq(dev, client->irq, NULL,
					      st_nci_raw_irq_thread_fn,
					      IRQF_ONESHOT | IRQF_NO_AUTOEN,
					      ST_NCI_I2C_DRIVER_NAME, phy);
		if (r < 0) {
			nfc_err(dev, "Unable to register IRQ handler\n");
			nci_free_device(phy->ndev);
			return r;
		}

		r = nci_register_device(phy->ndev);
		if (r < 0) {
			nfc_err(dev, "Unable to register raw NCI device\n");
			nci_free_device(phy->ndev);
		}
		return r;
	}

	phy->se_status.is_ese_present =
				device_property_read_bool(dev, "ese-present");
	phy->se_status.is_uicc_present =
				device_property_read_bool(dev, "uicc-present");

	r = ndlc_probe(phy, &i2c_phy_ops, &client->dev,
			ST_NCI_FRAME_HEADROOM, ST_NCI_FRAME_TAILROOM,
			&phy->ndlc, &phy->se_status);
	if (r < 0) {
		nfc_err(&client->dev, "Unable to register ndlc layer\n");
		return r;
	}

	phy->irq_active = true;
	r = devm_request_threaded_irq(&client->dev, client->irq, NULL,
				st_nci_irq_thread_fn,
				IRQF_ONESHOT,
				ST_NCI_DRIVER_NAME, phy);
	if (r < 0)
		nfc_err(&client->dev, "Unable to register IRQ handler\n");

	return r;
}

static void st_nci_i2c_remove(struct i2c_client *client)
{
	struct st_nci_i2c_phy *phy = i2c_get_clientdata(client);

	if (phy->raw_nci) {
		nci_unregister_device(phy->ndev);
		if (phy->irq_active) {
			disable_irq(client->irq);
			phy->irq_active = false;
		}
		gpiod_set_value_cansleep(phy->gpiod_reset, 0);
		nci_free_device(phy->ndev);
		return;
	}

	ndlc_remove(phy->ndlc);
}

static const struct i2c_device_id st_nci_i2c_id_table[] = {
	{ .name = ST_NCI_DRIVER_NAME },
	{ }
};
MODULE_DEVICE_TABLE(i2c, st_nci_i2c_id_table);

static const struct acpi_device_id st_nci_i2c_acpi_match[] = {
	{ .id = "SMO2101" },
	{ .id = "SMO2102" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, st_nci_i2c_acpi_match);

static const struct of_device_id of_st_nci_i2c_match[] = {
	{ .compatible = "st,st21nfcb-i2c" },
	{ .compatible = "st,st21nfcb_i2c" },
	{ .compatible = "st,st21nfcc-i2c" },
	{ .compatible = "st,st21nfcd-i2c", .data = (void *)1 },
	{ }
};
MODULE_DEVICE_TABLE(of, of_st_nci_i2c_match);

static struct i2c_driver st_nci_i2c_driver = {
	.driver = {
		.name = ST_NCI_I2C_DRIVER_NAME,
		.of_match_table = of_match_ptr(of_st_nci_i2c_match),
		.acpi_match_table = ACPI_PTR(st_nci_i2c_acpi_match),
	},
	.probe = st_nci_i2c_probe,
	.id_table = st_nci_i2c_id_table,
	.remove = st_nci_i2c_remove,
};
module_i2c_driver(st_nci_i2c_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION(DRIVER_DESC);
