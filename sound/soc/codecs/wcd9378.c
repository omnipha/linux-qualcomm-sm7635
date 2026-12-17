// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026, Jorijn van der Graaf
 *
 * Qualcomm WCD9378 audio codec driver.
 *
 * The WCD9378 pairs a WCD937x-compatible analog core with SDCA-style
 * function blocks (SmartMIC0/1/2, SmartJACK, SmartAMP) whose built-in
 * sequencers perform the analog power-up/down autonomously: capture is
 * started by programming the ADC usage mode (ITxx_USAGE), requesting
 * power state 0 on the function's PDE, and letting the sequencer ramp
 * the micbias selected through SMx_MB_SEL.
 *
 * TX/capture, RX (earpiece/headphone) playback, and MBHC jack detection
 * are supported; the SmartAMP function is not implemented.
 */

#include <linux/component.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/slab.h>
#include <linux/soundwire/sdw.h>
#include <linux/soundwire/sdw_registers.h>
#include <linux/soundwire/sdw_type.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/tlv.h>

#include "wcd-common.h"
#include "wcd-mbhc-v2.h"
#include "wcd9378.h"

#define WCD9378_MBHC_HS_V_MAX	1600

enum {
	AIF1_PB = 0,
	AIF1_CAP,
	NUM_CODEC_DAIS,
};

enum wcd9378_hph_mode {
	CLS_H_INVALID = 0,
	CLS_H_HIFI,
	CLS_H_LP,
	CLS_AB,
	CLS_H_LOHIFI,
	CLS_H_ULP,
	CLS_AB_HIFI,
	CLS_AB_LP,
	CLS_AB_LOHIFI,
};

enum {
	RX2_HP_MODE = 0,
	RX2_NORMAL_MODE,
};

/* sys-usage capability bits (SYS_USAGE_CTRL profile contents) */
enum {
	WCD9378_SYS_USAGE_CLASS_AB = 0,
	WCD9378_SYS_USAGE_TX1_FOR_JACK,
	WCD9378_SYS_USAGE_TX2_AMIC4,
	WCD9378_SYS_USAGE_TX2_AMIC1,
	WCD9378_SYS_USAGE_TX1_AMIC3,
	WCD9378_SYS_USAGE_TX1_AMIC2,
	WCD9378_SYS_USAGE_TX0_AMIC2,
	WCD9378_SYS_USAGE_TX0_AMIC1,
	WCD9378_SYS_USAGE_RX2_EAR,
	WCD9378_SYS_USAGE_RX2_AUX,
	WCD9378_SYS_USAGE_RX1_AUX,
	WCD9378_SYS_USAGE_RX0_EAR,
	WCD9378_SYS_USAGE_RX0_RX1_HPH,
};

/* Capability sets of the 13 canned SYS_USAGE_CTRL profiles */
static const unsigned int wcd9378_sys_usage_profiles[] = {
	0x0c95, 0x12a7, 0x0c99, 0x1aab, 0x0894, 0x11a6, 0x0898,
	0x11ab, 0x126a, 0x116b, 0x1ca7, 0x1195, 0x1296,
};

struct wcd9378_priv {
	struct device *dev;
	struct snd_soc_component *component;
	struct sdw_slave *tx_sdw_dev;
	struct wcd9378_sdw_priv *sdw_priv[NUM_CODEC_DAIS];
	struct device *txdev;
	struct device *rxdev;
	struct device_node *rxnode;
	struct device_node *txnode;
	struct regmap *regmap;
	struct wcd_common common;
	/* micbias refcount lock */
	struct mutex micb_lock;
	/* sys_usage_mask / sys_usage lock */
	struct mutex sys_usage_lock;
	u8 micb_usage_val[WCD9378_MAX_MICBIAS];
	int micb_ref[WCD9378_MAX_MICBIAS];
	int pullup_ref[WCD9378_MAX_MICBIAS];
	unsigned long sys_usage_mask;
	int sys_usage;
	/* per-ADC profile bit and target function, latched at power-up */
	int tx_sys_bit[3];
	bool tx_is_jack[3];
	u32 tx_mode[3];
	/* RX configuration and active state */
	u32 hph_mode;
	u16 hph_gain;
	u32 rx2_clk_mode;
	bool comp1_enable;
	bool comp2_enable;
	bool ear_using_rx0;
	bool aux_using_rx1;
	struct gpio_desc *reset_gpio;
	struct irq_domain *virq;
	struct regmap_irq_chip irq_chip_cfg;
	struct regmap_irq_chip_data *irq_chip;
	struct wcd_mbhc *wcd_mbhc;
	struct wcd_mbhc_config mbhc_cfg;
	struct wcd_mbhc_intr intr_ids;
	struct work_struct ssr_work;
	struct notifier_block ssr_nb;
	struct notifier_block bus_nb;
	void *ssr_notifier;
	bool ssr_down;
};

static const struct wcd_mbhc_field wcd9378_mbhc_fields[WCD_MBHC_REG_FUNC_MAX] = {
	WCD_MBHC_FIELD(WCD_MBHC_L_DET_EN, WCD9378_ANA_MBHC_MECH, 0x80),
	WCD_MBHC_FIELD(WCD_MBHC_GND_DET_EN, WCD9378_ANA_MBHC_MECH, 0x40),
	WCD_MBHC_FIELD(WCD_MBHC_MECH_DETECTION_TYPE, WCD9378_ANA_MBHC_MECH, 0x20),
	WCD_MBHC_FIELD(WCD_MBHC_MIC_CLAMP_CTL, WCD9378_MBHC_NEW_PLUG_DETECT_CTL, 0x30),
	WCD_MBHC_FIELD(WCD_MBHC_ELECT_DETECTION_TYPE, WCD9378_ANA_MBHC_ELECT, 0x08),
	WCD_MBHC_FIELD(WCD_MBHC_HS_L_DET_PULL_UP_CTRL,
		       WCD9378_MBHC_NEW_INT_MECH_DET_CURRENT, 0x1F),
	WCD_MBHC_FIELD(WCD_MBHC_HS_L_DET_PULL_UP_COMP_CTRL, WCD9378_ANA_MBHC_MECH, 0x04),
	WCD_MBHC_FIELD(WCD_MBHC_HPHL_PLUG_TYPE, WCD9378_ANA_MBHC_MECH, 0x10),
	WCD_MBHC_FIELD(WCD_MBHC_GND_PLUG_TYPE, WCD9378_ANA_MBHC_MECH, 0x08),
	WCD_MBHC_FIELD(WCD_MBHC_SW_HPH_LP_100K_TO_GND, WCD9378_ANA_MBHC_MECH, 0x01),
	WCD_MBHC_FIELD(WCD_MBHC_ELECT_SCHMT_ISRC, WCD9378_ANA_MBHC_ELECT, 0x06),
	WCD_MBHC_FIELD(WCD_MBHC_FSM_EN, WCD9378_ANA_MBHC_ELECT, 0x80),
	WCD_MBHC_FIELD(WCD_MBHC_INSREM_DBNC, WCD9378_MBHC_NEW_PLUG_DETECT_CTL, 0x0F),
	WCD_MBHC_FIELD(WCD_MBHC_BTN_DBNC, WCD9378_MBHC_NEW_CTL_1, 0x03),
	WCD_MBHC_FIELD(WCD_MBHC_HS_VREF, WCD9378_MBHC_NEW_CTL_2, 0x03),
	WCD_MBHC_FIELD(WCD_MBHC_HS_COMP_RESULT, WCD9378_ANA_MBHC_RESULT_3, 0x08),
	WCD_MBHC_FIELD(WCD_MBHC_IN2P_CLAMP_STATE, WCD9378_ANA_MBHC_RESULT_3, 0x10),
	WCD_MBHC_FIELD(WCD_MBHC_MIC_SCHMT_RESULT, WCD9378_ANA_MBHC_RESULT_3, 0x20),
	WCD_MBHC_FIELD(WCD_MBHC_HPHL_SCHMT_RESULT, WCD9378_ANA_MBHC_RESULT_3, 0x80),
	WCD_MBHC_FIELD(WCD_MBHC_HPHR_SCHMT_RESULT, WCD9378_ANA_MBHC_RESULT_3, 0x40),
	WCD_MBHC_FIELD(WCD_MBHC_OCP_FSM_EN, WCD9378_HPH_OCP_CTL, 0x10),
	WCD_MBHC_FIELD(WCD_MBHC_BTN_RESULT, WCD9378_ANA_MBHC_RESULT_3, 0x07),
	WCD_MBHC_FIELD(WCD_MBHC_BTN_ISRC_CTL, WCD9378_ANA_MBHC_ELECT, 0x70),
	WCD_MBHC_FIELD(WCD_MBHC_ELECT_RESULT, WCD9378_ANA_MBHC_RESULT_3, 0xFF),
	WCD_MBHC_FIELD(WCD_MBHC_MICB_CTRL, WCD9378_ANA_MICB2, 0xC0),
	WCD_MBHC_FIELD(WCD_MBHC_HPH_CNP_WG_TIME, WCD9378_HPH_CNP_WG_TIME, 0xFF),
	WCD_MBHC_FIELD(WCD_MBHC_HPHR_PA_EN, WCD9378_ANA_HPH, 0x40),
	WCD_MBHC_FIELD(WCD_MBHC_HPHL_PA_EN, WCD9378_ANA_HPH, 0x80),
	WCD_MBHC_FIELD(WCD_MBHC_HPH_PA_EN, WCD9378_ANA_HPH, 0xC0),
	WCD_MBHC_FIELD(WCD_MBHC_SWCH_LEVEL_REMOVE, WCD9378_ANA_MBHC_RESULT_3, 0x10),
	WCD_MBHC_FIELD(WCD_MBHC_ANC_DET_EN, WCD9378_MBHC_CTL_BCS, 0x02),
	WCD_MBHC_FIELD(WCD_MBHC_FSM_STATUS, WCD9378_MBHC_NEW_FSM_STATUS, 0x01),
	WCD_MBHC_FIELD(WCD_MBHC_MUX_CTL, WCD9378_MBHC_NEW_CTL_2, 0x70),
	WCD_MBHC_FIELD(WCD_MBHC_MOISTURE_STATUS, WCD9378_MBHC_NEW_FSM_STATUS, 0x20),
	WCD_MBHC_FIELD(WCD_MBHC_HPHR_GND, WCD9378_HPH_PA_CTL2, 0x40),
	WCD_MBHC_FIELD(WCD_MBHC_HPHL_GND, WCD9378_HPH_PA_CTL2, 0x10),
	WCD_MBHC_FIELD(WCD_MBHC_HPHL_OCP_DET_EN, WCD9378_HPH_L_TEST, 0x01),
	WCD_MBHC_FIELD(WCD_MBHC_HPHR_OCP_DET_EN, WCD9378_HPH_R_TEST, 0x01),
	WCD_MBHC_FIELD(WCD_MBHC_HPHL_OCP_STATUS, WCD9378_DIGITAL_INTR_STATUS_0, 0x80),
	WCD_MBHC_FIELD(WCD_MBHC_HPHR_OCP_STATUS, WCD9378_DIGITAL_INTR_STATUS_0, 0x20),
	WCD_MBHC_FIELD(WCD_MBHC_ADC_EN, WCD9378_MBHC_NEW_CTL_1, 0x08),
	WCD_MBHC_FIELD(WCD_MBHC_ADC_COMPLETE, WCD9378_MBHC_NEW_FSM_STATUS, 0x40),
	WCD_MBHC_FIELD(WCD_MBHC_ADC_TIMEOUT, WCD9378_MBHC_NEW_FSM_STATUS, 0x80),
	WCD_MBHC_FIELD(WCD_MBHC_ADC_RESULT, WCD9378_MBHC_NEW_ADC_RESULT, 0xFF),
	WCD_MBHC_FIELD(WCD_MBHC_MICB2_VOUT, WCD9378_ANA_MICB2, 0x3F),
	WCD_MBHC_FIELD(WCD_MBHC_ADC_MODE, WCD9378_MBHC_NEW_CTL_1, 0x10),
	WCD_MBHC_FIELD(WCD_MBHC_DETECTION_DONE, WCD9378_MBHC_NEW_CTL_1, 0x04),
	WCD_MBHC_FIELD(WCD_MBHC_ELECT_ISRC_EN, WCD9378_ANA_MBHC_ZDET, 0x02),
};

static const struct regmap_irq wcd9378_irqs[WCD9378_NUM_IRQS] = {
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_BUTTON_PRESS_DET, 0, BIT(0)),
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_BUTTON_RELEASE_DET, 0, BIT(1)),
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_ELECT_INS_REM_DET, 0, BIT(2)),
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_ELECT_INS_REM_LEG_DET, 0, BIT(3)),
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_SW_DET, 0, BIT(4)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHR_OCP_INT, 0, BIT(5)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHR_CNP_INT, 0, BIT(6)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHL_OCP_INT, 0, BIT(7)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHL_CNP_INT, 1, BIT(0)),
	REGMAP_IRQ_REG(WCD9378_IRQ_EAR_CNP_INT, 1, BIT(1)),
	REGMAP_IRQ_REG(WCD9378_IRQ_EAR_SCD_INT, 1, BIT(2)),
	REGMAP_IRQ_REG(WCD9378_IRQ_AUX_CNP_INT, 1, BIT(3)),
	REGMAP_IRQ_REG(WCD9378_IRQ_AUX_SCD_INT, 1, BIT(4)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHL_PDM_WD_INT, 1, BIT(5)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHR_PDM_WD_INT, 1, BIT(6)),
	REGMAP_IRQ_REG(WCD9378_IRQ_AUX_PDM_WD_INT, 1, BIT(7)),
	REGMAP_IRQ_REG(WCD9378_IRQ_LDORT_SCD_INT, 2, BIT(0)),
	REGMAP_IRQ_REG(WCD9378_IRQ_MBHC_MOISTURE_INT, 2, BIT(1)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHL_SURGE_DET_INT, 2, BIT(2)),
	REGMAP_IRQ_REG(WCD9378_IRQ_HPHR_SURGE_DET_INT, 2, BIT(3)),
};

static int wcd9378_handle_post_irq(void *data)
{
	struct wcd9378_priv *wcd9378 = data;

	if (!wcd9378 || !wcd9378->regmap)
		return IRQ_HANDLED;

	regmap_write(wcd9378->regmap, WCD9378_DIGITAL_INTR_CLEAR_0, 0);
	regmap_write(wcd9378->regmap, WCD9378_DIGITAL_INTR_CLEAR_1, 0);
	regmap_write(wcd9378->regmap, WCD9378_DIGITAL_INTR_CLEAR_2, 0);

	return IRQ_HANDLED;
}

static const u32 wcd9378_config_regs[] = {
	WCD9378_DIGITAL_INTR_LEVEL_0,
};

static const struct regmap_irq_chip wcd9378_regmap_irq_chip = {
	.name = "wcd9378",
	.irqs = wcd9378_irqs,
	.num_irqs = ARRAY_SIZE(wcd9378_irqs),
	.num_regs = 3,
	.status_base = WCD9378_DIGITAL_INTR_STATUS_0,
	.mask_base = WCD9378_DIGITAL_INTR_MASK_0,
	.ack_base = WCD9378_DIGITAL_INTR_CLEAR_0,
	.use_ack = 1,
	.clear_ack = 1,
	.config_base = wcd9378_config_regs,
	.num_config_bases = ARRAY_SIZE(wcd9378_config_regs),
	.num_config_regs = 1,
	.runtime_pm = true,
	.handle_post_irq = wcd9378_handle_post_irq,
};

static const char * const wcd9378_supplies[] = {
	"vdd-rxtx", "vdd-io", "vdd-buck", "vdd-mic-bias",
};

