/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_KTZ8866_H
#define _LINUX_KTZ8866_H

#include <linux/types.h>

#if IS_ENABLED(CONFIG_BACKLIGHT_KTZ8866)
int ktz8866_set_lcd_bias(bool enable);
#else
static inline int ktz8866_set_lcd_bias(bool enable)
{
	return 0;
}
#endif

#endif /* _LINUX_KTZ8866_H */
