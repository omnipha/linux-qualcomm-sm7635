// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Linaro Limited

#include <linux/err.h>
#include <linux/init.h>
#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <dt-bindings/sound/qcom,q6dsp-lpass-ports.h>
#include "q6dsp-lpass-clocks.h"

#define Q6DSP_MAX_CLK_ID			105
#define Q6DSP_LPASS_CLK_ROOT_DEFAULT		0


struct q6dsp_clk {
	struct device *dev;
	struct q6dsp_cc *cc;
	int q6dsp_clk_id;
	int attributes;
	int rate;
	uint32_t handle;
	struct clk_hw hw;
};

#define to_q6dsp_clk(_hw) container_of(_hw, struct q6dsp_clk, hw)

struct q6dsp_cc {
	struct device *dev;
	struct device_node *np;
	struct q6dsp_clk *clks[Q6DSP_MAX_CLK_ID];
	const struct q6dsp_clk_desc *desc;
};

static DEFINE_MUTEX(q6dsp_persistent_lock);

static int clk_q6dsp_prepare(struct clk_hw *hw)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);
	struct q6dsp_cc *cc = clk->cc;

	return cc->desc->lpass_set_clk(clk->dev, clk->q6dsp_clk_id, clk->attributes,
				     Q6DSP_LPASS_CLK_ROOT_DEFAULT, clk->rate);
}

static void clk_q6dsp_unprepare(struct clk_hw *hw)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);
	struct q6dsp_cc *cc = clk->cc;

	cc->desc->lpass_set_clk(clk->dev, clk->q6dsp_clk_id, clk->attributes,
			      Q6DSP_LPASS_CLK_ROOT_DEFAULT, 0);
}

static int clk_q6dsp_set_rate(struct clk_hw *hw, unsigned long rate,
			      unsigned long parent_rate)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);

	clk->rate = rate;

	return 0;
}

static unsigned long clk_q6dsp_recalc_rate(struct clk_hw *hw,
					   unsigned long parent_rate)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);

	return clk->rate;
}

static int clk_q6dsp_determine_rate(struct clk_hw *hw,
				    struct clk_rate_request *req)
{
	return 0;
}

static const struct clk_ops clk_q6dsp_ops = {
	.prepare	= clk_q6dsp_prepare,
	.unprepare	= clk_q6dsp_unprepare,
	.set_rate	= clk_q6dsp_set_rate,
	.determine_rate = clk_q6dsp_determine_rate,
	.recalc_rate	= clk_q6dsp_recalc_rate,
};

static int clk_vote_q6dsp_block(struct clk_hw *hw)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);
	struct q6dsp_cc *cc = clk->cc;

	return cc->desc->lpass_vote_clk(clk->dev, clk->q6dsp_clk_id,
				  clk_hw_get_name(&clk->hw), &clk->handle);
}

static void clk_unvote_q6dsp_block(struct clk_hw *hw)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);
	struct q6dsp_cc *cc = clk->cc;

	cc->desc->lpass_unvote_clk(clk->dev, clk->q6dsp_clk_id, clk->handle);
}

static const struct clk_ops clk_vote_q6dsp_ops = {
	.prepare	= clk_vote_q6dsp_block,
	.unprepare	= clk_unvote_q6dsp_block,
};


static struct clk_hw *q6dsp_of_clk_hw_get(struct of_phandle_args *clkspec,
					  void *data)
{
	struct q6dsp_cc *cc = data;
	unsigned int idx = clkspec->args[0];
	unsigned int attr = clkspec->args[1];

	if (idx >= Q6DSP_MAX_CLK_ID || attr > LPASS_CLK_ATTRIBUTE_COUPLE_DIVISOR) {
		dev_err(cc->dev, "Invalid clk specifier (%d, %d)\n", idx, attr);
		return ERR_PTR(-EINVAL);
	}

	if (cc->clks[idx]) {
		cc->clks[idx]->attributes = attr;
		return &cc->clks[idx]->hw;
	}

	return ERR_PTR(-ENOENT);
}

int q6dsp_clock_dev_probe(struct platform_device *pdev)
{
	struct q6dsp_cc *cc;
	struct device *dev = &pdev->dev;
	const struct q6dsp_clk_init *q6dsp_clks;
	const struct q6dsp_clk_desc *desc;
	int i, ret;

	cc = devm_kzalloc(dev, sizeof(*cc), GFP_KERNEL);
	if (!cc)
		return -ENOMEM;

	desc = of_device_get_match_data(&pdev->dev);
	if (!desc)
		return -EINVAL;

	cc->desc = desc;
	cc->dev = dev;
	q6dsp_clks = desc->clks;

	/* Clock registration can reparent orphans and prepare before probe returns. */
	dev_set_drvdata(dev, cc);

	for (i = 0; i < desc->num_clks; i++) {
		unsigned int id = q6dsp_clks[i].clk_id;
		struct clk_init_data init = {
			.name =  q6dsp_clks[i].name,
		};
		struct q6dsp_clk *clk;

		clk = devm_kzalloc(dev, sizeof(*clk), GFP_KERNEL);
		if (!clk)
			return -ENOMEM;

		clk->dev = dev;
		clk->cc = cc;
		clk->q6dsp_clk_id = q6dsp_clks[i].q6dsp_clk_id;
		clk->rate = q6dsp_clks[i].rate;
		clk->hw.init = &init;

		if (clk->rate)
			init.ops = &clk_q6dsp_ops;
		else
			init.ops = &clk_vote_q6dsp_ops;

		cc->clks[id] = clk;

		ret = devm_clk_hw_register(dev, &clk->hw);
		if (ret)
			return ret;
	}

	ret = devm_of_clk_add_hw_provider(dev, q6dsp_of_clk_hw_get, cc);
	if (ret)
		return ret;

	return 0;
}
EXPORT_SYMBOL_GPL(q6dsp_clock_dev_probe);

