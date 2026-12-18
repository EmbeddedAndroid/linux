// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include <dt-bindings/clock/qcom,hawi-evacc.h>

#include "clk-alpha-pll.h"
#include "clk-branch.h"
#include "clk-rcg.h"
#include "clk-regmap.h"
#include "clk-regmap-divider.h"
#include "common.h"
#include "gdsc.h"
#include "reset.h"

enum {
	DT_AHB_CLK,
	DT_BI_TCXO,
};

enum {
	P_BI_TCXO,
	P_EVA_CC_PLL0_OUT_MAIN,
};

static const struct pll_vco taycan_eha_t_vco[] = {
	{ 249600000, 2500000000, 0 },
};

/* 630.0 MHz Configuration */
static const struct alpha_pll_config eva_cc_pll0_config = {
	.l = 0x20,
	.cal_l = 0x48,
	.alpha = 0xd000,
	.config_ctl_val = 0xa5c400e7,
	.config_ctl_hi_val = 0x0a8060e0,
	.config_ctl_hi1_val = 0xf51dea20,
	.user_ctl_val = 0x00000000,
	.user_ctl_hi_val = 0x00000002,
};

static struct clk_alpha_pll eva_cc_pll0 = {
	.offset = 0x0,
	.config = &eva_cc_pll0_config,
	.vco_table = taycan_eha_t_vco,
	.num_vco = ARRAY_SIZE(taycan_eha_t_vco),
	.regs = clk_alpha_pll_regs[CLK_ALPHA_PLL_TYPE_TAYCAN_EHA_T],
	.clkr = {
		.hw.init = &(const struct clk_init_data) {
			.name = "eva_cc_pll0",
			.parent_data = &(const struct clk_parent_data) {
				.index = DT_BI_TCXO,
			},
			.num_parents = 1,
			.ops = &clk_alpha_pll_taycan_eha_t_ops,
		},
	},
};

static const struct parent_map eva_cc_parent_map_0[] = {
	{ P_BI_TCXO, 0 },
};

static const struct clk_parent_data eva_cc_parent_data_0[] = {
	{ .index = DT_BI_TCXO },
};

static const struct parent_map eva_cc_parent_map_1[] = {
	{ P_BI_TCXO, 0 },
	{ P_EVA_CC_PLL0_OUT_MAIN, 1 },
};

static const struct clk_parent_data eva_cc_parent_data_1[] = {
	{ .index = DT_BI_TCXO },
	{ .hw = &eva_cc_pll0.clkr.hw },
};

static const struct freq_tbl ftbl_eva_cc_ahb_clk_src[] = {
	F(19200000, P_BI_TCXO, 1, 0, 0),
	{ }
};

static struct clk_rcg2 eva_cc_ahb_clk_src = {
	.cmd_rcgr = 0x8018,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = eva_cc_parent_map_0,
	.freq_tbl = ftbl_eva_cc_ahb_clk_src,
	.hw_clk_ctrl = true,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "eva_cc_ahb_clk_src",
		.parent_data = eva_cc_parent_data_0,
		.num_parents = ARRAY_SIZE(eva_cc_parent_data_0),
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_rcg2_shared_ops,
	},
};

static const struct freq_tbl ftbl_eva_cc_mvs0_clk_src[] = {
	F(630000000, P_EVA_CC_PLL0_OUT_MAIN, 1, 0, 0),
	F(840000000, P_EVA_CC_PLL0_OUT_MAIN, 1, 0, 0),
	F(1050000000, P_EVA_CC_PLL0_OUT_MAIN, 1, 0, 0),
	F(1125000000, P_EVA_CC_PLL0_OUT_MAIN, 1, 0, 0),
	F(1200000000, P_EVA_CC_PLL0_OUT_MAIN, 1, 0, 0),
	F(1350000000, P_EVA_CC_PLL0_OUT_MAIN, 1, 0, 0),
	F(1500000000, P_EVA_CC_PLL0_OUT_MAIN, 1, 0, 0),
	F(1650000000, P_EVA_CC_PLL0_OUT_MAIN, 1, 0, 0),
	{ }
};

