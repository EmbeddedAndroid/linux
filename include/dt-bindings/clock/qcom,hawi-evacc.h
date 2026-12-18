/* SPDX-License-Identifier: (GPL-2.0-only OR BSD-2-Clause) */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef _DT_BINDINGS_CLK_QCOM_EVACC_HAWI_H
#define _DT_BINDINGS_CLK_QCOM_EVACC_HAWI_H

/* EVA_CC clocks */
#define EVA_CC_AHB_CLK_SRC				0
#define EVA_CC_CX_AXI0_CLK				1
#define EVA_CC_MVS0_CLK					2
#define EVA_CC_MVS0_CLK_SRC				3
#define EVA_CC_MVS0_DIV_CLK_SRC				4
#define EVA_CC_MVS0_SHIFT_CLK				5
#define EVA_CC_MVS0C_CLK				6
#define EVA_CC_MVS0C_CTL_FREERUN_CLK			7
#define EVA_CC_MVS0C_DEBUG_CLK				8
#define EVA_CC_MVS0C_DIV2_DIV_CLK_SRC			9
#define EVA_CC_MVS0C_FREERUN_CLK			10
#define EVA_CC_MVS0C_SHIFT_CLK				11
#define EVA_CC_PLL0					12
#define EVA_CC_XO_CLK_SRC				13

/* EVA_CC power domains */
#define EVA_CC_AXI0_CX_INT_GDSC				0
#define EVA_CC_MM_INT_GDSC				1
#define EVA_CC_MVS0_GDSC				2
#define EVA_CC_MVS0C_GDSC				3

/* EVA_CC resets */
#define EVA_CC_AXI0_CX_INT_BCR				0
#define EVA_CC_INTERFACE_BCR				1
#define EVA_CC_MM_INT_BCR				2
#define EVA_CC_MVS0_BCR					3
#define EVA_CC_MVS0C_CLK_ARES				4
#define EVA_CC_MVS0C_BCR				5
#define EVA_CC_MVS0C_FREERUN_CLK_ARES			6

#endif /* _DT_BINDINGS_CLK_QCOM_EVACC_HAWI_H */