/* SDCA function block registers driving one ADC */
struct wcd9378_smp_fn {
	u32 usage_reg;
	u32 micb_reg;
	u32 req_reg;
	u32 act_reg;
	u32 hpf_reg;
	u8 hpf_mask;
};

/* ADC1/2/3 through SmartMIC0/1/2 */
static const struct wcd9378_smp_fn wcd9378_smp_mic[] = {
	{
		.usage_reg = WCD9378_SMP_MIC_IT11_USAGE(0),
		.micb_reg = WCD9378_SMP_MIC_IT11_MICB(0),
		.req_reg = WCD9378_SMP_MIC_PDE11_REQ_PS(0),
		.act_reg = WCD9378_SMP_MIC_PDE11_ACT_PS(0),
		.hpf_reg = WCD9378_ANA_TX_CH2,
		.hpf_mask = WCD9378_ANA_TX_CH2_HPF1_INIT,
	}, {
		.usage_reg = WCD9378_SMP_MIC_IT11_USAGE(1),
		.micb_reg = WCD9378_SMP_MIC_IT11_MICB(1),
		.req_reg = WCD9378_SMP_MIC_PDE11_REQ_PS(1),
		.act_reg = WCD9378_SMP_MIC_PDE11_ACT_PS(1),
		.hpf_reg = WCD9378_ANA_TX_CH2,
		.hpf_mask = WCD9378_ANA_TX_CH2_HPF2_INIT,
	}, {
		.usage_reg = WCD9378_SMP_MIC_IT11_USAGE(2),
		.micb_reg = WCD9378_SMP_MIC_IT11_MICB(2),
		.req_reg = WCD9378_SMP_MIC_PDE11_REQ_PS(2),
		.act_reg = WCD9378_SMP_MIC_PDE11_ACT_PS(2),
		.hpf_reg = WCD9378_ANA_TX_CH3_HPF,
		.hpf_mask = WCD9378_ANA_TX_CH3_HPF3_INIT,
	},
};

/* ADC2 fed from AMIC2 runs through the SmartJACK function instead */
static const struct wcd9378_smp_fn wcd9378_smp_jack_adc2 = {
	.usage_reg = WCD9378_SMP_JACK_IT31_USAGE,
	.micb_reg = WCD9378_SMP_JACK_IT31_MICB,
	.req_reg = WCD9378_SMP_JACK_PDE34_REQ_PS,
	.act_reg = WCD9378_SMP_JACK_PDE34_ACT_PS,
};

/*
 * Measured acoustically on the FP6: the TX gain field steps 1.5 dB per
 * code (+6 dB per 4 codes, +30 dB over the full 0..20 range). The
 * wcd937x-family drivers claim 0.25 dB steps for the same field.
 */
static const DECLARE_TLV_DB_SCALE(analog_gain, 0, 150, 0);

static void wcd9378_reset(struct wcd9378_priv *wcd9378)
{
	gpiod_set_value(wcd9378->reset_gpio, 1);
	usleep_range(20, 30);
	gpiod_set_value(wcd9378->reset_gpio, 0);
	usleep_range(20, 30);
}

/*
 * Activate the SDCA function classes. Without FUNC_ACT the sequencer
 * ignores all PDE power-state requests.
 */
static void wcd9378_class_load(struct snd_soc_component *component)
{
	int i;

	/*
	 * Plain writes, not update_bits, so the 0->1 activation edge
	 * always reaches the hardware regardless of regcache state.
	 * The engine boots from this edge only on a freshly reset
	 * codec; once it dies (bus clock-stop) no register write
	 * revives it, see the TX bus PM hold in wcd9378_bind().
	 */
	snd_soc_component_write(component, WCD9378_SMP_AMP_FUNC_ACT, 0x00);
	snd_soc_component_write(component, WCD9378_SMP_AMP_FUNC_ACT, 0x01);
	usleep_range(20000, 20010);
	snd_soc_component_write(component, WCD9378_SMP_AMP_FUNC_STAT, 0xff);

	snd_soc_component_write(component, WCD9378_SMP_JACK_FUNC_ACT, 0x00);
	snd_soc_component_write(component, WCD9378_SMP_JACK_FUNC_ACT, 0x01);
	usleep_range(30000, 30010);
	snd_soc_component_update_bits(component, WCD9378_CMT_GRP_MASK,
				      0xff, 0x02);
	snd_soc_component_write(component, WCD9378_SMP_JACK_FUNC_STAT, 0xff);

	for (i = 0; i < 3; i++) {
		snd_soc_component_write(component,
					WCD9378_SMP_MIC_FUNC_ACT(i), 0x00);
		snd_soc_component_write(component,
					WCD9378_SMP_MIC_FUNC_ACT(i), 0x01);
		usleep_range(5000, 5010);
		snd_soc_component_write(component,
					WCD9378_SMP_MIC_FUNC_STAT(i), 0xff);
	}
}

static void wcd9378_io_init(struct snd_soc_component *component)
{
	u32 efuse;

	/* Bandgap and analog master bias, with precharge pulse */
	efuse = snd_soc_component_read(component, WCD9378_EFUSE_REG_16);
	snd_soc_component_update_bits(component, WCD9378_MBHC_CTL_SPARE_1,
				      0x03, efuse == 0 ? 0x03 : 0x01);
	snd_soc_component_update_bits(component, WCD9378_SLEEP_CTL,
				      WCD9378_SLEEP_CTL_BG_CTL_MASK, 0x0e);
	snd_soc_component_update_bits(component, WCD9378_SLEEP_CTL,
				      WCD9378_SLEEP_CTL_BG_EN,
				      WCD9378_SLEEP_CTL_BG_EN);
	usleep_range(1000, 1010);
	snd_soc_component_update_bits(component, WCD9378_SLEEP_CTL,
				      WCD9378_SLEEP_CTL_LDOL_BG_SEL,
				      WCD9378_SLEEP_CTL_LDOL_BG_SEL);
	usleep_range(1000, 1010);
	snd_soc_component_update_bits(component, WCD9378_BIAS_VBG_FINE_ADJ,
				      0xf0, 0xb0);
	snd_soc_component_update_bits(component, WCD9378_ANA_BIAS,
				      WCD9378_ANA_BIAS_ANALOG_BIAS_EN,
				      WCD9378_ANA_BIAS_ANALOG_BIAS_EN);
	snd_soc_component_update_bits(component, WCD9378_ANA_BIAS,
				      WCD9378_ANA_BIAS_PRECHRG_EN,
				      WCD9378_ANA_BIAS_PRECHRG_EN);
	usleep_range(10000, 10010);
	snd_soc_component_update_bits(component, WCD9378_ANA_BIAS,
				      WCD9378_ANA_BIAS_PRECHRG_EN, 0x00);

	/* TX supporting clocks/dividers */
	snd_soc_component_update_bits(component, WCD9378_CDC_ANA_TX_CLK_CTL,
				      WCD9378_CDC_ANA_TXSCBIAS_CLK_EN,
				      WCD9378_CDC_ANA_TXSCBIAS_CLK_EN);
	snd_soc_component_update_bits(component, WCD9378_TX_COM_TXFE_DIV_CTL,
				      WCD9378_TX_COM_TXFE_DIV_SEQ_BYPASS,
				      WCD9378_TX_COM_TXFE_DIV_SEQ_BYPASS);
	snd_soc_component_update_bits(component, WCD9378_PDM_WD_CTL0,
				      0x18, 0x10);
	snd_soc_component_update_bits(component, WCD9378_PDM_WD_CTL1,
				      0x18, 0x10);

	/* Micbias LDO driver bias */
	snd_soc_component_update_bits(component, WCD9378_MICB1_TEST_CTL_2,
				      0x07, 0x01);
	snd_soc_component_update_bits(component, WCD9378_MICB2_TEST_CTL_2,
				      0x07, 0x01);
	snd_soc_component_update_bits(component, WCD9378_MICB3_TEST_CTL_2,
				      0x07, 0x01);

	/* RX defaults (harmless while RX is unimplemented) */
	snd_soc_component_update_bits(component, WCD9378_HPH_RDAC_HD2_CTL_L,
				      0x0f, 0x04);
	snd_soc_component_update_bits(component, WCD9378_HPH_RDAC_HD2_CTL_R,
				      0x0f, 0x04);
	snd_soc_component_update_bits(component, WCD9378_HPH_RDAC_GAIN_CTL,
				      0xf0, 0x50);
	snd_soc_component_update_bits(component, WCD9378_HPH_UP_T0,
				      0x07, 0x05);
	snd_soc_component_update_bits(component, WCD9378_HPH_UP_T9,
				      0x07, 0x05);
	snd_soc_component_update_bits(component, WCD9378_HPH_DN_T0,
				      0x07, 0x06);
	snd_soc_component_update_bits(component, WCD9378_CP_CP_DTOP_CTRL_9,
				      WCD9378_CP_DISABLE_TWAIT,
				      WCD9378_CP_DISABLE_TWAIT);

	/* SmartMIC function N powers the micbias SMx_MB_SEL points at */
	snd_soc_component_update_bits(component, WCD9378_SM0_MB_SEL,
				      WCD9378_SM_MB_SEL_MASK, 0x01);
	snd_soc_component_update_bits(component, WCD9378_SM1_MB_SEL,
				      WCD9378_SM_MB_SEL_MASK, 0x02);
	snd_soc_component_update_bits(component, WCD9378_SM2_MB_SEL,
				      WCD9378_SM_MB_SEL_MASK, 0x03);
	snd_soc_component_update_bits(component, WCD9378_SYS_USAGE_CTRL,
				      WCD9378_SYS_USAGE_CTRL_MASK, 0x00);

	wcd9378_class_load(component);
}

/*
 * Derive the sys-usage capability bit for an ADC from its input mux.
 * Only combinations the canned profiles cover are usable.
 */
static int wcd9378_sys_usage_bit_get(struct snd_soc_component *component,
				     int adc, bool *is_jack)
{
	u32 val;

	*is_jack = false;

	switch (adc) {
	case 0:
		val = snd_soc_component_read(component, WCD9378_TX_NEW_CH12_MUX) &
			WCD9378_TX_NEW_CH12_MUX_CH1_SEL_MASK;
		if (val == 0x01)
			return WCD9378_SYS_USAGE_TX0_AMIC1;
		if (val == 0x02)
			return WCD9378_SYS_USAGE_TX0_AMIC2;
		break;
	case 1:
		val = (snd_soc_component_read(component, WCD9378_TX_NEW_CH12_MUX) &
			WCD9378_TX_NEW_CH12_MUX_CH2_SEL_MASK) >> 3;
		if (val == 0x02) {
			*is_jack = true;
			return WCD9378_SYS_USAGE_TX1_AMIC2;
		}
		if (val == 0x03)
			return WCD9378_SYS_USAGE_TX1_AMIC3;
		break;
	case 2:
		val = snd_soc_component_read(component, WCD9378_TX_NEW_CH34_MUX) &
			WCD9378_TX_NEW_CH34_MUX_CH3_SEL_MASK;
		if (val == 0x01)
			return WCD9378_SYS_USAGE_TX2_AMIC1;
		if (val == 0x03)
			return WCD9378_SYS_USAGE_TX2_AMIC4;
		break;
	}

	dev_err(component->dev,
		"ADC%d input mux selection not supported by any sys-usage profile\n",
		adc + 1);
	return -EINVAL;
}

static int wcd9378_sys_usage_update(struct snd_soc_component *component,
				    int bit, bool enable)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	int i, ret = 0;

	mutex_lock(&wcd9378->sys_usage_lock);

	if (!enable) {
		clear_bit(bit, &wcd9378->sys_usage_mask);
		goto out_unlock;
	}

	set_bit(bit, &wcd9378->sys_usage_mask);

	if ((wcd9378_sys_usage_profiles[wcd9378->sys_usage] &
	     wcd9378->sys_usage_mask) == wcd9378->sys_usage_mask)
		goto out_unlock;

	for (i = 0; i < ARRAY_SIZE(wcd9378_sys_usage_profiles); i++) {
		if ((wcd9378_sys_usage_profiles[i] & wcd9378->sys_usage_mask) ==
		    wcd9378->sys_usage_mask)
			break;
	}

	if (i == ARRAY_SIZE(wcd9378_sys_usage_profiles)) {
		clear_bit(bit, &wcd9378->sys_usage_mask);
		dev_err(component->dev,
			"no sys-usage profile covers active paths (mask %#lx)\n",
			wcd9378->sys_usage_mask);
		ret = -EINVAL;
		goto out_unlock;
	}

	wcd9378->sys_usage = i;
	snd_soc_component_update_bits(component, WCD9378_SYS_USAGE_CTRL,
				      WCD9378_SYS_USAGE_CTRL_MASK, i);

out_unlock:
	mutex_unlock(&wcd9378->sys_usage_lock);
	return ret;
}

static u32 wcd9378_get_mode_val(struct wcd9378_priv *wcd9378, int adc)
{
	switch (wcd9378->tx_mode[adc]) {
	case 1:
		return WCD9378_ADC_USAGE_HIFI;
	case 2:
		return WCD9378_ADC_USAGE_LO_HIF;
	case 4:
		return WCD9378_ADC_USAGE_LP;
	case 0: /* ADC_INVALID (unset) */
	case 3:
	default:
		return WCD9378_ADC_USAGE_NORMAL;
	}
}

/*
 * Indicate the bus clock to the codec through the standard SCP
 * BusClock_Base/Scale registers. The TX sequencers clock off the
 * SoundWire bus clock and stall without this; the downstream driver
 * writes these on every capture start and clears them on the last
 * teardown.
 */
/* Actual bus clock is half the SoundWire double-rate frequency */
static unsigned int wcd9378_tx_bus_clk(struct wcd9378_priv *wcd9378)
{
	return wcd9378->tx_sdw_dev->bus->params.curr_dr_freq / 2;
}

static void wcd9378_swr_clk_indicate(struct wcd9378_priv *wcd9378, bool enable)
{
	struct sdw_slave *tx = wcd9378->tx_sdw_dev;
	u8 scale;

	if (enable) {
		if (wcd9378_tx_bus_clk(wcd9378) >= 9600000)
			scale = WCD9378_SWRS_CLK_SCALE_DIV2;
		else
			scale = WCD9378_SWRS_CLK_SCALE_DIV4;

		/*
		 * The downstream master broadcasts HOST_CLK_DIV2_CTL = 0x01
		 * (both banks) on every capture start; the sequencer does not
		 * power up without it.
		 */
		sdw_write(tx, WCD9378_SWRS_SCP_HOST_CLK_DIV2_CTL(0), 0x01);
		sdw_write(tx, WCD9378_SWRS_SCP_HOST_CLK_DIV2_CTL(1), 0x01);
		sdw_write(tx, WCD9378_SWRS_SCP_BASE_CLK,
			  WCD9378_SWRS_BASE_CLK_19P2MHZ);
		sdw_write(tx, WCD9378_SWRS_SCP_BUSCLK_SCALE_BANK0, scale);
		sdw_write(tx, WCD9378_SWRS_SCP_BUSCLK_SCALE_BANK1, scale);
		sdw_write(tx, SDW_SCP_COMMIT, 0x02);
	} else {
		sdw_write(tx, WCD9378_SWRS_SCP_BASE_CLK, 0x00);
		sdw_write(tx, WCD9378_SWRS_SCP_BUSCLK_SCALE_BANK0, 0x00);
		sdw_write(tx, WCD9378_SWRS_SCP_BUSCLK_SCALE_BANK1, 0x00);
	}
}