static struct clk_rcg2 eva_cc_mvs0_clk_src = {
	.cmd_rcgr = 0x8000,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = eva_cc_parent_map_1,
	.freq_tbl = ftbl_eva_cc_mvs0_clk_src,
	.hw_clk_ctrl = true,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "eva_cc_mvs0_clk_src",
		.parent_data = eva_cc_parent_data_1,
		.num_parents = ARRAY_SIZE(eva_cc_parent_data_1),
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_rcg2_shared_ops,
	},
};

static struct clk_rcg2 eva_cc_xo_clk_src = {
	.cmd_rcgr = 0x80b4,
	.mnd_width = 0,
	.hid_width = 5,
	.parent_map = eva_cc_parent_map_0,
	.freq_tbl = ftbl_eva_cc_ahb_clk_src,
	.hw_clk_ctrl = true,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "eva_cc_xo_clk_src",
		.parent_data = eva_cc_parent_data_0,
		.num_parents = ARRAY_SIZE(eva_cc_parent_data_0),
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_rcg2_shared_ops,
	},
};

static struct clk_regmap_div eva_cc_mvs0_div_clk_src = {
	.reg = 0x8094,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "eva_cc_mvs0_div_clk_src",
		.parent_hws = (const struct clk_hw*[]) {
			&eva_cc_mvs0_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ro_ops,
	},
};

static struct clk_regmap_div eva_cc_mvs0c_div2_div_clk_src = {
	.reg = 0x8068,
	.shift = 0,
	.width = 4,
	.clkr.hw.init = &(const struct clk_init_data) {
		.name = "eva_cc_mvs0c_div2_div_clk_src",
		.parent_hws = (const struct clk_hw*[]) {
			&eva_cc_mvs0_clk_src.clkr.hw,
		},
		.num_parents = 1,
		.flags = CLK_SET_RATE_PARENT,
		.ops = &clk_regmap_div_ro_ops,
	},
};

