/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_PLATFORM_DATA_HCI_H4P_N770_H
#define _LINUX_PLATFORM_DATA_HCI_H4P_N770_H

#include <linux/types.h>

#define N770_BT_CHIP_CSR	1
#define N770_BT_CHIP_TI		2

struct n770_h4p_pdata {
	u8 chip_type;
	u8 bt_uart;
	u8 bt_sysclk;
	u8 bd_addr[6];
	const char *clk_name;
};

#endif /* _LINUX_PLATFORM_DATA_HCI_H4P_N770_H */