#define WCD9378_SYS_USAGE_TX_MASK	(BIT(WCD9378_SYS_USAGE_TX2_AMIC4) | \
					 BIT(WCD9378_SYS_USAGE_TX2_AMIC1) | \
					 BIT(WCD9378_SYS_USAGE_TX1_AMIC3) | \
					 BIT(WCD9378_SYS_USAGE_TX1_AMIC2) | \
					 BIT(WCD9378_SYS_USAGE_TX0_AMIC2) | \
					 BIT(WCD9378_SYS_USAGE_TX0_AMIC1))

#define WCD9378_SYS_USAGE_RX_MASK	(BIT(WCD9378_SYS_USAGE_RX2_EAR) | \
					 BIT(WCD9378_SYS_USAGE_RX2_AUX) | \
					 BIT(WCD9378_SYS_USAGE_RX1_AUX) | \
					 BIT(WCD9378_SYS_USAGE_RX0_EAR) | \
					 BIT(WCD9378_SYS_USAGE_RX0_RX1_HPH))

#define WCD9378_SYS_USAGE_ACTIVE_MASK	(WCD9378_SYS_USAGE_TX_MASK | \
					 WCD9378_SYS_USAGE_RX_MASK)

static int wcd9378_wait_pde_ps(struct snd_soc_component *component,
			       u32 act_reg, u8 target_ps, const char *name)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	int retries = 20;
	u32 val;

	do {
		val = snd_soc_component_read(component, act_reg);
		if (val == target_ps)
			return 0;
		usleep_range(500, 510);
	} while (--retries);

	dev_warn(component->dev,
		 "%s sequencer not in PS%u (act_ps %#x, bus %u Hz)\n",
		 name, target_ps, val,
		 wcd9378->tx_sdw_dev->bus->params.curr_dr_freq);
	return -ETIMEDOUT;
}

static int wcd9378_tx_sequencer_enable(struct snd_soc_dapm_widget *w,
				       struct snd_kcontrol *kcontrol,
				       int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	const struct wcd9378_smp_fn *fn;
	int adc = w->shift;
	bool is_jack = false;
	int sys_bit;
	u32 val;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		sys_bit = wcd9378_sys_usage_bit_get(component, adc, &is_jack);
		if (sys_bit < 0)
			return sys_bit;

		/*
		 * Latch the profile bit and the target function: the input
		 * mux can be rewritten while the path is powered, and
		 * power-down must tear down what was actually powered up.
		 */
		wcd9378->tx_sys_bit[adc] = sys_bit;
		wcd9378->tx_is_jack[adc] = is_jack;
		if (is_jack)
			fn = &wcd9378_smp_jack_adc2;
		else
			fn = &wcd9378_smp_mic[adc];

		if (wcd9378_sys_usage_update(component, sys_bit, true))
			return -EINVAL;

		/*
		 * NORMAL/HIFI ADC modes need a 9.6 MHz bus clock; on a
		 * 4.8 MHz bus only the LP mode is valid and anything else
		 * makes the sequencer refuse to power up.
		 */
		if (wcd9378_tx_bus_clk(wcd9378) < 9600000)
			val = WCD9378_ADC_USAGE_LP;
		else
			val = wcd9378_get_mode_val(wcd9378, adc);

		snd_soc_component_update_bits(component, fn->usage_reg, 0xff, val);
		if (fn->hpf_reg)
			snd_soc_component_update_bits(component, fn->hpf_reg,
						      fn->hpf_mask, fn->hpf_mask);
		snd_soc_component_update_bits(component, fn->req_reg, 0xff,
					      WCD9378_PDE_PS0_ON);
		usleep_range(800, 810);

		wcd9378_swr_clk_indicate(wcd9378, true);

		if (fn->hpf_reg)
			snd_soc_component_update_bits(component, fn->hpf_reg,
						      fn->hpf_mask, 0x00);

		/* Wait for the sequencer to reach PS0 */
		wcd9378_wait_pde_ps(component, fn->act_reg, WCD9378_PDE_PS0_ON,
				    adc == 0 ? "TX0" : (adc == 1 ? "TX1" : "TX2"));
		break;
	case SND_SOC_DAPM_POST_PMD:
		sys_bit = wcd9378->tx_sys_bit[adc];
		if (sys_bit < 0)
			break;
		if (wcd9378->tx_is_jack[adc])
			fn = &wcd9378_smp_jack_adc2;
		else
			fn = &wcd9378_smp_mic[adc];

		snd_soc_component_update_bits(component, fn->usage_reg, 0xff,
					      WCD9378_ADC_USAGE_OFF);
		if (fn->hpf_reg)
			snd_soc_component_update_bits(component, fn->hpf_reg,
						      fn->hpf_mask, 0x00);
		snd_soc_component_update_bits(component, fn->req_reg, 0xff,
					      WCD9378_PDE_PS3_OFF);
		usleep_range(800, 810);
		wcd9378_sys_usage_update(component, sys_bit, false);
		wcd9378->tx_sys_bit[adc] = -1;

		if (!(wcd9378->sys_usage_mask & WCD9378_SYS_USAGE_ACTIVE_MASK))
			wcd9378_swr_clk_indicate(wcd9378, false);
		break;
	}

	return 0;
}

static bool wcd9378_hph_is_class_ab(u32 hph_mode)
{
	switch (hph_mode) {
	case CLS_AB:
	case CLS_AB_HIFI:
	case CLS_AB_LP:
	case CLS_AB_LOHIFI:
		return true;
	default:
		return false;
	}
}

static u8 wcd9378_get_hph_pwr_level(u32 hph_mode)
{
	switch (hph_mode) {
	case CLS_H_LOHIFI:
	case CLS_AB_LOHIFI:
		return WCD9378_HPH_PWR_LOHIFI;
	case CLS_H_LP:
	case CLS_AB_LP:
		return WCD9378_HPH_PWR_LP;
	case CLS_H_HIFI:
	case CLS_AB_HIFI:
		return WCD9378_HPH_PWR_HIFI;
	case CLS_H_ULP:
	case CLS_AB:
	case CLS_H_INVALID:
	default:
		return WCD9378_HPH_PWR_ULP;
	}
}

static void wcd9378_hph_set_channel_volume(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	u8 msb, lsb;

	if (wcd9378->comp1_enable || wcd9378->comp2_enable)
		return;

	msb = wcd9378->hph_gain >> 8;
	lsb = wcd9378->hph_gain & 0xff;

	regmap_write(wcd9378->regmap, WCD9378_SMP_JACK_FU42_CH_VOL_CH1_MSB, msb);
	regmap_write(wcd9378->regmap, WCD9378_SMP_JACK_FU42_CH_VOL_CH1_LSB, lsb);
	regmap_write(wcd9378->regmap, WCD9378_SMP_JACK_FU42_CH_VOL_CH2_MSB, msb);
	regmap_write(wcd9378->regmap, WCD9378_SMP_JACK_FU42_CH_VOL_CH2_LSB, lsb);
}

static int wcd9378_hph_sequencer_enable(struct snd_soc_dapm_widget *w,
					struct snd_kcontrol *kcontrol,
					int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	bool no_comp = !wcd9378->comp1_enable || !wcd9378->comp2_enable;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		wcd9378_swr_clk_indicate(wcd9378, true);
		regmap_write(wcd9378->regmap, WCD9378_CMT_GRP_MASK, 0x02);

		if (no_comp) {
			snd_soc_component_update_bits(component,
						      WCD9378_HPH_UP_T7,
						      WCD9378_HPH_SEQ_TIME_MASK,
						      0x07);
			snd_soc_component_update_bits(component,
						      WCD9378_HPH_DN_T1,
						      WCD9378_HPH_SEQ_TIME_MASK,
						      0x07);
		}

		if (wcd9378_hph_is_class_ab(wcd9378->hph_mode))
			snd_soc_component_update_bits(component,
						      WCD9378_CP_CP_DTOP_CTRL_14,
						      WCD9378_CP_OVERRIDE_VREF,
						      WCD9378_CP_OVERRIDE_VREF);

		snd_soc_component_update_bits(component,
					      WCD9378_SMP_JACK_IT41_USAGE, 0xff,
					      wcd9378_get_hph_pwr_level(wcd9378->hph_mode));
		snd_soc_component_update_bits(component,
					      WCD9378_SMP_JACK_PDE47_REQ_PS,
					      0xff, WCD9378_PDE_PS0_ON);

		wcd9378_hph_set_channel_volume(component);

		if (no_comp)
			usleep_range(26000, 26100);
		else
			usleep_range(15000, 15100);

		regmap_write(wcd9378->regmap, WCD9378_SMP_JACK_FU42_MUTE_CH1_CN, 0x00);
		regmap_write(wcd9378->regmap, WCD9378_SMP_JACK_FU42_MUTE_CH2_CN, 0x00);
		if (wcd9378->sys_usage == 10)
			regmap_write(wcd9378->regmap, WCD9378_SMP_AMP_FU23_MUTE, 0x00);

		sdw_write(wcd9378->tx_sdw_dev, SDW_SCP_COMMIT, 0x02);

		wcd9378_wait_pde_ps(component, WCD9378_SMP_JACK_PDE47_ACT_PS,
				    WCD9378_PDE_PS0_ON, "HPH");
		break;
	case SND_SOC_DAPM_POST_PMD:
		snd_soc_component_update_bits(component,
					      WCD9378_SMP_JACK_PDE47_REQ_PS,
					      0xff, WCD9378_PDE_PS3_OFF);

		if (no_comp)
			usleep_range(30000, 30100);
		else
			usleep_range(17000, 17100);

		wcd9378_wait_pde_ps(component, WCD9378_SMP_JACK_PDE47_ACT_PS,
				    WCD9378_PDE_PS3_OFF, "HPH");

		if (!(wcd9378->sys_usage_mask & WCD9378_SYS_USAGE_RX_MASK)) {
			regmap_write(wcd9378->regmap,
				     WCD9378_SMP_JACK_FU42_MUTE_CH1_CN, 0x01);
			regmap_write(wcd9378->regmap,
				     WCD9378_SMP_JACK_FU42_MUTE_CH2_CN, 0x01);
			sdw_write(wcd9378->tx_sdw_dev, SDW_SCP_COMMIT, 0x02);
		}

		if (wcd9378_hph_is_class_ab(wcd9378->hph_mode))
			snd_soc_component_update_bits(component,
						      WCD9378_CP_CP_DTOP_CTRL_14,
						      WCD9378_CP_OVERRIDE_VREF, 0);

		if (!(wcd9378->sys_usage_mask & WCD9378_SYS_USAGE_ACTIVE_MASK))
			wcd9378_swr_clk_indicate(wcd9378, false);
		break;
	}

	return 0;
}

static int wcd9378_sa_sequencer_enable(struct snd_soc_dapm_widget *w,
				       struct snd_kcontrol *kcontrol,
				       int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		wcd9378_swr_clk_indicate(wcd9378, true);
		snd_soc_component_update_bits(component,
					      WCD9378_SMP_AMP_PDE23_REQ_PS,
					      0xff, WCD9378_PDE_PS0_ON);
		usleep_range(8600, 8610);

		regmap_write(wcd9378->regmap, WCD9378_SMP_AMP_FU23_MUTE, 0x00);
		if (wcd9378->sys_usage == 10) {
			regmap_write(wcd9378->regmap,
				     WCD9378_SMP_JACK_FU42_MUTE_CH1, 0x00);
			regmap_write(wcd9378->regmap,
				     WCD9378_SMP_JACK_FU42_MUTE_CH2, 0x00);
		}
		wcd9378_wait_pde_ps(component, WCD9378_SMP_AMP_PDE23_ACT_PS,
				    WCD9378_PDE_PS0_ON, "SA");
		break;
	case SND_SOC_DAPM_POST_PMD:
		if (!(wcd9378->sys_usage_mask & WCD9378_SYS_USAGE_RX_MASK))
			regmap_write(wcd9378->regmap,
				     WCD9378_SMP_AMP_FU23_MUTE, 0x01);

		snd_soc_component_update_bits(component,
					      WCD9378_SMP_AMP_PDE23_REQ_PS,
					      0xff, WCD9378_PDE_PS3_OFF);
		usleep_range(15400, 15410);

		wcd9378_wait_pde_ps(component, WCD9378_SMP_AMP_PDE23_ACT_PS,
				    WCD9378_PDE_PS3_OFF, "SA");

		if (!(wcd9378->sys_usage_mask & WCD9378_SYS_USAGE_ACTIVE_MASK))
			wcd9378_swr_clk_indicate(wcd9378, false);
		break;
	}

	return 0;
}

static int wcd9378_codec_hph_dac_event(struct snd_soc_dapm_widget *w,
				       struct snd_kcontrol *kcontrol,
				       int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	bool is_right = w->shift;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		if (wcd9378_sys_usage_update(component,
					     WCD9378_SYS_USAGE_RX0_RX1_HPH,
					     true))
			return -EINVAL;

		snd_soc_component_update_bits(component, WCD9378_HPH_OCP_CTL,
					      WCD9378_HPH_OCP_FSM_EN |
					      WCD9378_HPH_SCD_OP_EN,
					      WCD9378_HPH_OCP_FSM_EN |
					      WCD9378_HPH_SCD_OP_EN);
		snd_soc_component_update_bits(component,
					      WCD9378_CDC_HPH_GAIN_CTL,
					      is_right ? WCD9378_CDC_HPHR_RX_EN :
							 WCD9378_CDC_HPHL_RX_EN,
					      is_right ? WCD9378_CDC_HPHR_RX_EN :
							 WCD9378_CDC_HPHL_RX_EN);
		snd_soc_component_update_bits(component,
					      WCD9378_HPH_RDAC_CLK_CTL1,
					      WCD9378_HPH_OPAMP_CHOP_CLK_EN, 0);

		if (is_right && wcd9378->comp2_enable)
			snd_soc_component_update_bits(component,
						      WCD9378_CDC_COMP_CTL_0,
						      WCD9378_CDC_HPHR_COMP_EN,
						      WCD9378_CDC_HPHR_COMP_EN);
		else if (!is_right && wcd9378->comp1_enable)
			snd_soc_component_update_bits(component,
						      WCD9378_CDC_COMP_CTL_0,
						      WCD9378_CDC_HPHL_COMP_EN,
						      WCD9378_CDC_HPHL_COMP_EN);
		break;
	case SND_SOC_DAPM_POST_PMD:
		snd_soc_component_update_bits(component, WCD9378_HPH_OCP_CTL,
					      WCD9378_HPH_OCP_FSM_EN |
					      WCD9378_HPH_SCD_OP_EN, 0);

		if (is_right &&
		    !test_bit(WCD9378_SYS_USAGE_RX1_AUX, &wcd9378->sys_usage_mask))
			snd_soc_component_update_bits(component,
						      WCD9378_CDC_HPH_GAIN_CTL,
						      WCD9378_CDC_HPHR_RX_EN, 0);
		else if (!is_right &&
			 !test_bit(WCD9378_SYS_USAGE_RX0_EAR,
				   &wcd9378->sys_usage_mask))
			snd_soc_component_update_bits(component,
						      WCD9378_CDC_HPH_GAIN_CTL,
						      WCD9378_CDC_HPHL_RX_EN, 0);

		if (is_right && wcd9378->comp2_enable)
			snd_soc_component_update_bits(component,
						      WCD9378_CDC_COMP_CTL_0,
						      WCD9378_CDC_HPHR_COMP_EN, 0);
		else if (!is_right && wcd9378->comp1_enable)
			snd_soc_component_update_bits(component,
						      WCD9378_CDC_COMP_CTL_0,
						      WCD9378_CDC_HPHL_COMP_EN, 0);
		break;
	}

	return 0;
}