static struct clk_branch eva_cc_cx_axi0_clk = {
	.halt_reg = 0x811c,
	.halt_check = BRANCH_HALT_VOTED,
	.hwcg_reg = 0x811c,
	.hwcg_bit = 1,
	.clkr = {
		.enable_reg = 0x811c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data) {
			.name = "eva_cc_cx_axi0_clk",
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch eva_cc_mvs0_clk = {
	.halt_reg = 0x8084,
	.halt_check = BRANCH_HALT_VOTED,
	.hwcg_reg = 0x8084,
	.hwcg_bit = 1,
	.clkr = {
		.enable_reg = 0x8084,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data) {
			.name = "eva_cc_mvs0_clk",
			.parent_hws = (const struct clk_hw*[]) {
				&eva_cc_mvs0_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch eva_cc_mvs0_shift_clk = {
	.halt_reg = 0x80d8,
	.halt_check = BRANCH_HALT_VOTED,
	.hwcg_reg = 0x80d8,
	.hwcg_bit = 1,
	.clkr = {
		.enable_reg = 0x80d8,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data) {
			.name = "eva_cc_mvs0_shift_clk",
			.parent_hws = (const struct clk_hw*[]) {
				&eva_cc_xo_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch eva_cc_mvs0c_clk = {
	.halt_reg = 0x8050,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x8050,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data) {
			.name = "eva_cc_mvs0c_clk",
			.parent_hws = (const struct clk_hw*[]) {
				&eva_cc_mvs0c_div2_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch eva_cc_mvs0c_ctl_freerun_clk = {
	.halt_reg = 0x8064,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x8064,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data) {
			.name = "eva_cc_mvs0c_ctl_freerun_clk",
			.parent_hws = (const struct clk_hw*[]) {
				&eva_cc_mvs0c_div2_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch eva_cc_mvs0c_debug_clk = {
	.halt_reg = 0x804c,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x804c,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data) {
			.name = "eva_cc_mvs0c_debug_clk",
			.parent_hws = (const struct clk_hw*[]) {
				&eva_cc_mvs0c_div2_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch eva_cc_mvs0c_freerun_clk = {
	.halt_reg = 0x8060,
	.halt_check = BRANCH_HALT,
	.clkr = {
		.enable_reg = 0x8060,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data) {
			.name = "eva_cc_mvs0c_freerun_clk",
			.parent_hws = (const struct clk_hw*[]) {
				&eva_cc_mvs0c_div2_div_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct clk_branch eva_cc_mvs0c_shift_clk = {
	.halt_reg = 0x80dc,
	.halt_check = BRANCH_HALT_VOTED,
	.hwcg_reg = 0x80dc,
	.hwcg_bit = 1,
	.clkr = {
		.enable_reg = 0x80dc,
		.enable_mask = BIT(0),
		.hw.init = &(const struct clk_init_data) {
			.name = "eva_cc_mvs0c_shift_clk",
			.parent_hws = (const struct clk_hw*[]) {
				&eva_cc_xo_clk_src.clkr.hw,
			},
			.num_parents = 1,
			.flags = CLK_SET_RATE_PARENT,
			.ops = &clk_branch2_ops,
		},
	},
};

static struct gdsc eva_cc_mvs0c_gdsc = {
	.gdscr = 0x8034,
	.en_rest_wait_val = 0x2,
	.en_few_wait_val = 0x2,
	.clk_dis_wait_val = 0x6,
	.pd = {
		.name = "eva_cc_mvs0c_gdsc",
	},
	.pwrsts = PWRSTS_OFF_ON,
	.flags = POLL_CFG_GDSCR | RETAIN_FF_ENABLE,
};

static struct gdsc eva_cc_axi0_cx_int_gdsc = {
	.gdscr = 0x8100,
	.en_rest_wait_val = 0x2,
	.en_few_wait_val = 0x2,
	.clk_dis_wait_val = 0xf,
	.pd = {
		.name = "eva_cc_axi0_cx_int_gdsc",
	},
	.parent = &eva_cc_mvs0c_gdsc.pd,
	.pwrsts = PWRSTS_OFF_ON,
	.flags = HW_CTRL_TRIGGER | POLL_CFG_GDSCR | RETAIN_FF_ENABLE,
};

static struct gdsc eva_cc_mm_int_gdsc = {
	.gdscr = 0x80e8,
	.en_rest_wait_val = 0x2,
	.en_few_wait_val = 0x2,
	.clk_dis_wait_val = 0x2,
	.pd = {
		.name = "eva_cc_mm_int_gdsc",
	},
	.parent = &eva_cc_axi0_cx_int_gdsc.pd,
	.pwrsts = PWRSTS_OFF_ON,
	.flags = HW_CTRL_TRIGGER | POLL_CFG_GDSCR | RETAIN_FF_ENABLE,
};

static struct gdsc eva_cc_mvs0_gdsc = {
	.gdscr = 0x8070,
	.en_rest_wait_val = 0x2,
	.en_few_wait_val = 0x2,
	.clk_dis_wait_val = 0x6,
	.pd = {
		.name = "eva_cc_mvs0_gdsc",
	},
	.parent = &eva_cc_mm_int_gdsc.pd,
	.pwrsts = PWRSTS_OFF_ON,
	.flags = HW_CTRL_TRIGGER | POLL_CFG_GDSCR | RETAIN_FF_ENABLE,
};

static struct clk_regmap *eva_cc_hawi_clocks[] = {
	[EVA_CC_AHB_CLK_SRC] = &eva_cc_ahb_clk_src.clkr,
	[EVA_CC_CX_AXI0_CLK] = &eva_cc_cx_axi0_clk.clkr,
	[EVA_CC_MVS0_CLK] = &eva_cc_mvs0_clk.clkr,
	[EVA_CC_MVS0_CLK_SRC] = &eva_cc_mvs0_clk_src.clkr,
	[EVA_CC_MVS0_DIV_CLK_SRC] = &eva_cc_mvs0_div_clk_src.clkr,
	[EVA_CC_MVS0_SHIFT_CLK] = &eva_cc_mvs0_shift_clk.clkr,
	[EVA_CC_MVS0C_CLK] = &eva_cc_mvs0c_clk.clkr,
	[EVA_CC_MVS0C_CTL_FREERUN_CLK] = &eva_cc_mvs0c_ctl_freerun_clk.clkr,
	[EVA_CC_MVS0C_DEBUG_CLK] = &eva_cc_mvs0c_debug_clk.clkr,
	[EVA_CC_MVS0C_DIV2_DIV_CLK_SRC] = &eva_cc_mvs0c_div2_div_clk_src.clkr,
	[EVA_CC_MVS0C_FREERUN_CLK] = &eva_cc_mvs0c_freerun_clk.clkr,
	[EVA_CC_MVS0C_SHIFT_CLK] = &eva_cc_mvs0c_shift_clk.clkr,
	[EVA_CC_PLL0] = &eva_cc_pll0.clkr,
	[EVA_CC_XO_CLK_SRC] = &eva_cc_xo_clk_src.clkr,
};

static struct gdsc *eva_cc_hawi_gdscs[] = {
	[EVA_CC_AXI0_CX_INT_GDSC] = &eva_cc_axi0_cx_int_gdsc,
	[EVA_CC_MM_INT_GDSC] = &eva_cc_mm_int_gdsc,
	[EVA_CC_MVS0_GDSC] = &eva_cc_mvs0_gdsc,
	[EVA_CC_MVS0C_GDSC] = &eva_cc_mvs0c_gdsc,
};

static const struct qcom_reset_map eva_cc_hawi_resets[] = {
	[EVA_CC_AXI0_CX_INT_BCR] = { 0x80fc },
	[EVA_CC_INTERFACE_BCR] = { 0x8098 },
	[EVA_CC_MM_INT_BCR] = { 0x80e4 },
	[EVA_CC_MVS0_BCR] = { 0x806c },
	[EVA_CC_MVS0C_CLK_ARES] = { 0x8050, 2 },
	[EVA_CC_MVS0C_BCR] = { 0x8030 },
	[EVA_CC_MVS0C_FREERUN_CLK_ARES] = { 0x8060, 2 },
};

static struct clk_alpha_pll *eva_cc_hawi_plls[] = {
	&eva_cc_pll0,
};

static const u32 eva_cc_hawi_critical_cbcrs[] = {
	0x809c, /* EVA_CC_AHB_CLK */
	0x8118, /* EVA_CC_CX_DBGCH_XO_CLK */
	0x8114, /* EVA_CC_CX_XO_CLK */
	0x80d4, /* EVA_CC_DBGCH_XO_CLK */
	0x80e0, /* EVA_CC_SLEEP_CLK */
	0x80d0, /* EVA_CC_TS_XO_CLK */
	0x80cc, /* EVA_CC_XO_CLK */
};

static const struct regmap_config eva_cc_hawi_regmap_config = {
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.max_register = 0xa00c,
	.fast_io = true,
};

static const struct qcom_cc_driver_data eva_cc_hawi_driver_data = {
	.alpha_plls = eva_cc_hawi_plls,
	.num_alpha_plls = ARRAY_SIZE(eva_cc_hawi_plls),
	.clk_cbcrs = eva_cc_hawi_critical_cbcrs,
	.num_clk_cbcrs = ARRAY_SIZE(eva_cc_hawi_critical_cbcrs),
};

static const struct qcom_cc_desc eva_cc_hawi_desc = {
	.config = &eva_cc_hawi_regmap_config,
	.clks = eva_cc_hawi_clocks,
	.num_clks = ARRAY_SIZE(eva_cc_hawi_clocks),
	.resets = eva_cc_hawi_resets,
	.num_resets = ARRAY_SIZE(eva_cc_hawi_resets),
	.gdscs = eva_cc_hawi_gdscs,
	.num_gdscs = ARRAY_SIZE(eva_cc_hawi_gdscs),
	.use_rpm = true,
	.driver_data = &eva_cc_hawi_driver_data,
};

static const struct of_device_id eva_cc_hawi_match_table[] = {
	{ .compatible = "qcom,hawi-evacc" },
	{ }
};
MODULE_DEVICE_TABLE(of, eva_cc_hawi_match_table);

static int eva_cc_hawi_probe(struct platform_device *pdev)
{
	return qcom_cc_probe(pdev, &eva_cc_hawi_desc);
}

static struct platform_driver eva_cc_hawi_driver = {
	.probe = eva_cc_hawi_probe,
	.driver = {
		.name = "evacc-hawi",
		.of_match_table = eva_cc_hawi_match_table,
	},
};

module_platform_driver(eva_cc_hawi_driver);

MODULE_DESCRIPTION("QTI EVACC Hawi Driver");
MODULE_LICENSE("GPL");
