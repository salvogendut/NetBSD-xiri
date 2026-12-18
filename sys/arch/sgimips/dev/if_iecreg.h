/*	$NetBSD$	*/

/*-
 * Copyright (c) 2026 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * This code is derived from software contributed to The NetBSD Foundation
 * by the Xiri project.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef _SGIMIPS_IF_IECREG_H_
#define _SGIMIPS_IF_IECREG_H_

/* IOC3 Ethernet.  All offsets are from the start of the IOC3 window. */
#define IEC_GPCR_SET	0x034
#define  IEC_PHY_OUTPUT	__BIT(5)
#define IEC_GPPR5	0x054	/* PHY reset, active low */

#define IEC_EMCR	0x0f0	/* MAC control */
#define  IEC_FDX	__BIT(0)
#define  IEC_PROMISC	__BIT(1)
#define  IEC_PAD	__BIT(2)
#define  IEC_RXOFF	__BITS(8,3)	/* halfwords from buffer start */
#define  IEC_PARITY	__BIT(9)
#define  IEC_SSRAM128	__BIT(12)
#define  IEC_TXDMA	__BIT(13)
#define  IEC_TXEN	__BIT(14)
#define  IEC_RXDMA	__BIT(15)
#define  IEC_RXEN	__BIT(16)
#define  IEC_IDLE	__BIT(21)
#define  IEC_RESET	__BIT(31)
#define IEC_EISR	0x0f4	/* interrupt status, write one to clear */
#define IEC_EIER	0x0f8	/* interrupt enable */
#define  IEC_RX_TIMER	__BIT(0)
#define  IEC_RX_EMPTY	__BIT(2)
#define  IEC_RX_OVER	__BIT(3)
#define  IEC_RX_PCI	__BIT(4)
#define  IEC_RX_PARITY	__BIT(5)
#define  IEC_TX_ERRORS	__BITS(21,17)
#define  IEC_TX_DONE	__BIT(22)
#define  IEC_TX_PCI	__BIT(25)
#define  IEC_TX_PARITY	__BIT(26)
#define IEC_ERCSR	0x0fc	/* receive threshold */
#define IEC_ERBR_H	0x100	/* receive ring base */
#define IEC_ERBR_L	0x104
#define IEC_ERBAR	0x108	/* receive barrier address */
#define IEC_ERCIR	0x10c	/* receive consumer, byte offset */
#define IEC_ERPIR	0x110	/* receive producer, byte offset */
#define  IEC_ARM	__BIT(31)
#define IEC_ERTR	0x114	/* receive interrupt timer */
#define IEC_ETCSR	0x118	/* transmit interpacket gaps */
#define  IEC_GAP_FDX	0x151515
#define  IEC_GAP_HDX	0x110b15
#define IEC_ERSR	0x11c	/* collision backoff seed */
#define IEC_ETBR_H	0x128	/* transmit ring base */
#define IEC_ETBR_L	0x12c
#define IEC_ETCIR	0x130	/* transmit consumer, byte offset */
#define IEC_ETPIR	0x134	/* transmit producer, byte offset */
#define IEC_EMAR_H	0x138	/* station address */
#define IEC_EMAR_L	0x13c
#define IEC_EHAR_H	0x140	/* multicast hash */
#define IEC_EHAR_L	0x144
#define IEC_MICR	0x148	/* MII management control */
#define  IEC_MII_REG	__BITS(4,0)
#define  IEC_MII_PHY	__BITS(9,5)
#define  IEC_MII_READ	__BIT(10)
#define  IEC_MII_BUSY	__BIT(11)
#define IEC_MIDR_R	0x14c
#define IEC_MIDR_W	0x150
#define IEC_SSRAM	0x40000	/* 16 data bits per 32-bit slot */

/* DMA fields in memory are big-endian. */
struct iec_txdesc {
	uint32_t command;
#define  IEC_TX_LENGTH	__BITS(10,0)
#define  IEC_TX_INTR	__BIT(12)
#define  IEC_TX_INLINE	__BIT(16)
#define  IEC_TX_BUF1	__BIT(17)
	uint32_t counts;
#define  IEC_TX_NBUF1	__BITS(18,8)
	uint64_t buf1;
	uint64_t buf2;
	uint8_t data[104];
};

struct iec_rxhdr {
	uint32_t status;
#define  IEC_RX_VALID	__BIT(31)
#define  IEC_RX_LENGTH	__BITS(26,16)	/* includes FCS */
	uint32_t errors;
#define  IEC_RX_BAD	__BIT(29)
#define  IEC_RX_GOOD	__BIT(30)
};

#endif /* _SGIMIPS_IF_IECREG_H_ */