static int wcd9378_codec_enable_hph_pa(struct snd_soc_dapm_widget *w,
				       struct snd_kcontrol *kcontrol,
				       int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		if (wcd9378->wcd_mbhc)
			wcd_mbhc_event_notify(wcd9378->wcd_mbhc,
					      w->shift ? WCD_EVENT_PRE_HPHR_PA_ON :
							 WCD_EVENT_PRE_HPHL_PA_ON);
		break;
	case SND_SOC_DAPM_POST_PMD:
		wcd9378_sys_usage_update(component,
					 WCD9378_SYS_USAGE_RX0_RX1_HPH, false);
		if (wcd9378->wcd_mbhc)
			wcd_mbhc_event_notify(wcd9378->wcd_mbhc,
					      w->shift ? WCD_EVENT_POST_HPHR_PA_OFF :
							 WCD_EVENT_POST_HPHL_PA_OFF);
		break;
	}

	return 0;
}

static int wcd9378_codec_ear_dac_event(struct snd_soc_dapm_widget *w,
				       struct snd_kcontrol *kcontrol,
				       int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	bool use_rx2;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		use_rx2 = snd_soc_component_read(component, WCD9378_CDC_AUX_GAIN_CTL) &
			  WCD9378_CDC_AUX_EN;
		wcd9378->ear_using_rx0 = !use_rx2;

		snd_soc_component_update_bits(component, WCD9378_ANA_EAR,
					      WCD9378_ANA_EAR_SHORT_PROT_EN,
					      WCD9378_ANA_EAR_SHORT_PROT_EN);
		if (!use_rx2) {
			if (wcd9378_sys_usage_update(component,
						     WCD9378_SYS_USAGE_RX0_EAR,
						     true))
				return -EINVAL;
			snd_soc_component_update_bits(component,
						      WCD9378_CDC_HPH_GAIN_CTL,
						      WCD9378_CDC_HPHL_RX_EN,
						      WCD9378_CDC_HPHL_RX_EN);
			if (wcd9378->comp1_enable)
				snd_soc_component_update_bits(component,
							      WCD9378_CDC_COMP_CTL_0,
							      WCD9378_CDC_EAR_COMP_EN,
							      WCD9378_CDC_EAR_COMP_EN);
		} else {
			if (wcd9378_sys_usage_update(component,
						     WCD9378_SYS_USAGE_RX2_EAR,
						     true))
				return -EINVAL;
			snd_soc_component_update_bits(component,
						      WCD9378_SEQ_OVRRIDE_CTL0,
						      WCD9378_SEQ_CLASSAB_EN_OVR,
						      WCD9378_SEQ_CLASSAB_EN_OVR);
			snd_soc_component_update_bits(component,
						      WCD9378_CP_CP_DTOP_CTRL_14,
						      WCD9378_CP_OVERRIDE_VREF,
						      WCD9378_CP_OVERRIDE_VREF);
			if (wcd9378->rx2_clk_mode)
				snd_soc_component_update_bits(component,
							      WCD9378_CDC_PATH_MODE,
							      WCD9378_CDC_RX2_CLK_RATE,
							      WCD9378_CDC_RX2_CLK_RATE);
		}
		break;
	case SND_SOC_DAPM_POST_PMD:
		snd_soc_component_update_bits(component, WCD9378_ANA_EAR,
					      WCD9378_ANA_EAR_SHORT_PROT_EN, 0);
		if (wcd9378->ear_using_rx0) {
			if (!test_bit(WCD9378_SYS_USAGE_RX0_RX1_HPH,
				      &wcd9378->sys_usage_mask)) {
				snd_soc_component_update_bits(component,
							      WCD9378_CDC_HPH_GAIN_CTL,
							      WCD9378_CDC_HPHL_RX_EN,
							      0);
				if (wcd9378->comp1_enable)
					snd_soc_component_update_bits(component,
								      WCD9378_CDC_COMP_CTL_0,
								      WCD9378_CDC_EAR_COMP_EN,
								      0);
			}
		} else {
			snd_soc_component_update_bits(component,
						      WCD9378_SEQ_OVRRIDE_CTL0,
						      WCD9378_SEQ_CLASSAB_EN_OVR, 0);
			snd_soc_component_update_bits(component,
						      WCD9378_CP_CP_DTOP_CTRL_14,
						      WCD9378_CP_OVERRIDE_VREF, 0);
		}
		break;
	}

	return 0;
}

static int wcd9378_codec_enable_ear_pa(struct snd_soc_dapm_widget *w,
				       struct snd_kcontrol *kcontrol,
				       int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	if (event == SND_SOC_DAPM_POST_PMD) {
		wcd9378_sys_usage_update(component,
					 wcd9378->ear_using_rx0 ?
					 WCD9378_SYS_USAGE_RX0_EAR :
					 WCD9378_SYS_USAGE_RX2_EAR,
					 false);
		wcd9378->ear_using_rx0 = false;
	}

	return 0;
}

static int wcd9378_codec_aux_dac_event(struct snd_soc_dapm_widget *w,
				       struct snd_kcontrol *kcontrol,
				       int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	bool use_rx2;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		use_rx2 = snd_soc_component_read(component, WCD9378_CDC_AUX_GAIN_CTL) &
			  WCD9378_CDC_AUX_EN;
		wcd9378->aux_using_rx1 = !use_rx2;

		snd_soc_component_update_bits(component, WCD9378_AUX_AUXPA,
					      WCD9378_AUX_PA_SHORT_PROT_EN,
					      WCD9378_AUX_PA_SHORT_PROT_EN);
		if (!use_rx2) {
			if (wcd9378_sys_usage_update(component,
						     WCD9378_SYS_USAGE_RX1_AUX,
						     true))
				return -EINVAL;
			snd_soc_component_update_bits(component,
						      WCD9378_CDC_HPH_GAIN_CTL,
						      WCD9378_CDC_HPHR_RX_EN,
						      WCD9378_CDC_HPHR_RX_EN);
		} else {
			if (wcd9378_sys_usage_update(component,
						     WCD9378_SYS_USAGE_RX2_AUX,
						     true))
				return -EINVAL;
			if (wcd9378->rx2_clk_mode)
				snd_soc_component_update_bits(component,
							      WCD9378_CDC_PATH_MODE,
							      WCD9378_CDC_RX2_CLK_RATE,
							      WCD9378_CDC_RX2_CLK_RATE);
		}
		break;
	case SND_SOC_DAPM_POST_PMD:
		snd_soc_component_update_bits(component, WCD9378_AUX_AUXPA,
					      WCD9378_AUX_PA_SHORT_PROT_EN, 0);
		if (wcd9378->aux_using_rx1 &&
		    !test_bit(WCD9378_SYS_USAGE_RX0_RX1_HPH,
			      &wcd9378->sys_usage_mask))
			snd_soc_component_update_bits(component,
						      WCD9378_CDC_HPH_GAIN_CTL,
						      WCD9378_CDC_HPHR_RX_EN, 0);
		break;
	}

	return 0;
}

static int wcd9378_codec_enable_aux_pa(struct snd_soc_dapm_widget *w,
				       struct snd_kcontrol *kcontrol,
				       int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	if (event == SND_SOC_DAPM_POST_PMD) {
		wcd9378_sys_usage_update(component,
					 wcd9378->aux_using_rx1 ?
					 WCD9378_SYS_USAGE_RX1_AUX :
					 WCD9378_SYS_USAGE_RX2_AUX,
					 false);
		wcd9378->aux_using_rx1 = false;
	}

	return 0;
}

static int wcd9378_micbias_control(struct snd_soc_component *component,
				   int micb_num, int req)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	int mb_index = micb_num - 1;
	u32 usage_reg;
	u8 usage_val;
	u8 pullup_bit;
	bool notify_on = false;
	bool notify_off = false;

	if (micb_num < MIC_BIAS_1 || micb_num > MIC_BIAS_3)
		return -EINVAL;

	usage_reg = wcd9378_smp_mic[mb_index].micb_reg;
	usage_val = wcd9378->micb_usage_val[mb_index];
	pullup_bit = BIT(mb_index);

	mutex_lock(&wcd9378->micb_lock);

	switch (req) {
	case MICB_ENABLE:
		wcd9378->micb_ref[mb_index]++;
		if (wcd9378->micb_ref[mb_index] == 1) {
			if (micb_num == MIC_BIAS_2) {
				snd_soc_component_update_bits(component,
							      WCD9378_ANA_MICB2_RAMP,
							      WCD9378_ANA_MICB2_RAMP_SHIFT_CTL_MASK,
							      0x0c);
				snd_soc_component_update_bits(component,
							      WCD9378_ANA_MICB2_RAMP,
							      WCD9378_ANA_MICB2_RAMP_EN, 0x00);
				notify_on = true;
			}
			snd_soc_component_update_bits(component, usage_reg,
						      0xff, usage_val);
			if (micb_num == MIC_BIAS_2)
				snd_soc_component_update_bits(component,
							      WCD9378_SMP_JACK_IT31_MICB,
							      0xff, usage_val);
		}
		break;
	case MICB_DISABLE:
		if (wcd9378->micb_ref[mb_index] > 0)
			wcd9378->micb_ref[mb_index]--;
		if (wcd9378->micb_ref[mb_index] == 0 &&
		    wcd9378->pullup_ref[mb_index] > 0) {
			snd_soc_component_update_bits(component,
						      WCD9378_MB_PULLUP_EN,
						      pullup_bit, pullup_bit);
			snd_soc_component_update_bits(component, usage_reg, 0xff,
						      WCD9378_MICB_USAGE_1P8V_OR_PULLUP);
			if (micb_num == MIC_BIAS_2)
				snd_soc_component_update_bits(component,
							      WCD9378_SMP_JACK_IT31_MICB, 0xff,
							      WCD9378_MICB_USAGE_1P8V_OR_PULLUP);
		} else if (wcd9378->micb_ref[mb_index] == 0) {
			snd_soc_component_update_bits(component, usage_reg,
						      0xff, WCD9378_MICB_USAGE_OFF);
			if (micb_num == MIC_BIAS_2) {
				snd_soc_component_update_bits(component,
							      WCD9378_SMP_JACK_IT31_MICB,
							      0xff, WCD9378_MICB_USAGE_OFF);
				snd_soc_component_update_bits(component,
							      WCD9378_ANA_MICB2_RAMP,
							      WCD9378_ANA_MICB2_RAMP_SHIFT_CTL_MASK,
							      0x0c);
				snd_soc_component_update_bits(component,
							      WCD9378_ANA_MICB2_RAMP,
							      WCD9378_ANA_MICB2_RAMP_EN,
							      WCD9378_ANA_MICB2_RAMP_EN);
				notify_off = true;
			}
		}
		break;
	case MICB_PULLUP_ENABLE:
		wcd9378->pullup_ref[mb_index]++;
		if (wcd9378->pullup_ref[mb_index] == 1 &&
		    wcd9378->micb_ref[mb_index] == 0) {
			snd_soc_component_update_bits(component,
						      WCD9378_MB_PULLUP_EN,
						      pullup_bit, pullup_bit);
			snd_soc_component_update_bits(component, usage_reg, 0xff,
						      WCD9378_MICB_USAGE_1P8V_OR_PULLUP);
			if (micb_num == MIC_BIAS_2)
				snd_soc_component_update_bits(component,
							      WCD9378_SMP_JACK_IT31_MICB, 0xff,
							      WCD9378_MICB_USAGE_1P8V_OR_PULLUP);
		}
		break;
	case MICB_PULLUP_DISABLE:
		if (wcd9378->pullup_ref[mb_index] > 0)
			wcd9378->pullup_ref[mb_index]--;
		if (wcd9378->pullup_ref[mb_index] == 0 &&
		    wcd9378->micb_ref[mb_index] == 0) {
			snd_soc_component_update_bits(component,
						      WCD9378_MB_PULLUP_EN, pullup_bit, 0x00);
			snd_soc_component_update_bits(component, usage_reg, 0xff,
						      WCD9378_MICB_USAGE_PULL_DOWN);
			if (micb_num == MIC_BIAS_2)
				snd_soc_component_update_bits(component,
							      WCD9378_SMP_JACK_IT31_MICB, 0xff,
							      WCD9378_MICB_USAGE_PULL_DOWN);
		}
		break;
	}

	mutex_unlock(&wcd9378->micb_lock);

	if (wcd9378->wcd_mbhc) {
		if (notify_on)
			wcd_mbhc_event_notify(wcd9378->wcd_mbhc,
					      WCD_EVENT_POST_MICBIAS_2_ON);
		else if (notify_off)
			wcd_mbhc_event_notify(wcd9378->wcd_mbhc,
					      WCD_EVENT_POST_MICBIAS_2_OFF);
	}

	return 0;
}

static int wcd9378_codec_enable_micbias(struct snd_soc_dapm_widget *w,
					struct snd_kcontrol *kcontrol,
					int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	int micb_num = w->shift;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		wcd9378_micbias_control(component, micb_num, MICB_ENABLE);
		break;
	case SND_SOC_DAPM_POST_PMU:
		usleep_range(1000, 1100);
		if (micb_num == MIC_BIAS_2 && wcd9378->wcd_mbhc)
			wcd_mbhc_event_notify(wcd9378->wcd_mbhc,
					      WCD_EVENT_POST_DAPM_MICBIAS_2_ON);
		break;
	case SND_SOC_DAPM_POST_PMD:
		wcd9378_micbias_control(component, micb_num, MICB_DISABLE);
		if (micb_num == MIC_BIAS_2 && wcd9378->wcd_mbhc)
			wcd_mbhc_event_notify(wcd9378->wcd_mbhc,
					      WCD_EVENT_POST_DAPM_MICBIAS_2_OFF);
		break;
	}

	return 0;
}

static int wcd9378_codec_enable_micbias_pullup(struct snd_soc_dapm_widget *w,
					       struct snd_kcontrol *kcontrol,
					       int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	int micb_num = w->shift;

	switch (event) {
	case SND_SOC_DAPM_PRE_PMU:
		wcd9378_micbias_control(component, micb_num,
					MICB_PULLUP_ENABLE);
		break;
	case SND_SOC_DAPM_POST_PMU:
		usleep_range(1000, 1100);
		break;
	case SND_SOC_DAPM_POST_PMD:
		wcd9378_micbias_control(component, micb_num,
					MICB_PULLUP_DISABLE);
		break;
	}

	return 0;
}

static int wcd9378_connect_port(struct wcd9378_sdw_priv *wcd, u8 port_idx,
				u8 ch_id, bool enable)
{
	struct sdw_port_config *port_config = &wcd->port_config[port_idx - 1];
	const struct wcd_sdw_ch_info *ch_info = &wcd->ch_info[ch_id];
	u8 port_num = ch_info->port_num;
	u8 ch_mask = ch_info->ch_mask;
	u8 mstr_port_num, mstr_ch_mask;
	struct sdw_slave *sdev = wcd->sdev;

	port_config->num = port_num;

	mstr_port_num = sdev->m_port_map[port_num];
	mstr_ch_mask = ch_info->master_ch_mask;

	if (enable) {
		port_config->ch_mask |= ch_mask;
		wcd->master_channel_map[mstr_port_num] |= mstr_ch_mask;
	} else {
		port_config->ch_mask &= ~ch_mask;
		wcd->master_channel_map[mstr_port_num] &= ~mstr_ch_mask;
	}

	return 0;
}

static int wcd9378_get_swr_port(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct soc_mixer_control *mixer = (struct soc_mixer_control *)kcontrol->private_value;
	struct snd_soc_component *comp = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(comp);
	struct wcd9378_sdw_priv *wcd;
	int dai_id = mixer->shift;
	int ch_idx = mixer->reg;

	wcd = wcd9378->sdw_priv[dai_id];
	ucontrol->value.integer.value[0] = wcd->port_enable[ch_idx];

	return 0;
}

