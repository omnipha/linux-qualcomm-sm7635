// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (c) Vaisala Oyj. All rights reserved.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/nvmem-consumer.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/reboot-mode.h>
#include <linux/slab.h>

#define QCOM_REBOOT_REASON_BOOTLOADER	0x02

static bool early_boot_guard;
module_param(early_boot_guard, bool, 0444);
MODULE_PARM_DESC(early_boot_guard,
		 "Pre-arm bootloader reboot mode on probe until cleared by early userspace");

struct nvmem_reboot_mode {
	struct reboot_mode_driver reboot;
	struct nvmem_cell *cell;
	size_t cell_len;
	u32 panic_magic;
	struct notifier_block panic_nb;
};

static int nvmem_reboot_mode_write(struct reboot_mode_driver *reboot,
				    unsigned int magic)
{
	struct nvmem_reboot_mode *nvmem_rbm;
	int ret;

	nvmem_rbm = container_of(reboot, struct nvmem_reboot_mode, reboot);

	ret = nvmem_cell_write(nvmem_rbm->cell, &magic, nvmem_rbm->cell_len);
	if (ret < 0) {
		dev_err(reboot->dev, "update reboot mode bits failed\n");
		return ret;
	}

	return 0;
}

static int nvmem_reboot_mode_panic(struct notifier_block *nb,
				   unsigned long event, void *ptr)
{
	struct nvmem_reboot_mode *nvmem_rbm =
		container_of(nb, struct nvmem_reboot_mode, panic_nb);

	if (nvmem_rbm->panic_magic)
		nvmem_reboot_mode_write(&nvmem_rbm->reboot,
					nvmem_rbm->panic_magic);

	return NOTIFY_DONE;
}

static void nvmem_reboot_mode_panic_unreg(void *data)
{
	struct nvmem_reboot_mode *nvmem_rbm = data;

	atomic_notifier_chain_unregister(&panic_notifier_list,
					 &nvmem_rbm->panic_nb);
}

static int nvmem_reboot_mode_probe(struct platform_device *pdev)
{
	const char *cell_name;
	int ret;
	void *buf;
	struct nvmem_reboot_mode *nvmem_rbm;

	nvmem_rbm = devm_kzalloc(&pdev->dev, sizeof(*nvmem_rbm), GFP_KERNEL);
	if (!nvmem_rbm)
		return -ENOMEM;

	nvmem_rbm->reboot.dev = &pdev->dev;
	nvmem_rbm->reboot.write = nvmem_reboot_mode_write;

	cell_name = device_get_match_data(&pdev->dev);
	nvmem_rbm->cell = devm_nvmem_cell_get(&pdev->dev, cell_name);
	if (IS_ERR(nvmem_rbm->cell)) {
		return dev_err_probe(&pdev->dev, PTR_ERR(nvmem_rbm->cell),
				     "failed to get the nvmem cell %s\n",
				     cell_name);
	}

	buf = nvmem_cell_read(nvmem_rbm->cell, &nvmem_rbm->cell_len);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	kfree(buf);

	if (!nvmem_rbm->cell_len || nvmem_rbm->cell_len > sizeof(u32))
		return -EINVAL;

	if (of_property_read_u32(pdev->dev.of_node, "mode-bootloader",
				 &nvmem_rbm->panic_magic) &&
	    of_device_is_compatible(pdev->dev.of_node, "qcom,reboot-reason"))
		nvmem_rbm->panic_magic = QCOM_REBOOT_REASON_BOOTLOADER;

	ret = devm_reboot_mode_register(&pdev->dev, &nvmem_rbm->reboot);
	if (ret) {
		dev_err(&pdev->dev, "can't register reboot mode\n");
		return ret;
	}

	if (early_boot_guard && nvmem_rbm->panic_magic) {
		ret = nvmem_reboot_mode_write(&nvmem_rbm->reboot,
					      nvmem_rbm->panic_magic);
		if (!ret)
			dev_info(&pdev->dev,
				 "early boot guard armed (mode=0x%x)\n",
				 nvmem_rbm->panic_magic);
		else
			dev_warn(&pdev->dev,
				 "early boot guard failed (%d)\n", ret);
	}

	if (nvmem_rbm->panic_magic) {
		nvmem_rbm->panic_nb.notifier_call = nvmem_reboot_mode_panic;
		atomic_notifier_chain_register(&panic_notifier_list,
					       &nvmem_rbm->panic_nb);
		ret = devm_add_action_or_reset(&pdev->dev,
					       nvmem_reboot_mode_panic_unreg,
					       nvmem_rbm);
		if (ret)
			return ret;
	}

	return 0;
}

static const struct of_device_id nvmem_reboot_mode_of_match[] = {
	{ .compatible = "nvmem-reboot-mode", .data = "reboot-mode" },
	{ .compatible = "qcom,reboot-reason", .data = "restart_reason" },
	{}
};
MODULE_DEVICE_TABLE(of, nvmem_reboot_mode_of_match);

static struct platform_driver nvmem_reboot_mode_driver = {
	.probe = nvmem_reboot_mode_probe,
	.driver = {
		.name = "nvmem-reboot-mode",
		.of_match_table = nvmem_reboot_mode_of_match,
	},
};
module_platform_driver(nvmem_reboot_mode_driver);

MODULE_AUTHOR("Nandor Han <nandor.han@vaisala.com>");
MODULE_DESCRIPTION("NVMEM reboot mode driver");
MODULE_LICENSE("GPL");
