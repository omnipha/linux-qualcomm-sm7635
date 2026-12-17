// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2022, The Linux Foundation. All rights reserved.

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/string.h>

#include "lpass-macro-common.h"

static DEFINE_MUTEX(lpass_codec_mutex);
static enum lpass_codec_version lpass_codec_version;

struct lpass_macro *lpass_macro_pds_init(struct device *dev)
{
	struct lpass_macro *l_pds;
	int ret;

	if (!of_property_present(dev->of_node, "power-domains"))
		return NULL;

	l_pds = devm_kzalloc(dev, sizeof(*l_pds), GFP_KERNEL);
	if (!l_pds)
		return ERR_PTR(-ENOMEM);

	l_pds->macro_pd = dev_pm_domain_attach_by_name(dev, "macro");
	if (IS_ERR_OR_NULL(l_pds->macro_pd)) {
		ret = l_pds->macro_pd ? PTR_ERR(l_pds->macro_pd) : -ENODATA;
		goto macro_err;
	}

	ret = pm_runtime_resume_and_get(l_pds->macro_pd);
	if (ret < 0)
		goto macro_sync_err;

	l_pds->dcodec_pd = dev_pm_domain_attach_by_name(dev, "dcodec");
	if (IS_ERR_OR_NULL(l_pds->dcodec_pd)) {
		ret = l_pds->dcodec_pd ? PTR_ERR(l_pds->dcodec_pd) : -ENODATA;
		goto dcodec_err;
	}

	ret = pm_runtime_resume_and_get(l_pds->dcodec_pd);
	if (ret < 0)
		goto dcodec_sync_err;
	return l_pds;

dcodec_sync_err:
	dev_pm_domain_detach(l_pds->dcodec_pd, false);
dcodec_err:
	pm_runtime_put(l_pds->macro_pd);
macro_sync_err:
	dev_pm_domain_detach(l_pds->macro_pd, false);
macro_err:
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(lpass_macro_pds_init);

void lpass_macro_pds_exit(struct lpass_macro *pds)
{
	if (pds) {
		pm_runtime_put(pds->macro_pd);
		dev_pm_domain_detach(pds->macro_pd, false);
		pm_runtime_put(pds->dcodec_pd);
		dev_pm_domain_detach(pds->dcodec_pd, false);
	}
}
EXPORT_SYMBOL_GPL(lpass_macro_pds_exit);

void lpass_macro_set_codec_version(enum lpass_codec_version version)
{
	guard(mutex)(&lpass_codec_mutex);
	lpass_codec_version = version;
}
EXPORT_SYMBOL_GPL(lpass_macro_set_codec_version);

enum lpass_codec_version lpass_macro_get_codec_version(void)
{
	guard(mutex)(&lpass_codec_mutex);

	return lpass_codec_version;
}
EXPORT_SYMBOL_GPL(lpass_macro_get_codec_version);

static int lpass_macro_ssr_notify(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	struct lpass_macro_ssr *ssr =
		container_of(nb, struct lpass_macro_ssr, ssr_nb);

	if (action == QCOM_SSR_BEFORE_SHUTDOWN) {
		WRITE_ONCE(ssr->ssr_down, true);
		regcache_cache_only(ssr->regmap, true);
		regcache_mark_dirty(ssr->regmap);
	}

	return NOTIFY_OK;
}

static int lpass_macro_bus_notify(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	struct lpass_macro_ssr *ssr =
		container_of(nb, struct lpass_macro_ssr, bus_nb);
	struct device *dev = data;

	if (action != BUS_NOTIFY_BOUND_DRIVER || !dev->driver ||
	    strcmp(dev->driver->name, "q6prm-lpass-clock"))
		return NOTIFY_DONE;

	if (!xchg(&ssr->ssr_down, false))
		return NOTIFY_DONE;

	if (pm_runtime_active(ssr->dev)) {
		regcache_cache_only(ssr->regmap, false);
		regcache_sync(ssr->regmap);
	}

	return NOTIFY_OK;
}

static void lpass_macro_ssr_exit(void *data)
{
	struct lpass_macro_ssr *ssr = data;

	bus_unregister_notifier(&platform_bus_type, &ssr->bus_nb);
	if (!IS_ERR_OR_NULL(ssr->ssr_notifier))
		qcom_unregister_ssr_notifier(ssr->ssr_notifier, &ssr->ssr_nb);
}

int devm_lpass_macro_ssr_init(struct device *dev, struct lpass_macro_ssr *ssr,
			      struct regmap *regmap)
{
	int ret;

	ssr->dev = dev;
	ssr->regmap = regmap;
	ssr->ssr_nb.notifier_call = lpass_macro_ssr_notify;
	ssr->ssr_notifier = qcom_register_ssr_notifier("lpass", &ssr->ssr_nb);
	if (IS_ERR(ssr->ssr_notifier)) {
		ret = PTR_ERR(ssr->ssr_notifier);
		ssr->ssr_notifier = NULL;
		return ret;
	}

	ssr->bus_nb.notifier_call = lpass_macro_bus_notify;
	ret = bus_register_notifier(&platform_bus_type, &ssr->bus_nb);
	if (ret) {
		qcom_unregister_ssr_notifier(ssr->ssr_notifier, &ssr->ssr_nb);
		ssr->ssr_notifier = NULL;
		return ret;
	}

	return devm_add_action_or_reset(dev, lpass_macro_ssr_exit, ssr);
}
EXPORT_SYMBOL_GPL(devm_lpass_macro_ssr_init);

MODULE_DESCRIPTION("Common macro driver");
MODULE_LICENSE("GPL");