static int wcd9378_set_swr_port(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct soc_mixer_control *mixer = (struct soc_mixer_control *)kcontrol->private_value;
	struct snd_soc_component *comp = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(comp);
	struct wcd9378_sdw_priv *wcd;
	int dai_id = mixer->shift;
	int ch_idx = mixer->reg;
	int portidx;
	bool enable;

	wcd = wcd9378->sdw_priv[dai_id];
	portidx = wcd->ch_info[ch_idx].port_num;

	enable = ucontrol->value.integer.value[0];

	if (enable == wcd->port_enable[ch_idx]) {
		wcd9378_connect_port(wcd, portidx, ch_idx, enable);
		return 0;
	}

	wcd->port_enable[ch_idx] = enable;
	wcd9378_connect_port(wcd, portidx, ch_idx, enable);

	return 1;
}

static int wcd9378_get_compander(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	struct soc_mixer_control *mc = (struct soc_mixer_control *)kcontrol->private_value;

	ucontrol->value.integer.value[0] = mc->shift ?
		wcd9378->comp2_enable : wcd9378->comp1_enable;

	return 0;
}

static int wcd9378_set_compander(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	struct wcd9378_sdw_priv *wcd = wcd9378->sdw_priv[AIF1_PB];
	struct soc_mixer_control *mc = (struct soc_mixer_control *)kcontrol->private_value;
	bool enable = ucontrol->value.integer.value[0];
	bool *state = mc->shift ? &wcd9378->comp2_enable : &wcd9378->comp1_enable;
	int portidx;

	if (enable == *state)
		return 0;

	*state = enable;
	portidx = wcd->ch_info[mc->reg].port_num;
	wcd9378_connect_port(wcd, portidx, mc->reg, enable);

	return 1;
}

static int wcd9378_rx_hph_mode_get(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	ucontrol->value.enumerated.item[0] = wcd9378->hph_mode;

	return 0;
}

static int wcd9378_rx_hph_mode_put(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	u32 mode = ucontrol->value.enumerated.item[0];

	if (wcd9378->hph_mode == mode)
		return 0;

	wcd9378->hph_mode = mode;

	return 1;
}

static int wcd9378_hph_get_gain(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	u16 offset = (u16)(0 - wcd9378->hph_gain);

	ucontrol->value.integer.value[0] = offset / 0x180;

	return 0;
}

static int wcd9378_hph_put_gain(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	u16 val = (u16)(0 - ucontrol->value.integer.value[0] * 0x180);

	if (wcd9378->hph_gain == val)
		return 0;

	wcd9378->hph_gain = val;

	return 1;
}

static int wcd9378_rx2_mode_get(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	ucontrol->value.enumerated.item[0] = wcd9378->rx2_clk_mode ? 0 : 1;

	return 0;
}

static int wcd9378_rx2_mode_put(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	u32 mode = ucontrol->value.enumerated.item[0] ?
		   RX2_NORMAL_MODE : RX2_HP_MODE;

	if (wcd9378->rx2_clk_mode == mode)
		return 0;

	wcd9378->rx2_clk_mode = mode;

	return 1;
}

static int wcd9378_ear_pa_gain_get(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	int gain;

	gain = snd_soc_component_read(component, WCD9378_ANA_EAR_COMPANDER_CTL) &
	       WCD9378_ANA_EAR_GAIN_MASK;
	ucontrol->value.enumerated.item[0] = gain >> 2;

	return 0;
}

static int wcd9378_ear_pa_gain_put(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	int val = ucontrol->value.integer.value[0];

	if (val < 0 || val > 0x10)
		return -EINVAL;

	return snd_soc_component_update_bits(component,
					     WCD9378_ANA_EAR_COMPANDER_CTL,
					     WCD9378_ANA_EAR_GAIN_MASK,
					     val << 2);
}

static int wcd9378_aux_pa_gain_get(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	int gain;

	gain = snd_soc_component_read(component, WCD9378_AUX_INT_MISC) &
	       WCD9378_AUX_PA_GAIN_MASK;
	ucontrol->value.enumerated.item[0] = gain;

	return 0;
}

static int wcd9378_aux_pa_gain_put(struct snd_kcontrol *kcontrol,
				   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	int val = ucontrol->value.integer.value[0];

	if (val < 0 || val > 0x08)
		return -EINVAL;

	return snd_soc_component_update_bits(component, WCD9378_AUX_INT_MISC,
					     WCD9378_AUX_PA_GAIN_MASK, val);
}

static int wcd9378_tx_mode_get(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	struct soc_enum *e = (struct soc_enum *)kcontrol->private_value;
	int adc = e->shift_l;

	ucontrol->value.enumerated.item[0] = wcd9378->tx_mode[adc];

	return 0;
}

static int wcd9378_tx_mode_put(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	struct soc_enum *e = (struct soc_enum *)kcontrol->private_value;
	int adc = e->shift_l;
	u32 mode_val = ucontrol->value.enumerated.item[0];

	if (mode_val == wcd9378->tx_mode[adc])
		return 0;

	wcd9378->tx_mode[adc] = mode_val;

	return 1;
}

static const char * const tx_mode_mux_text[] = {
	"ADC_INVALID", "ADC_HIFI", "ADC_LO_HIF", "ADC_NORMAL", "ADC_LP",
};

static const struct soc_enum tx0_mode_enum =
	SOC_ENUM_SINGLE(SND_SOC_NOPM, 0, ARRAY_SIZE(tx_mode_mux_text),
			tx_mode_mux_text);
static const struct soc_enum tx1_mode_enum =
	SOC_ENUM_SINGLE(SND_SOC_NOPM, 1, ARRAY_SIZE(tx_mode_mux_text),
			tx_mode_mux_text);
static const struct soc_enum tx2_mode_enum =
	SOC_ENUM_SINGLE(SND_SOC_NOPM, 2, ARRAY_SIZE(tx_mode_mux_text),
			tx_mode_mux_text);

static const char * const rx2_mode_text[] = {
	"RX2_HP_MODE", "RX2_NORMAL_MODE",
};

static const struct soc_enum rx2_mode_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(rx2_mode_text), rx2_mode_text);

static const char * const rx_hph_mode_mux_text[] = {
	"CLS_H_INVALID", "CLS_H_HIFI", "CLS_H_LP", "CLS_AB", "CLS_H_LOHIFI",
	"CLS_H_ULP", "CLS_AB_HIFI", "CLS_AB_LP", "CLS_AB_LOHIFI",
};

static const struct soc_enum rx_hph_mode_mux_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(rx_hph_mode_mux_text),
			    rx_hph_mode_mux_text);

static const char * const ear_pa_gain_text[] = {
	"GAIN_6DB", "GAIN_4P5DB", "GAIN_3DB", "GAIN_1P5DB", "GAIN_0DB",
	"GAIN_M1P5DB", "GAIN_M3DB", "GAIN_M4P5DB", "GAIN_M6DB",
	"GAIN_M7P5DB", "GAIN_M9DB", "GAIN_M10P5DB", "GAIN_M12DB",
	"GAIN_M13P5DB", "GAIN_M15DB", "GAIN_M16P5DB", "GAIN_M18DB",
};

static const struct soc_enum ear_pa_gain_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(ear_pa_gain_text), ear_pa_gain_text);

static const char * const aux_pa_gain_text[] = {
	"GAIN_6DB", "GAIN_4P5DB", "GAIN_3DB", "GAIN_1P5DB", "GAIN_0DB",
	"GAIN_M1P5DB", "GAIN_M3DB", "GAIN_M4P5DB", "GAIN_M6DB",
};

static const struct soc_enum aux_pa_gain_enum =
	SOC_ENUM_SINGLE_EXT(ARRAY_SIZE(aux_pa_gain_text), aux_pa_gain_text);

static const struct snd_kcontrol_new wcd9378_snd_controls[] = {
	SOC_SINGLE_EXT("HPHL_COMP Switch", WCD9378_COMP_L, 0, 1, 0,
		       wcd9378_get_compander, wcd9378_set_compander),
	SOC_SINGLE_EXT("HPHR_COMP Switch", WCD9378_COMP_R, 1, 1, 0,
		       wcd9378_get_compander, wcd9378_set_compander),

	SOC_ENUM_EXT("RX2 Mode", rx2_mode_enum,
		     wcd9378_rx2_mode_get, wcd9378_rx2_mode_put),
	SOC_ENUM_EXT("RX HPH Mode", rx_hph_mode_mux_enum,
		     wcd9378_rx_hph_mode_get, wcd9378_rx_hph_mode_put),
	SOC_SINGLE_EXT("HPH Volume", SND_SOC_NOPM, 0, 0x14, 0,
		       wcd9378_hph_get_gain, wcd9378_hph_put_gain),
	SOC_ENUM_EXT("EAR_PA Gain", ear_pa_gain_enum,
		     wcd9378_ear_pa_gain_get, wcd9378_ear_pa_gain_put),
	SOC_ENUM_EXT("AUX_PA Gain", aux_pa_gain_enum,
		     wcd9378_aux_pa_gain_get, wcd9378_aux_pa_gain_put),

	SOC_SINGLE_TLV("ADC1 Volume", WCD9378_ANA_TX_CH1, 0, 20, 0,
		       analog_gain),
	SOC_SINGLE_TLV("ADC2 Volume", WCD9378_ANA_TX_CH2, 0, 20, 0,
		       analog_gain),
	SOC_SINGLE_TLV("ADC3 Volume", WCD9378_ANA_TX_CH3, 0, 20, 0,
		       analog_gain),

	SOC_ENUM_EXT("TX0 MODE", tx0_mode_enum,
		     wcd9378_tx_mode_get, wcd9378_tx_mode_put),
	SOC_ENUM_EXT("TX1 MODE", tx1_mode_enum,
		     wcd9378_tx_mode_get, wcd9378_tx_mode_put),
	SOC_ENUM_EXT("TX2 MODE", tx2_mode_enum,
		     wcd9378_tx_mode_get, wcd9378_tx_mode_put),

	SOC_SINGLE_EXT("HPHL Switch", WCD9378_HPH_L, AIF1_PB, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),
	SOC_SINGLE_EXT("HPHR Switch", WCD9378_HPH_R, AIF1_PB, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),
	SOC_SINGLE_EXT("LO Switch", WCD9378_LO, AIF1_PB, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),
	SOC_SINGLE_EXT("CLSH PA Switch", WCD9378_CLSH, AIF1_PB, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),
	SOC_SINGLE_EXT("ADC1 Switch", WCD9378_ADC1, AIF1_CAP, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),
	SOC_SINGLE_EXT("ADC2 Switch", WCD9378_ADC2, AIF1_CAP, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),
	SOC_SINGLE_EXT("ADC3 Switch", WCD9378_ADC3, AIF1_CAP, 1, 0,
		       wcd9378_get_swr_port, wcd9378_set_swr_port),
};

static const char * const adc1_mux_text[] = {
	"CH1_AMIC_DISABLE", "CH1_AMIC1", "CH1_AMIC2", "CH1_AMIC3", "CH1_AMIC4",
};

static const char * const adc2_mux_text[] = {
	"CH2_AMIC_DISABLE", "CH2_AMIC1", "CH2_AMIC2", "CH2_AMIC3", "CH2_AMIC4",
};

static const char * const adc3_mux_text[] = {
	"CH3_AMIC_DISABLE", "CH3_AMIC1", "CH3_AMIC3", "CH3_AMIC4",
};

static const struct soc_enum adc1_mux_enum =
	SOC_ENUM_SINGLE(WCD9378_TX_NEW_CH12_MUX, 0,
			ARRAY_SIZE(adc1_mux_text), adc1_mux_text);
static const struct soc_enum adc2_mux_enum =
	SOC_ENUM_SINGLE(WCD9378_TX_NEW_CH12_MUX, 3,
			ARRAY_SIZE(adc2_mux_text), adc2_mux_text);
static const struct soc_enum adc3_mux_enum =
	SOC_ENUM_SINGLE(WCD9378_TX_NEW_CH34_MUX, 0,
			ARRAY_SIZE(adc3_mux_text), adc3_mux_text);

static const struct snd_kcontrol_new adc1_mux = SOC_DAPM_ENUM("ADC1 MUX", adc1_mux_enum);
static const struct snd_kcontrol_new adc2_mux = SOC_DAPM_ENUM("ADC2 MUX", adc2_mux_enum);
static const struct snd_kcontrol_new adc3_mux = SOC_DAPM_ENUM("ADC3 MUX", adc3_mux_enum);

static const char * const ear_mux_text[] = {
	"RX0", "RX2",
};

static const char * const aux_mux_text[] = {
	"RX1", "RX2",
};

static const struct soc_enum ear_mux_enum =
	SOC_ENUM_SINGLE(WCD9378_CDC_AUX_GAIN_CTL, 0,
			ARRAY_SIZE(ear_mux_text), ear_mux_text);
static const struct soc_enum aux_mux_enum =
	SOC_ENUM_SINGLE(WCD9378_CDC_AUX_GAIN_CTL, 0,
			ARRAY_SIZE(aux_mux_text), aux_mux_text);

static const struct snd_kcontrol_new ear_mux = SOC_DAPM_ENUM("EAR Mux", ear_mux_enum);
static const struct snd_kcontrol_new aux_mux = SOC_DAPM_ENUM("AUX Mux", aux_mux_enum);

static const struct snd_kcontrol_new dac1_switch[] = {
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0),
};
static const struct snd_kcontrol_new dac2_switch[] = {
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0),
};
static const struct snd_kcontrol_new ear_mixer_switch[] = {
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0),
};
static const struct snd_kcontrol_new aux_mixer_switch[] = {
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0),
};
static const struct snd_kcontrol_new hphl_rdac_switch[] = {
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0),
};
static const struct snd_kcontrol_new hphr_rdac_switch[] = {
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0),
};

static const struct snd_kcontrol_new tx0_seq_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0);
static const struct snd_kcontrol_new tx1_seq_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0);
static const struct snd_kcontrol_new tx2_seq_switch =
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0);