static void q6dsp_clock_free_persistent(struct q6dsp_cc *cc, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		unsigned int id = cc->desc->clks[i].clk_id;
		struct q6dsp_clk *clk = cc->clks[id];

		if (!clk)
			continue;
		clk_hw_unregister(&clk->hw);
		kfree(clk);
		cc->clks[id] = NULL;
	}

	of_node_put(cc->np);
	kfree(cc);
}

int q6dsp_clock_dev_probe_persistent(struct platform_device *pdev,
				     struct q6dsp_cc **cc_cache)
{
	struct device *dev = &pdev->dev;
	const struct q6dsp_clk_desc *desc;
	const struct q6dsp_clk_init *q6dsp_clks;
	struct q6dsp_cc *cc;
	size_t i;
	int ret;

	desc = of_device_get_match_data(dev);
	if (!desc)
		return -EINVAL;

	mutex_lock(&q6dsp_persistent_lock);

	cc = *cc_cache;
	if (cc) {
		for (i = 0; i < cc->desc->num_clks; i++) {
			unsigned int id = cc->desc->clks[i].clk_id;
			struct q6dsp_clk *clk = cc->clks[id];

			if (!clk || !clk_hw_is_prepared(&clk->hw))
				continue;

			if (clk->rate)
				ret = cc->desc->lpass_set_clk(clk->dev,
							      clk->q6dsp_clk_id,
							      clk->attributes,
							      Q6DSP_LPASS_CLK_ROOT_DEFAULT,
							      clk->rate);
			else
				ret = cc->desc->lpass_vote_clk(clk->dev,
							       clk->q6dsp_clk_id,
							       clk_hw_get_name(&clk->hw),
							       &clk->handle);
			if (ret)
				dev_warn(dev, "failed to replay clock %s after DSP restart: %d\n",
					 clk_hw_get_name(&clk->hw), ret);
		}
		mutex_unlock(&q6dsp_persistent_lock);
		return 0;
	}

	cc = kzalloc(sizeof(*cc), GFP_KERNEL);
	if (!cc) {
		mutex_unlock(&q6dsp_persistent_lock);
		return -ENOMEM;
	}

	cc->desc = desc;
	cc->np = of_node_get(dev->of_node);
	q6dsp_clks = desc->clks;

	for (i = 0; i < desc->num_clks; i++) {
		unsigned int id = q6dsp_clks[i].clk_id;
		struct clk_init_data init = {
			.name = q6dsp_clks[i].name,
		};
		struct q6dsp_clk *clk;

		clk = kzalloc(sizeof(*clk), GFP_KERNEL);
		if (!clk) {
			ret = -ENOMEM;
			goto err_free;
		}

		clk->cc = cc;
		clk->q6dsp_clk_id = q6dsp_clks[i].q6dsp_clk_id;
		clk->rate = q6dsp_clks[i].rate;
		clk->hw.init = &init;

		if (clk->rate)
			init.ops = &clk_q6dsp_ops;
		else
			init.ops = &clk_vote_q6dsp_ops;

		ret = of_clk_hw_register(cc->np, &clk->hw);
		if (ret) {
			kfree(clk);
			goto err_free;
		}

		cc->clks[id] = clk;
	}

	ret = of_clk_add_hw_provider(cc->np, q6dsp_of_clk_hw_get, cc);
	if (ret)
		goto err_free;

	*cc_cache = cc;
	mutex_unlock(&q6dsp_persistent_lock);
	return 0;

err_free:
	q6dsp_clock_free_persistent(cc, i);
	mutex_unlock(&q6dsp_persistent_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6dsp_clock_dev_probe_persistent);

void q6dsp_clock_unregister_persistent(struct q6dsp_cc **cc_cache)
{
	struct q6dsp_cc *cc;

	mutex_lock(&q6dsp_persistent_lock);
	cc = *cc_cache;
	if (cc) {
		*cc_cache = NULL;
		of_clk_del_provider(cc->np);
		q6dsp_clock_free_persistent(cc, cc->desc->num_clks);
	}
	mutex_unlock(&q6dsp_persistent_lock);
}
EXPORT_SYMBOL_GPL(q6dsp_clock_unregister_persistent);
