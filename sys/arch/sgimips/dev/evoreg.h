/*	$NetBSD$	*/

/* OCTANE Personal Video. Offsets in the GIO Bridge short window. */
#ifndef _SGIMIPS_DEV_EVOREG_H_
#define _SGIMIPS_DEV_EVOREG_H_

#define EVO_VGI1_A		0x200000
#define EVO_VGI1_B		0x600000
#define EVO_BOARD		0x700000
#define EVO_UNUSED		0x800000
#define EVO_PRODUCT		0x11114200U	/* four GIO ID bytes */
#define EVO_SCALER_INDEX	(EVO_BOARD + 0x3004)
#define EVO_SCALER_DATA		(EVO_BOARD + 0x3014)
#define EVO_REVISION		(EVO_BOARD + 0xe004)
#define EVO_VGI1_PIN		4	/* first VGI1 on local Bridge */

/* VGI1 A, channel 1, 64-bit registers. */
#define VGI1_CH1		(EVO_VGI1_A + 0x1000)
#define VGI1_SETUP		(VGI1_CH1 + 0x000)
#define VGI1_INTR_ENABLE	(VGI1_CH1 + 0x010)
#define VGI1_HORIZONTAL		(VGI1_CH1 + 0x020)
#define VGI1_VERTICAL		(VGI1_CH1 + 0x030)
#define VGI1_STRIDE		(VGI1_CH1 + 0x040)
#define VGI1_TRIGGER		(VGI1_CH1 + 0x200)
#define VGI1_OFFSET		(VGI1_CH1 + 0x210)
#define VGI1_PAGES		(VGI1_CH1 + 0x220)
#define VGI1_STATUS		(VGI1_CH1 + 0x300)

#define VGI1_CAPTURE_422	0x9fff00401080ULL
#define VGI1_TRIG_ON		__BIT(0)
#define VGI1_TRIG_ABORT		__BIT(1)
#define VGI1_STAT_FIELD		__BIT(0)
#define VGI1_STAT_TAKEN		__BIT(1)
#define VGI1_STAT_DONE		__BIT(3)
#define VGI1_STAT_MOVING	__BIT(5)
#define VGI1_STAT_ERROR		__BITS(13, 8)
#define VGI1_STAT_SECOND	__BIT(32)
#define VGI1_EVENTS		(VGI1_STAT_FIELD | VGI1_STAT_TAKEN | \
				 VGI1_STAT_DONE | VGI1_STAT_ERROR)

#define VGI1_PAGE_SIZE		0x4000
#define VGI1_LAST_PAGE		__BITS(35, 32)
#define VGI1_LINE_DOWN		__BIT(48)

#endif