static const struct snd_soc_dapm_widget wcd9378_dapm_widgets[] = {
	/* Analog mic inputs */
	SND_SOC_DAPM_INPUT("AMIC1"),
	SND_SOC_DAPM_INPUT("AMIC2"),
	SND_SOC_DAPM_INPUT("AMIC3"),
	SND_SOC_DAPM_INPUT("AMIC4"),

	/* RX SoundWire inputs from LPASS RX macro */
	SND_SOC_DAPM_INPUT("IN1_HPHL"),
	SND_SOC_DAPM_INPUT("IN2_HPHR"),
	SND_SOC_DAPM_INPUT("IN3_AUX"),

	/* Supplies */
	SND_SOC_DAPM_SUPPLY("VDD_BUCK", SND_SOC_NOPM, 0, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY_S("CLS_H_PORT", 1, SND_SOC_NOPM, 0, 0, NULL, 0),

	/* ADC input muxes */
	SND_SOC_DAPM_MUX("ADC1 MUX", SND_SOC_NOPM, 0, 0, &adc1_mux),
	SND_SOC_DAPM_MUX("ADC2 MUX", SND_SOC_NOPM, 0, 0, &adc2_mux),
	SND_SOC_DAPM_MUX("ADC3 MUX", SND_SOC_NOPM, 0, 0, &adc3_mux),

	/* SDCA TX sequencers (widget shift = ADC index) */
	SND_SOC_DAPM_MIXER_E("TX0 SEQUENCER", SND_SOC_NOPM, 0, 0,
			     &tx0_seq_switch, 1, wcd9378_tx_sequencer_enable,
			     SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MIXER_E("TX1 SEQUENCER", SND_SOC_NOPM, 1, 0,
			     &tx1_seq_switch, 1, wcd9378_tx_sequencer_enable,
			     SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MIXER_E("TX2 SEQUENCER", SND_SOC_NOPM, 2, 0,
			     &tx2_seq_switch, 1, wcd9378_tx_sequencer_enable,
			     SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),

	/* RX widgets */
	SND_SOC_DAPM_MIXER_E("HPH SEQUENCER", SND_SOC_NOPM, 0, 0,
			     NULL, 0, wcd9378_hph_sequencer_enable,
			     SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_DAC_E("RDAC1", NULL, SND_SOC_NOPM, 0, 0,
			   wcd9378_codec_hph_dac_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_DAC_E("RDAC2", NULL, SND_SOC_NOPM, 1, 0,
			   wcd9378_codec_hph_dac_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MIXER("HPHL_RDAC", SND_SOC_NOPM, 0, 0,
			   hphl_rdac_switch, ARRAY_SIZE(hphl_rdac_switch)),
	SND_SOC_DAPM_MIXER("HPHR_RDAC", SND_SOC_NOPM, 0, 0,
			   hphr_rdac_switch, ARRAY_SIZE(hphr_rdac_switch)),
	SND_SOC_DAPM_PGA_E("HPHL PGA", SND_SOC_NOPM, 0, 0, NULL, 0,
			   wcd9378_codec_enable_hph_pa,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_PGA_E("HPHR PGA", SND_SOC_NOPM, 1, 0, NULL, 0,
			   wcd9378_codec_enable_hph_pa,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),

	SND_SOC_DAPM_MUX("EAR_MUX", SND_SOC_NOPM, 0, 0, &ear_mux),
	SND_SOC_DAPM_MUX("AUX_MUX", SND_SOC_NOPM, 0, 0, &aux_mux),
	SND_SOC_DAPM_MIXER("DAC1", SND_SOC_NOPM, 0, 0,
			   dac1_switch, ARRAY_SIZE(dac1_switch)),
	SND_SOC_DAPM_MIXER("DAC2", SND_SOC_NOPM, 0, 0,
			   dac2_switch, ARRAY_SIZE(dac2_switch)),
	SND_SOC_DAPM_DAC_E("EAR_RDAC", NULL, SND_SOC_NOPM, 0, 0,
			   wcd9378_codec_ear_dac_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_DAC_E("AUX_RDAC", NULL, SND_SOC_NOPM, 0, 0,
			   wcd9378_codec_aux_dac_event,
			   SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MIXER_E("SA SEQUENCER", SND_SOC_NOPM, 0, 0,
			     NULL, 0, wcd9378_sa_sequencer_enable,
			     SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_MIXER("EAR_MIXER", SND_SOC_NOPM, 0, 0,
			   ear_mixer_switch, ARRAY_SIZE(ear_mixer_switch)),
	SND_SOC_DAPM_MIXER("AUX_MIXER", SND_SOC_NOPM, 0, 0,
			   aux_mixer_switch, ARRAY_SIZE(aux_mixer_switch)),
	SND_SOC_DAPM_PGA_E("EAR PGA", SND_SOC_NOPM, 0, 0, NULL, 0,
			   wcd9378_codec_enable_ear_pa,
			   SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_PGA_E("AUX PGA", SND_SOC_NOPM, 0, 0, NULL, 0,
			   wcd9378_codec_enable_aux_pa,
			   SND_SOC_DAPM_POST_PMD),

	/* Micbias supplies (widget shift = micbias number) */
	SND_SOC_DAPM_SUPPLY("MIC BIAS1", SND_SOC_NOPM, MIC_BIAS_1, 0,
			    wcd9378_codec_enable_micbias,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("MIC BIAS2", SND_SOC_NOPM, MIC_BIAS_2, 0,
			    wcd9378_codec_enable_micbias,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("MIC BIAS3", SND_SOC_NOPM, MIC_BIAS_3, 0,
			    wcd9378_codec_enable_micbias,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),

	SND_SOC_DAPM_SUPPLY("VA MIC BIAS1", SND_SOC_NOPM, MIC_BIAS_1, 0,
			    wcd9378_codec_enable_micbias_pullup,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("VA MIC BIAS2", SND_SOC_NOPM, MIC_BIAS_2, 0,
			    wcd9378_codec_enable_micbias_pullup,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_SUPPLY("VA MIC BIAS3", SND_SOC_NOPM, MIC_BIAS_3, 0,
			    wcd9378_codec_enable_micbias_pullup,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMU |
			    SND_SOC_DAPM_POST_PMD),

	/* Outputs towards the SoundWire TX bus / LPASS TX macro */
	SND_SOC_DAPM_OUTPUT("ADC1_OUTPUT"),
	SND_SOC_DAPM_OUTPUT("ADC2_OUTPUT"),
	SND_SOC_DAPM_OUTPUT("ADC3_OUTPUT"),

	/* Analog RX outputs */
	SND_SOC_DAPM_OUTPUT("EAR"),
	SND_SOC_DAPM_OUTPUT("AUX"),
	SND_SOC_DAPM_OUTPUT("HPHL"),
	SND_SOC_DAPM_OUTPUT("HPHR"),
};

static const struct snd_soc_dapm_route wcd9378_audio_map[] = {
	{ "ADC1_OUTPUT", NULL, "TX0 SEQUENCER" },
	{ "TX0 SEQUENCER", "Switch", "ADC1 MUX" },
	{ "ADC1 MUX", "CH1_AMIC1", "AMIC1" },
	{ "ADC1 MUX", "CH1_AMIC2", "AMIC2" },
	{ "ADC1 MUX", "CH1_AMIC3", "AMIC3" },
	{ "ADC1 MUX", "CH1_AMIC4", "AMIC4" },

	{ "ADC2_OUTPUT", NULL, "TX1 SEQUENCER" },
	{ "TX1 SEQUENCER", "Switch", "ADC2 MUX" },
	{ "ADC2 MUX", "CH2_AMIC1", "AMIC1" },
	{ "ADC2 MUX", "CH2_AMIC2", "AMIC2" },
	{ "ADC2 MUX", "CH2_AMIC3", "AMIC3" },
	{ "ADC2 MUX", "CH2_AMIC4", "AMIC4" },

	{ "ADC3_OUTPUT", NULL, "TX2 SEQUENCER" },
	{ "TX2 SEQUENCER", "Switch", "ADC3 MUX" },
	{ "ADC3 MUX", "CH3_AMIC1", "AMIC1" },
	{ "ADC3 MUX", "CH3_AMIC3", "AMIC3" },
	{ "ADC3 MUX", "CH3_AMIC4", "AMIC4" },

	{ "IN1_HPHL", NULL, "VDD_BUCK" },
	{ "IN1_HPHL", NULL, "CLS_H_PORT" },
	{ "HPH SEQUENCER", NULL, "IN1_HPHL" },
	{ "RDAC1", NULL, "HPH SEQUENCER" },
	{ "HPHL_RDAC", "Switch", "RDAC1" },
	{ "HPHL PGA", NULL, "HPHL_RDAC" },
	{ "HPHL", NULL, "HPHL PGA" },

	{ "IN2_HPHR", NULL, "VDD_BUCK" },
	{ "IN2_HPHR", NULL, "CLS_H_PORT" },
	{ "HPH SEQUENCER", NULL, "IN2_HPHR" },
	{ "RDAC2", NULL, "HPH SEQUENCER" },
	{ "HPHR_RDAC", "Switch", "RDAC2" },
	{ "HPHR PGA", NULL, "HPHR_RDAC" },
	{ "HPHR", NULL, "HPHR PGA" },

	{ "IN3_AUX", NULL, "VDD_BUCK" },
	{ "IN3_AUX", NULL, "CLS_H_PORT" },

	{ "EAR_MUX", "RX0", "IN1_HPHL" },
	{ "EAR_MUX", "RX2", "IN3_AUX" },
	{ "DAC1", "Switch", "EAR_MUX" },
	{ "EAR_RDAC", NULL, "DAC1" },
	{ "SA SEQUENCER", NULL, "EAR_RDAC" },
	{ "EAR_MIXER", "Switch", "SA SEQUENCER" },
	{ "EAR PGA", NULL, "EAR_MIXER" },
	{ "EAR", NULL, "EAR PGA" },

	{ "AUX_MUX", "RX1", "IN2_HPHR" },
	{ "AUX_MUX", "RX2", "IN3_AUX" },
	{ "DAC2", "Switch", "AUX_MUX" },
	{ "AUX_RDAC", NULL, "DAC2" },
	{ "SA SEQUENCER", NULL, "AUX_RDAC" },
	{ "AUX_MIXER", "Switch", "SA SEQUENCER" },
	{ "AUX PGA", NULL, "AUX_MIXER" },
	{ "AUX", NULL, "AUX PGA" },
};

/*
 * Map the DT micbias millivolt values onto ITxx_MICB usage codes;
 * non-standard voltages go through the sequencer remap table.
 */
static void wcd9378_set_micb_usage_vals(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	static const u32 remap_regs[] = {
		WCD9378_MICB_REMAP_TABLE_VAL_3,
		WCD9378_MICB_REMAP_TABLE_VAL_4,
		WCD9378_MICB_REMAP_TABLE_VAL_5,
	};
	int i, vout;

	for (i = 0; i < WCD9378_MAX_MICBIAS; i++) {
		switch (wcd9378->common.micb_mv[i]) {
		case 1200:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_1P2V;
			break;
		case 1800:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_1P8V_OR_PULLUP;
			break;
		case 2200:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_2P2V;
			break;
		case 2500:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_2P5V;
			break;
		case 2700:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_2P7V;
			break;
		case 2750:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_2P75V;
			break;
		case 2800:
			wcd9378->micb_usage_val[i] = WCD9378_MICB_USAGE_2P8V;
			break;
		default:
			vout = wcd_get_micb_vout_ctl_val(component->dev,
							 wcd9378->common.micb_mv[i]);
			if (vout < 0) {
				wcd9378->micb_usage_val[i] =
					WCD9378_MICB_USAGE_1P8V_OR_PULLUP;
				break;
			}
			snd_soc_component_update_bits(component, remap_regs[i],
						      0xff, vout);
			wcd9378->micb_usage_val[i] =
				WCD9378_MICB_USAGE_REMAP_TABLE_3 + i;
			break;
		}
	}
}

static void wcd9378_mbhc_clk_setup(struct snd_soc_component *component,
				   bool enable)
{
	snd_soc_component_write_field(component, WCD9378_MBHC_NEW_CTL_1,
				      WCD9378_MBHC_CTL_RCO_EN_MASK, enable);
}

static void wcd9378_mbhc_bias_control(struct snd_soc_component *component,
				      bool enable)
{
	snd_soc_component_write_field(component, WCD9378_ANA_MBHC_ELECT,
				      WCD9378_ANA_MBHC_BIAS_EN, enable);
}

static void wcd9378_mbhc_program_btn_thr(struct snd_soc_component *component,
					 int *btn_low, int *btn_high,
					 int num_btn, bool is_micbias)
{
	int i, vth;

	if (num_btn > WCD_MBHC_DEF_BUTTONS) {
		dev_err(component->dev, "invalid number of buttons: %d\n",
			num_btn);
		return;
	}

	for (i = 0; i < num_btn; i++) {
		vth = ((btn_high[i] * 2) / 25) & 0x3F;
		snd_soc_component_write_field(component,
					      WCD9378_ANA_MBHC_BTN0 + i,
					      WCD9378_MBHC_BTN_VTH_MASK, vth);
	}
}

static bool wcd9378_mbhc_micb_en_status(struct snd_soc_component *component,
					int micb_num)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	if (micb_num == MIC_BIAS_2)
		return wcd9378->micb_ref[MIC_BIAS_2 - 1] > 0;

	return false;
}

static void wcd9378_mbhc_get_micbias_val(struct snd_soc_component *component,
					 int *mb)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	*mb = wcd9378->common.micb_mv[MIC_BIAS_2 - 1];
}

static void wcd9378_mbhc_hph_l_pull_up_control(struct snd_soc_component *component,
					       int pull_up_cur)
{
	if (pull_up_cur > HS_PULLUP_I_OFF || pull_up_cur < HS_PULLUP_I_3P0_UA)
		pull_up_cur = HS_PULLUP_I_2P0_UA;

	snd_soc_component_write_field(component,
				      WCD9378_MBHC_NEW_INT_MECH_DET_CURRENT,
				      WCD9378_HSDET_PULLUP_C_MASK, pull_up_cur);
}

static int wcd9378_mbhc_request_micbias(struct snd_soc_component *component,
					int micb_num, int req)
{
	return wcd9378_micbias_control(component, micb_num, req);
}

static void wcd9378_mbhc_micb_ramp_control(struct snd_soc_component *component,
					   bool enable)
{
	if (enable) {
		snd_soc_component_update_bits(component, WCD9378_ANA_MICB2_RAMP,
					      WCD9378_ANA_MICB2_RAMP_SHIFT_CTL_MASK,
					      0x0c);
		snd_soc_component_update_bits(component, WCD9378_ANA_MICB2_RAMP,
					      WCD9378_ANA_MICB2_RAMP_EN,
					      WCD9378_ANA_MICB2_RAMP_EN);
	} else {
		snd_soc_component_update_bits(component, WCD9378_ANA_MICB2_RAMP,
					      WCD9378_ANA_MICB2_RAMP_EN, 0);
		snd_soc_component_update_bits(component, WCD9378_ANA_MICB2_RAMP,
					      WCD9378_ANA_MICB2_RAMP_SHIFT_CTL_MASK,
					      0);
	}
}

static int wcd9378_mbhc_micb_ctrl_threshold_mic(struct snd_soc_component *component,
						int micb_num, bool req_en)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	u8 usage_val;

	if (micb_num != MIC_BIAS_2)
		return -EINVAL;

	if (wcd9378->common.micb_mv[MIC_BIAS_2 - 1] >= WCD_MBHC_THR_HS_MICB_MV)
		return 0;

	usage_val = req_en ? WCD9378_MICB_USAGE_2P7V :
			     wcd9378->micb_usage_val[MIC_BIAS_2 - 1];

	mutex_lock(&wcd9378->micb_lock);
	if (wcd9378->micb_ref[MIC_BIAS_2 - 1] > 0) {
		snd_soc_component_update_bits(component,
					      WCD9378_SMP_MIC_IT11_MICB(1),
					      0xff, usage_val);
		snd_soc_component_update_bits(component,
					      WCD9378_SMP_JACK_IT31_MICB,
					      0xff, usage_val);
		usleep_range(2000, 2100);
	}
	mutex_unlock(&wcd9378->micb_lock);

	return 0;
}

static void wcd9378_mbhc_gnd_det_ctrl(struct snd_soc_component *component,
				      bool enable)
{
	if (enable) {
		snd_soc_component_write_field(component, WCD9378_ANA_MBHC_MECH,
					      WCD9378_MBHC_HSG_PULLUP_COMP_EN, 1);
		snd_soc_component_write_field(component, WCD9378_ANA_MBHC_MECH,
					      WCD9378_MBHC_GND_DET_EN_MASK, 1);
	} else {
		snd_soc_component_write_field(component, WCD9378_ANA_MBHC_MECH,
					      WCD9378_MBHC_GND_DET_EN_MASK, 0);
		snd_soc_component_write_field(component, WCD9378_ANA_MBHC_MECH,
					      WCD9378_MBHC_HSG_PULLUP_COMP_EN, 0);
	}
}

static void wcd9378_mbhc_hph_pull_down_ctrl(struct snd_soc_component *component,
					    bool enable)
{
	snd_soc_component_write_field(component, WCD9378_HPH_PA_CTL2,
				      WCD9378_HPHPA_GND_R_MASK, enable);
	snd_soc_component_write_field(component, WCD9378_HPH_PA_CTL2,
				      WCD9378_HPHPA_GND_L_MASK, enable);
}

static void wcd9378_mbhc_moisture_config(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	if (wcd9378->mbhc_cfg.moist_rref == R_OFF || !wcd9378->mbhc_cfg.hphl_swh) {
		snd_soc_component_write_field(component, WCD9378_MBHC_NEW_CTL_2,
					      WCD9378_M_RTH_CTL_MASK, R_OFF);
		return;
	}

	snd_soc_component_write_field(component, WCD9378_MBHC_NEW_CTL_2,
				      WCD9378_M_RTH_CTL_MASK,
				      wcd9378->mbhc_cfg.moist_rref);
}

static void wcd9378_mbhc_moisture_detect_en(struct snd_soc_component *component,
					    bool enable)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	if (enable && wcd9378->mbhc_cfg.moist_rref != R_OFF)
		snd_soc_component_write_field(component, WCD9378_MBHC_NEW_CTL_2,
					      WCD9378_M_RTH_CTL_MASK,
					      wcd9378->mbhc_cfg.moist_rref);
	else
		snd_soc_component_write_field(component, WCD9378_MBHC_NEW_CTL_2,
					      WCD9378_M_RTH_CTL_MASK, R_OFF);
}

static bool wcd9378_mbhc_get_moisture_status(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	if (wcd9378->mbhc_cfg.moist_rref == R_OFF || !wcd9378->mbhc_cfg.hphl_swh) {
		snd_soc_component_write_field(component, WCD9378_MBHC_NEW_CTL_2,
					      WCD9378_M_RTH_CTL_MASK, R_OFF);
		return false;
	}

	if (snd_soc_component_read_field(component, WCD9378_MBHC_NEW_CTL_2,
					 WCD9378_M_RTH_CTL_MASK))
		return false;

	wcd9378_mbhc_moisture_detect_en(component, true);
	return !(snd_soc_component_read(component, WCD9378_MBHC_NEW_FSM_STATUS) & 0x20);
}

static void wcd9378_mbhc_moisture_polling_ctrl(struct snd_soc_component *component,
					       bool enable)
{
	snd_soc_component_write_field(component,
				      WCD9378_MBHC_NEW_INT_MOISTURE_DET_POLLING_CTRL,
				      WCD9378_MOISTURE_EN_POLLING_MASK, enable);
}

static const struct wcd_mbhc_cb wcd9378_mbhc_cb = {
	.get_micbias_val = wcd9378_mbhc_get_micbias_val,
	.clk_setup = wcd9378_mbhc_clk_setup,
	.micbias_enable_status = wcd9378_mbhc_micb_en_status,
	.mbhc_bias = wcd9378_mbhc_bias_control,
	.set_btn_thr = wcd9378_mbhc_program_btn_thr,
	.mbhc_micbias_control = wcd9378_mbhc_request_micbias,
	.mbhc_micb_ramp_control = wcd9378_mbhc_micb_ramp_control,
	.mbhc_micb_ctrl_thr_mic = wcd9378_mbhc_micb_ctrl_threshold_mic,
	.mbhc_gnd_det_ctrl = wcd9378_mbhc_gnd_det_ctrl,
	.mbhc_moisture_config = wcd9378_mbhc_moisture_config,
	.hph_pull_up_control_v2 = wcd9378_mbhc_hph_l_pull_up_control,
	.mbhc_get_moisture_status = wcd9378_mbhc_get_moisture_status,
	.mbhc_moisture_polling_ctrl = wcd9378_mbhc_moisture_polling_ctrl,
	.mbhc_moisture_detect_en = wcd9378_mbhc_moisture_detect_en,
	.hph_pull_down_ctrl = wcd9378_mbhc_hph_pull_down_ctrl,
};

static int wcd9378_mbhc_init(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	struct wcd_mbhc_intr *intr_ids = &wcd9378->intr_ids;

	intr_ids->mbhc_sw_intr = regmap_irq_get_virq(wcd9378->irq_chip,
						     WCD9378_IRQ_MBHC_SW_DET);
	intr_ids->mbhc_btn_press_intr = regmap_irq_get_virq(wcd9378->irq_chip,
							    WCD9378_IRQ_MBHC_BUTTON_PRESS_DET);
	intr_ids->mbhc_btn_release_intr = regmap_irq_get_virq(wcd9378->irq_chip,
							      WCD9378_IRQ_MBHC_BUTTON_RELEASE_DET);
	intr_ids->mbhc_hs_ins_intr = regmap_irq_get_virq(wcd9378->irq_chip,
							 WCD9378_IRQ_MBHC_ELECT_INS_REM_LEG_DET);
	intr_ids->mbhc_hs_rem_intr = regmap_irq_get_virq(wcd9378->irq_chip,
							 WCD9378_IRQ_MBHC_ELECT_INS_REM_DET);
	intr_ids->hph_left_ocp = regmap_irq_get_virq(wcd9378->irq_chip,
						     WCD9378_IRQ_HPHL_OCP_INT);
	intr_ids->hph_right_ocp = regmap_irq_get_virq(wcd9378->irq_chip,
						      WCD9378_IRQ_HPHR_OCP_INT);

	wcd9378->wcd_mbhc = wcd_mbhc_init(component, &wcd9378_mbhc_cb, intr_ids,
					  wcd9378_mbhc_fields, false);
	if (IS_ERR(wcd9378->wcd_mbhc)) {
		int ret = PTR_ERR(wcd9378->wcd_mbhc);

		wcd9378->wcd_mbhc = NULL;
		return ret;
	}

	return 0;
}

static void wcd9378_mbhc_deinit(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);

	if (wcd9378->wcd_mbhc) {
		wcd_mbhc_deinit(wcd9378->wcd_mbhc);
		wcd9378->wcd_mbhc = NULL;
	}
}

static void wcd9378_init_sdca_intr(struct wcd9378_priv *wcd9378)
{
	/* Enable SDCA interrupt routing alongside WCD digital interrupts */
	sdw_write(wcd9378->tx_sdw_dev, WCD9378_SWRS_SCP_SDCA_INTRTYPE_1, 0xff);
	sdw_write(wcd9378->tx_sdw_dev, WCD9378_SWRS_SCP_SDCA_INTRTYPE_2, 0x0b);
	sdw_write(wcd9378->tx_sdw_dev, WCD9378_SWRS_SCP_SDCA_INTRTYPE_3, 0xff);
}

static int wcd9378_soc_codec_probe(struct snd_soc_component *component)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(component);
	struct device *dev = component->dev;
	unsigned int part0 = 0, part1 = 0;
	int i, ret;

	ret = sdw_slave_wait_for_init(wcd9378->tx_sdw_dev, 5000);
	if (ret)
		return ret;

	snd_soc_component_init_regmap(component, wcd9378->regmap);

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return ret;

	regmap_read(wcd9378->regmap, WCD9378_DEV_PART_ID_0, &part0);
	regmap_read(wcd9378->regmap, WCD9378_DEV_PART_ID_1, &part1);
	dev_dbg(dev, "WCD9378 part id %#x\n", (part1 << 8) | part0);

	wcd9378_init_sdca_intr(wcd9378);

	wcd9378_io_init(component);
	wcd9378_set_micb_usage_vals(component);

	/* Set all WCD digital interrupts as edge triggered */
	for (i = 0; i < wcd9378->irq_chip_cfg.num_regs; i++)
		regmap_write(wcd9378->regmap, WCD9378_DIGITAL_INTR_LEVEL_0 + i, 0);

	WRITE_ONCE(wcd9378->component, component);

	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);

	ret = wcd9378_mbhc_init(component);
	if (ret)
		dev_err(dev, "MBHC initialization failed: %d\n", ret);

	return ret;
}

static void wcd9378_soc_codec_remove(struct snd_soc_component *component)
{
	wcd9378_mbhc_deinit(component);
}

static int wcd9378_codec_set_jack(struct snd_soc_component *comp,
				  struct snd_soc_jack *jack, void *data)
{
	struct wcd9378_priv *wcd9378 = snd_soc_component_get_drvdata(comp);
	int ret = 0;

	if (!wcd9378->wcd_mbhc)
		return -ENODEV;

	if (jack)
		ret = wcd_mbhc_start(wcd9378->wcd_mbhc, &wcd9378->mbhc_cfg, jack);
	else
		wcd_mbhc_stop(wcd9378->wcd_mbhc);

	return ret;
}

static const struct snd_soc_component_driver soc_codec_dev_wcd9378 = {
	.name = "wcd9378_codec",
	.probe = wcd9378_soc_codec_probe,
	.remove = wcd9378_soc_codec_remove,
	.controls = wcd9378_snd_controls,
	.num_controls = ARRAY_SIZE(wcd9378_snd_controls),
	.dapm_widgets = wcd9378_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(wcd9378_dapm_widgets),
	.dapm_routes = wcd9378_audio_map,
	.num_dapm_routes = ARRAY_SIZE(wcd9378_audio_map),
	.set_jack = wcd9378_codec_set_jack,
	.endianness = 1,
};

static int wcd9378_codec_hw_params(struct snd_pcm_substream *substream,
				   struct snd_pcm_hw_params *params,
				   struct snd_soc_dai *dai)
{
	struct wcd9378_priv *wcd9378 = dev_get_drvdata(dai->dev);
	struct wcd9378_sdw_priv *wcd = wcd9378->sdw_priv[dai->id];

	return wcd9378_sdw_hw_params(wcd, substream, params, dai);
}

static int wcd9378_codec_free(struct snd_pcm_substream *substream,
			      struct snd_soc_dai *dai)
{
	struct wcd9378_priv *wcd9378 = dev_get_drvdata(dai->dev);
	struct wcd9378_sdw_priv *wcd = wcd9378->sdw_priv[dai->id];

	return sdw_stream_remove_slave(wcd->sdev, wcd->sruntime);
}

static int wcd9378_codec_set_sdw_stream(struct snd_soc_dai *dai,
					void *stream, int direction)
{
	struct wcd9378_priv *wcd9378 = dev_get_drvdata(dai->dev);
	struct wcd9378_sdw_priv *wcd = wcd9378->sdw_priv[dai->id];

	wcd->sruntime = stream;

	return 0;
}

static int wcd9378_get_channel_map(const struct snd_soc_dai *dai,
				   unsigned int *tx_num, unsigned int *tx_slot,
				   unsigned int *rx_num, unsigned int *rx_slot)
{
	struct wcd9378_priv *wcd9378 = dev_get_drvdata(dai->dev);
	struct wcd9378_sdw_priv *wcd = wcd9378->sdw_priv[dai->id];
	int i;

	switch (dai->id) {
	case AIF1_PB:
		if (!rx_slot || !rx_num) {
			dev_err(dai->dev, "Invalid rx_slot %p or rx_num %p\n",
				rx_slot, rx_num);
			return -EINVAL;
		}

		for (i = 0; i < SDW_MAX_PORTS; i++)
			rx_slot[i] = wcd->master_channel_map[i];

		*rx_num = i;
		break;
	case AIF1_CAP:
		if (!tx_slot || !tx_num) {
			dev_err(dai->dev, "Invalid tx_slot %p or tx_num %p\n",
				tx_slot, tx_num);
			return -EINVAL;
		}

		for (i = 0; i < SDW_MAX_PORTS; i++)
			tx_slot[i] = wcd->master_channel_map[i];

		*tx_num = i;
		break;
	default:
		break;
	}

	return 0;
}

static const struct snd_soc_dai_ops wcd9378_sdw_dai_ops = {
	.hw_params = wcd9378_codec_hw_params,
	.hw_free = wcd9378_codec_free,
	.set_stream = wcd9378_codec_set_sdw_stream,
	.get_channel_map = wcd9378_get_channel_map,
};

#define WCD9378_RATES (SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 |\
		       SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_48000 |\
		       SNDRV_PCM_RATE_96000 | SNDRV_PCM_RATE_192000)
#define WCD9378_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE |\
			 SNDRV_PCM_FMTBIT_S24_3LE | SNDRV_PCM_FMTBIT_S32_LE)

static struct snd_soc_dai_driver wcd9378_dais[] = {
	[0] = {
		.name = "wcd9378-sdw-rx",
		.playback = {
			.stream_name = "WCD AIF Playback",
			.rates = WCD9378_RATES,
			.formats = WCD9378_FORMATS,
			.rate_min = 8000,
			.rate_max = 192000,
			.channels_min = 1,
			.channels_max = 4,
		},
		.ops = &wcd9378_sdw_dai_ops,
	},
	[1] = {
		.name = "wcd9378-sdw-tx",
		.capture = {
			.stream_name = "WCD AIF Capture",
			.rates = WCD9378_RATES,
			.formats = WCD9378_FORMATS,
			.rate_min = 8000,
			.rate_max = 192000,
			.channels_min = 1,
			.channels_max = 4,
		},
		.ops = &wcd9378_sdw_dai_ops,
	},
};

static void wcd9378_prepare_reset(struct wcd9378_priv *wcd9378)
{
	regcache_cache_only(wcd9378->regmap, true);
	regcache_mark_dirty(wcd9378->regmap);
}

static void wcd9378_release_reset(struct wcd9378_priv *wcd9378)
{
	usleep_range(20, 30);
	gpiod_set_value(wcd9378->reset_gpio, 0);
	usleep_range(1000, 1100);
}

static int wcd9378_reinit_post_reset(struct wcd9378_priv *wcd9378,
				     struct device *dev)
{
	struct sdw_slave *rx_sdw = NULL;
	int i, ret, rx_ret = -ENODEV;

	if (wcd9378->rxdev) {
		rx_ret = pm_runtime_resume_and_get(wcd9378->rxdev);
		if (rx_ret >= 0)
			rx_sdw = dev_to_sdw_dev(wcd9378->rxdev);
	}

	ret = sdw_slave_wait_for_init(wcd9378->tx_sdw_dev, 5000);
	if (rx_sdw) {
		if (sdw_slave_wait_for_init(rx_sdw, 5000))
			dev_warn(dev, "RX slave re-init timed out on resume\n");
		pm_runtime_put_autosuspend(wcd9378->rxdev);
	}
	if (ret) {
		dev_err(dev, "TX slave re-init timed out on resume: %d\n", ret);
		return ret;
	}

	wcd9378_init_sdca_intr(wcd9378);
	wcd9378_io_init(wcd9378->component);
	for (i = 0; i < wcd9378->irq_chip_cfg.num_regs; i++)
		regmap_write(wcd9378->regmap, WCD9378_DIGITAL_INTR_LEVEL_0 + i, 0);

	return 0;
}

static void wcd9378_ssr_work(struct work_struct *work)
{
	struct wcd9378_priv *wcd9378 =
		container_of(work, struct wcd9378_priv, ssr_work);

	if (!wcd9378->component || !wcd9378->tx_sdw_dev)
		return;

	wcd9378_reinit_post_reset(wcd9378, wcd9378->dev);
}

static int wcd9378_ssr_notify(struct notifier_block *nb, unsigned long action,
			      void *data)
{
	struct wcd9378_priv *wcd9378 =
		container_of(nb, struct wcd9378_priv, ssr_nb);

	if (action != QCOM_SSR_BEFORE_SHUTDOWN)
		return NOTIFY_OK;

	if (!wcd9378->txdev || !wcd9378->regmap)
		return NOTIFY_OK;

	WRITE_ONCE(wcd9378->ssr_down, true);
	cancel_work(&wcd9378->ssr_work);
	wcd9378_prepare_reset(wcd9378);
	gpiod_set_value(wcd9378->reset_gpio, 1);

	return NOTIFY_OK;
}

static int wcd9378_bus_notify(struct notifier_block *nb, unsigned long action,
			      void *data)
{
	struct wcd9378_priv *wcd9378 =
		container_of(nb, struct wcd9378_priv, bus_nb);
	struct device *dev = data;

	if (action != BUS_NOTIFY_BOUND_DRIVER || !dev->driver ||
	    strcmp(dev->driver->name, "q6prm-lpass-clock"))
		return NOTIFY_DONE;

	if (!xchg(&wcd9378->ssr_down, false))
		return NOTIFY_DONE;

	if (!wcd9378->txdev || !wcd9378->regmap)
		return NOTIFY_OK;

	wcd9378_prepare_reset(wcd9378);
	wcd9378_release_reset(wcd9378);

	if (READ_ONCE(wcd9378->component))
		schedule_work(&wcd9378->ssr_work);

	return NOTIFY_OK;
}

static const struct irq_chip wcd9378_irq_chip = {
	.name = "WCD9378",
};

static int wcd9378_irq_chip_map(struct irq_domain *irqd, unsigned int virq,
				irq_hw_number_t hw)
{
	irq_set_chip_and_handler(virq, &wcd9378_irq_chip, handle_simple_irq);
	irq_set_nested_thread(virq, 1);
	irq_set_noprobe(virq);

	return 0;
}

static const struct irq_domain_ops wcd9378_domain_ops = {
	.map = wcd9378_irq_chip_map,
};

static int wcd9378_irq_init(struct wcd9378_priv *wcd9378, struct device *dev)
{
	int irq, ret;

	wcd9378->virq = irq_domain_create_linear(NULL, 1, &wcd9378_domain_ops,
						 NULL);
	if (!wcd9378->virq) {
		dev_err(dev, "Failed to add IRQ domain\n");
		return -EINVAL;
	}

	irq = irq_create_mapping(wcd9378->virq, 0);
	if (!irq) {
		irq_domain_remove(wcd9378->virq);
		wcd9378->virq = NULL;
		return -EINVAL;
	}

	wcd9378->irq_chip_cfg = wcd9378_regmap_irq_chip;
	wcd9378->irq_chip_cfg.irq_drv_data = wcd9378;

	ret = regmap_add_irq_chip(wcd9378->regmap, irq, IRQF_ONESHOT, 0,
				  &wcd9378->irq_chip_cfg, &wcd9378->irq_chip);
	if (ret) {
		irq_dispose_mapping(irq);
		irq_domain_remove(wcd9378->virq);
		wcd9378->virq = NULL;
		return ret;
	}

	return 0;
}

static void wcd9378_irq_deinit(struct wcd9378_priv *wcd9378)
{
	int irq;

	if (wcd9378->sdw_priv[AIF1_PB])
		wcd9378->sdw_priv[AIF1_PB]->slave_irq = NULL;
	if (wcd9378->sdw_priv[AIF1_CAP])
		wcd9378->sdw_priv[AIF1_CAP]->slave_irq = NULL;

	if (!wcd9378->virq)
		return;

	irq = irq_find_mapping(wcd9378->virq, 0);
	if (wcd9378->irq_chip) {
		regmap_del_irq_chip(irq, wcd9378->irq_chip);
		wcd9378->irq_chip = NULL;
	}
	if (irq)
		irq_dispose_mapping(irq);
	irq_domain_remove(wcd9378->virq);
	wcd9378->virq = NULL;
}

static int wcd9378_bind(struct device *dev)
{
	struct wcd9378_priv *wcd9378 = dev_get_drvdata(dev);
	int ret;

	/* Give the SDW subdevices some more time to settle */
	usleep_range(5000, 5010);

	ret = component_bind_all(dev, wcd9378);
	if (ret) {
		dev_err(dev, "Slave bind failed, ret = %d\n", ret);
		return ret;
	}

	wcd9378->rxdev = of_sdw_find_device_by_node(wcd9378->rxnode);
	if (!wcd9378->rxdev) {
		dev_err(dev, "could not find rx slave with matching of node\n");
		ret = -EINVAL;
		goto err_component_unbind;
	}

	wcd9378->sdw_priv[AIF1_PB] = dev_get_drvdata(wcd9378->rxdev);
	wcd9378->sdw_priv[AIF1_PB]->wcd9378 = wcd9378;

	wcd9378->txdev = of_sdw_find_device_by_node(wcd9378->txnode);
	if (!wcd9378->txdev) {
		dev_err(dev, "could not find tx slave with matching of node\n");
		ret = -EINVAL;
		goto err_put_rxdev;
	}

	wcd9378->sdw_priv[AIF1_CAP] = dev_get_drvdata(wcd9378->txdev);
	wcd9378->sdw_priv[AIF1_CAP]->wcd9378 = wcd9378;
	wcd9378->tx_sdw_dev = dev_to_sdw_dev(wcd9378->txdev);

	/*
	 * As TX is the main CSR reg interface, it should not be suspended
	 * first. Explicitly add the dependency link.
	 */
	if (!device_link_add(wcd9378->rxdev, wcd9378->txdev,
			     DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME)) {
		dev_err(dev, "Could not devlink TX and RX\n");
		ret = -EINVAL;
		goto err_put_txdev;
	}

	if (!device_link_add(dev, wcd9378->txdev,
			     DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME)) {
		dev_err(dev, "Could not devlink WCD and TX\n");
		ret = -EINVAL;
		goto err_remove_link1;
	}

	if (!device_link_add(dev, wcd9378->rxdev,
			     DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME)) {
		dev_err(dev, "Could not devlink WCD and RX\n");
		ret = -EINVAL;
		goto err_remove_link2;
	}

	wcd9378->regmap = wcd9378->sdw_priv[AIF1_CAP]->regmap;
	if (!wcd9378->regmap) {
		dev_err(dev, "could not get TX device regmap\n");
		ret = -EINVAL;
		goto err_remove_link3;
	}

	/*
	 * The SDCA function engine dies when the TX bus enters clock-stop
	 * and only a codec reset revives it — registers keep their values
	 * so a regcache sync or a FUNC_ACT re-toggle does not help. The
	 * downstream stack sidesteps the same problem by marking the TX
	 * SoundWire master "qcom,is-always-on"; do the equivalent and
	 * keep the TX slave (and thus its bus) runtime-active while the
	 * codec is bound.
	 */
	ret = pm_runtime_resume_and_get(wcd9378->txdev);
	if (ret < 0) {
		dev_err(dev, "could not resume TX device\n");
		goto err_remove_link3;
	}

	ret = wcd9378_irq_init(wcd9378, dev);
	if (ret) {
		dev_err(dev, "IRQ init failed: %d\n", ret);
		goto err_put_txdev_pm;
	}

	wcd9378->sdw_priv[AIF1_PB]->slave_irq = wcd9378->virq;
	wcd9378->sdw_priv[AIF1_CAP]->slave_irq = wcd9378->virq;

	ret = snd_soc_register_component(dev, &soc_codec_dev_wcd9378,
					 wcd9378_dais, ARRAY_SIZE(wcd9378_dais));
	if (ret) {
		dev_err(dev, "Codec registration failed\n");
		goto err_irq_deinit;
	}

	INIT_WORK(&wcd9378->ssr_work, wcd9378_ssr_work);
	wcd9378->ssr_nb.notifier_call = wcd9378_ssr_notify;
	wcd9378->ssr_notifier = qcom_register_ssr_notifier("lpass", &wcd9378->ssr_nb);
	if (IS_ERR(wcd9378->ssr_notifier)) {
		ret = PTR_ERR(wcd9378->ssr_notifier);
		wcd9378->ssr_notifier = NULL;
		goto err_unreg_comp;
	}

	wcd9378->bus_nb.notifier_call = wcd9378_bus_notify;
	ret = bus_register_notifier(&platform_bus_type, &wcd9378->bus_nb);
	if (ret)
		goto err_unreg_ssr;

	return 0;

err_unreg_ssr:
	qcom_unregister_ssr_notifier(wcd9378->ssr_notifier, &wcd9378->ssr_nb);
	wcd9378->ssr_notifier = NULL;
err_unreg_comp:
	snd_soc_unregister_component(dev);
err_irq_deinit:
	wcd9378_irq_deinit(wcd9378);
err_put_txdev_pm:
	pm_runtime_put(wcd9378->txdev);
err_remove_link3:
	device_link_remove(dev, wcd9378->rxdev);
err_remove_link2:
	device_link_remove(dev, wcd9378->txdev);
err_remove_link1:
	device_link_remove(wcd9378->rxdev, wcd9378->txdev);
err_put_txdev:
	put_device(wcd9378->txdev);
err_put_rxdev:
	put_device(wcd9378->rxdev);
err_component_unbind:
	component_unbind_all(dev, wcd9378);
	return ret;
}

static void wcd9378_unbind(struct device *dev)
{
	struct wcd9378_priv *wcd9378 = dev_get_drvdata(dev);

	bus_unregister_notifier(&platform_bus_type, &wcd9378->bus_nb);
	if (!IS_ERR_OR_NULL(wcd9378->ssr_notifier)) {
		qcom_unregister_ssr_notifier(wcd9378->ssr_notifier, &wcd9378->ssr_nb);
		wcd9378->ssr_notifier = NULL;
	}
	cancel_work_sync(&wcd9378->ssr_work);

	snd_soc_unregister_component(dev);
	wcd9378_irq_deinit(wcd9378);
	pm_runtime_put(wcd9378->txdev);
	device_link_remove(dev, wcd9378->txdev);
	device_link_remove(dev, wcd9378->rxdev);
	device_link_remove(wcd9378->rxdev, wcd9378->txdev);
	component_unbind_all(dev, wcd9378);
	mutex_destroy(&wcd9378->micb_lock);
	put_device(wcd9378->txdev);
	put_device(wcd9378->rxdev);
}

static const struct component_master_ops wcd9378_comp_ops = {
	.bind = wcd9378_bind,
	.unbind = wcd9378_unbind,
};

static int wcd9378_add_slave_components(struct wcd9378_priv *wcd9378,
					struct device *dev,
					struct component_match **matchptr)
{
	struct device_node *np = dev->of_node;

	wcd9378->rxnode = of_parse_phandle(np, "qcom,rx-device", 0);
	if (!wcd9378->rxnode) {
		dev_err(dev, "Couldn't parse phandle to qcom,rx-device!\n");
		return -ENODEV;
	}

	component_match_add_release(dev, matchptr, component_release_of,
				    component_compare_of, wcd9378->rxnode);

	wcd9378->txnode = of_parse_phandle(np, "qcom,tx-device", 0);
	if (!wcd9378->txnode) {
		dev_err(dev, "Couldn't parse phandle to qcom,tx-device\n");
		return -ENODEV;
	}

	component_match_add_release(dev, matchptr, component_release_of,
				    component_compare_of, wcd9378->txnode);

	return 0;
}

static int wcd9378_probe(struct platform_device *pdev)
{
	struct component_match *match = NULL;
	struct device *dev = &pdev->dev;
	struct wcd9378_priv *wcd9378;
	struct wcd_mbhc_config *cfg;
	int ret, i;

	wcd9378 = devm_kzalloc(dev, sizeof(*wcd9378), GFP_KERNEL);
	if (!wcd9378)
		return -ENOMEM;

	wcd9378->dev = dev;
	dev_set_drvdata(dev, wcd9378);
	mutex_init(&wcd9378->micb_lock);
	mutex_init(&wcd9378->sys_usage_lock);
	wcd9378->hph_mode = CLS_H_LOHIFI;
	for (i = 0; i < ARRAY_SIZE(wcd9378->tx_sys_bit); i++)
		wcd9378->tx_sys_bit[i] = -1;
	wcd9378->common.dev = dev;
	wcd9378->common.max_bias = WCD9378_MAX_MICBIAS;

	wcd9378->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(wcd9378->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(wcd9378->reset_gpio),
				     "failed to get reset gpio\n");

	ret = devm_regulator_bulk_get_enable(dev, ARRAY_SIZE(wcd9378_supplies),
					     wcd9378_supplies);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to get and enable supplies\n");

	ret = wcd_dt_parse_micbias_info(&wcd9378->common);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get micbias\n");

	cfg = &wcd9378->mbhc_cfg;
	cfg->mbhc_micbias = MIC_BIAS_2;
	cfg->anc_micbias = MIC_BIAS_2;
	cfg->v_hs_max = WCD9378_MBHC_HS_V_MAX;
	cfg->num_btn = WCD9378_MBHC_MAX_BUTTONS;
	cfg->micb_mv = wcd9378->common.micb_mv[MIC_BIAS_2 - 1];
	cfg->linein_th = 5000;
	cfg->hs_thr = 1700;
	cfg->hph_thr = 50;
	cfg->moist_rref = R_OFF;
	wcd_dt_parse_mbhc_data(dev, cfg);

	ret = wcd9378_add_slave_components(wcd9378, dev, &match);
	if (ret)
		return ret;

	wcd9378_reset(wcd9378);

	ret = component_master_add_with_match(dev, &wcd9378_comp_ops, match);
	if (ret)
		return ret;

	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_mark_last_busy(dev);
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_idle(dev);

	return 0;
}

static void wcd9378_remove(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;

	component_master_del(dev, &wcd9378_comp_ops);

	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	pm_runtime_dont_use_autosuspend(dev);
}

static int wcd9378_suspend(struct device *dev)
{
	struct wcd9378_priv *wcd9378 = dev_get_drvdata(dev);

	if (!wcd9378->component || !wcd9378->txdev || !wcd9378->regmap)
		return 0;

	regcache_cache_only(wcd9378->regmap, true);
	regcache_mark_dirty(wcd9378->regmap);
	pm_runtime_put_sync(wcd9378->txdev);

	return 0;
}

static int wcd9378_suspend_late(struct device *dev)
{
	struct wcd9378_priv *wcd9378 = dev_get_drvdata(dev);

	if (!wcd9378->component || !wcd9378->txdev || !wcd9378->regmap)
		return 0;

	/* Hold codec in reset once both SoundWire masters have suspended. */
	gpiod_set_value(wcd9378->reset_gpio, 1);

	return 0;
}

static int wcd9378_resume_early(struct device *dev)
{
	struct wcd9378_priv *wcd9378 = dev_get_drvdata(dev);

	if (!wcd9378->component || !wcd9378->txdev || !wcd9378->regmap)
		return 0;

	/*
	 * Keep regcache dirty and cache-only across reset release so
	 * wcd_update_status() re-syncs all registers once the TX slave
	 * re-attaches after the SoundWire masters resume.
	 */
	wcd9378_prepare_reset(wcd9378);
	wcd9378_release_reset(wcd9378);

	return 0;
}

static int wcd9378_resume(struct device *dev)
{
	struct wcd9378_priv *wcd9378 = dev_get_drvdata(dev);
	int ret;

	if (!wcd9378->component || !wcd9378->txdev || !wcd9378->regmap)
		return 0;

	ret = pm_runtime_resume_and_get(wcd9378->txdev);
	if (ret < 0)
		return ret;

	return wcd9378_reinit_post_reset(wcd9378, dev);
}

static const struct dev_pm_ops wcd9378_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(wcd9378_suspend, wcd9378_resume)
	LATE_SYSTEM_SLEEP_PM_OPS(wcd9378_suspend_late, wcd9378_resume_early)
};

static const struct of_device_id wcd9378_of_match[] = {
	{ .compatible = "qcom,wcd9378-codec" },
	{ }
};
MODULE_DEVICE_TABLE(of, wcd9378_of_match);

static struct platform_driver wcd9378_codec_driver = {
	.probe = wcd9378_probe,
	.remove = wcd9378_remove,
	.driver = {
		.name = "wcd9378_codec",
		.of_match_table = wcd9378_of_match,
		.pm = pm_sleep_ptr(&wcd9378_pm_ops),
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(wcd9378_codec_driver);

MODULE_DESCRIPTION("WCD9378 Codec driver");
MODULE_LICENSE("GPL");
