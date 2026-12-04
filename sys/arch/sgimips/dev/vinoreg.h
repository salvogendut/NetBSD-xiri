/*	$NetBSD$	*/

/*
 * Register definitions for the SGI VINO (Video In, No Out) ASIC on the
 * Indy's GIO bus.  Derived from the SGI VINO programming model as exercised
 * by IRIX 6.5 and reproduced by the iris emulator's VINO device model.
 *
 * VINO lives at physical 0x00080000 and is reached through the uncached GIO
 * alias at 0x1f080000.  Each 32-bit register occupies the low word of a
 * 64-bit slot, so registers are spaced 8 bytes apart.
 */

#ifndef _SGIMIPS_DEV_VINOREG_H_
#define _SGIMIPS_DEV_VINOREG_H_

#define	VINO_REG_SIZE		0x10000	/* 64 KB register window */

/* Global registers. */
#define	VINO_REV_ID		0x0000	/* chip_id[7:4], rev[3:0]; VINO=0xb0 */
#define	VINO_CONTROL		0x0008	/* global control, see VINO_CTRL_* */
#define	VINO_INTR_STATUS	0x0010	/* write 0 in a bit to clear it */
#define	VINO_I2C_CONTROL	0x001c	/* low word of the CDMC/DMSD control slot */
#define	VINO_I2C_DATA		0x0024	/* low word of the I2C data slot */
#define	VINO_I2C_NOT_IDLE	(1U << 0)
#define	VINO_I2C_READ		(1U << 1)
#define	VINO_I2C_HOLD		(1U << 2)
#define	VINO_I2C_BUSY		(1U << 4)
#define	VINO_I2C_NACK		(1U << 5)
#define	VINO_I2C_ERROR		(1U << 7)

/* Digital IndyCam controller, eight-bit I2C addresses. */
#define	INDYCAM_WRITE		0x56
#define	INDYCAM_READ		0x57
#define	INDYCAM_CONTROL		0x00
#define	INDYCAM_CONTROL_AGC	0x01
#define	INDYCAM_CONTROL_AWB	0x02
#define	INDYCAM_GAIN		0x02
#define	INDYCAM_VERSION		0x0e
#define	INDYCAM_VERSION_10	0x10
#define	INDYCAM_VERSION_12	0x12

/* Per-channel register blocks.  Channel A is the only one we drive. */
#define	VINO_CHA_BASE		0x0028
#define	VINO_CHB_BASE		0x00b0

#define	VINO_CH_ALPHA		0x0000	/* [7:0] blend factor */
#define	VINO_CH_CLIP_START	0x0008	/* x[9:0] yodd[18:10] yeven[27:19] */
#define	VINO_CH_CLIP_END	0x0010	/* same encoding */
#define	VINO_CH_FRAME_RATE	0x0018	/* field mask [12:1] + PAL bit[0] */
#define	VINO_CH_FIELD_COUNTER	0x0020	/* r: 16-bit field counter */
#define	VINO_CH_LINE_SIZE	0x0028	/* row stride in bytes, minus 8 */
#define	VINO_CH_LINE_COUNT	0x0030
#define	VINO_CH_PAGE_INDEX	0x0038	/* byte offset within current 4K page */
#define	VINO_CH_NEXT_4_DESC	0x0040	/* pointer to next 4 descriptors */
#define	VINO_CH_DESC_TABLE_PTR	0x0048	/* pointer to start of descriptor table */
#define	VINO_CH_DESC_0		0x0050	/* descriptor cache 0..3 */
#define	VINO_CH_DESC_1		0x0058
#define	VINO_CH_DESC_2		0x0060
#define	VINO_CH_DESC_3		0x0068
#define	VINO_CH_FIFO_THRESHOLD	0x0070	/* FIFO DMA threshold, bits [9:3] */

#define	VINO_CHA(reg)		(VINO_CHA_BASE + (reg))

/* VINO_CONTROL bits (channel A shown; channel B is shifted up by 18). */
#define	VINO_CTRL_ENDIAN_LITTLE	(1U << 0)
#define	VINO_CTRL_A_FIELD_INT	(1U << 1)  /* end-of-field interrupt enable */
#define	VINO_CTRL_A_FIFO_INT	(1U << 2)  /* FIFO overflow interrupt enable */
#define	VINO_CTRL_A_DESC_INT	(1U << 3)  /* end-of-descriptor interrupt enable */
#define	VINO_CTRL_A_DMA_EN	(1U << 7)  /* enable channel A DMA capture */
#define	VINO_CTRL_A_INTERLEAVE	(1U << 8)  /* interleave even+odd into one frame */
#define	VINO_CTRL_A_SYNC	(1U << 9)  /* sync channels A and B */
#define	VINO_CTRL_A_SELECT_D1	(1U << 10) /* 0=SAA7191, 1=D1/IndyCam (CDMC) */
#define	VINO_CTRL_A_RGB		(1U << 11) /* 0=YUV 4:2:2, 1=RGBA32 */
#define	VINO_CTRL_A_LUMA_ONLY	(1U << 12)
#define	VINO_CTRL_A_DECIMATE_EN	(1U << 13)
#define	VINO_CTRL_A_DITHER	(1U << 18)

/* VINO_INTR_STATUS bits. */
#define	VINO_ISR_A_EOF		(1U << 0)  /* channel A end-of-field */
#define	VINO_ISR_A_FIFO		(1U << 1)  /* channel A FIFO overflow */
#define	VINO_ISR_A_DESC		(1U << 2)  /* channel A end-of-descriptor (STOP) */
#define	VINO_ISR_B_EOF		(1U << 3)
#define	VINO_ISR_B_FIFO		(1U << 4)
#define	VINO_ISR_B_DESC		(1U << 5)
#define	VINO_ISR_MASK		0x3f

/* Clip register field encodings. */
#define	VINO_CLIP_X_SHIFT	0
#define	VINO_CLIP_YODD_SHIFT	10
#define	VINO_CLIP_YEVEN_SHIFT	19
#define	VINO_CLIP(x, yodd, yeven) \
	(((x) & 0x3ff) | (((yodd) & 0x1ff) << 10) | (((yeven) & 0x1ff) << 19))

/* DMA descriptor control bits.  A descriptor is a 32-bit word whose low 30
 * bits (masked, 16-byte aligned) address a 4 KB frame-buffer page. */
#define	VINO_DESC_PTR_MASK	0x3ffffff0U
#define	VINO_DESC_STOP		(1U << 31) /* terminate DMA; raise DESC */
#define	VINO_DESC_JUMP		(1U << 30) /* low bits point to next desc block */

#endif /* _SGIMIPS_DEV_VINOREG_H_ */
