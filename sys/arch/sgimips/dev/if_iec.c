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

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

/*
 * SGI Octane onboard IOC3 Ethernet.  The chip shares its PCI function
 * with the UARTs, PS/2, GPIO and clock.  Leave the PROM's device window
 * alone, reset only the MAC and PHY, and use INTA (Bridge pin 2).
 */

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/callout.h>
#include <sys/device.h>
#include <sys/ioctl.h>
#include <sys/kernel.h>
#include <sys/mbuf.h>
#include <sys/socket.h>
#include <sys/systm.h>

#include <net/bpf.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_ether.h>
#include <net/if_media.h>

#include <dev/mii/miivar.h>
#include <dev/pci/pcidevs.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include <machine/intr.h>
#include <machine/ip30_arcs64.h>
#include <machine/machtype.h>
#include <machine/sysconf.h>

#include <sgimips/dev/if_iecreg.h>

#define IEC_BASE	0x1f600000UL
#define IEC_SIZE	0x00080000

#define IEC_NTXDESC	128	/* 16 KB ring */
#define IEC_NRXDESC	512	/* 4 KB ring */
#define IEC_NTXBUF	32
#define IEC_NRXBUF	64
#define IEC_BUFSIZE	2048
#define IEC_RXSTART	10	/* status, error word, then align IP */
#define IEC_MAXFRAME	(ETHER_MAX_LEN + ETHER_VLAN_ENCAP_LEN)

#define IEC_RXERR	(IEC_RX_EMPTY | IEC_RX_OVER)
#define IEC_FATAL	(IEC_RX_PCI | IEC_RX_PARITY | IEC_TX_PCI | IEC_TX_PARITY)
#define IEC_INTRS	(IEC_RX_TIMER | IEC_RXERR | IEC_TX_DONE | \
			 IEC_TX_ERRORS | IEC_FATAL)

/*
 * The Bridge tag maps RAM into the 32-bit direct DMA window.  Align the
 * allocation to the TX ring.  Each packet occupies its own slot and can
 * never cross the IOC3's 16 KB transmit boundary.  Only expose as many
 * pointers to the MAC as there are distinct buffers.
 */
struct iec_dma {
	struct iec_txdesc tx[IEC_NTXDESC];
	uint64_t rx[IEC_NRXDESC];
	uint8_t txbuf[IEC_NTXBUF][IEC_BUFSIZE];
	uint8_t rxbuf[IEC_NRXBUF][IEC_BUFSIZE];
};

CTASSERT(sizeof(struct iec_txdesc) == 128);
CTASSERT(offsetof(struct iec_dma, rx) % 4096 == 0);
CTASSERT(offsetof(struct iec_dma, txbuf) % IEC_BUFSIZE == 0);
CTASSERT(offsetof(struct iec_dma, rxbuf) % IEC_BUFSIZE == 0);
CTASSERT(IEC_NTXDESC % IEC_NTXBUF == 0 && IEC_NTXBUF < IEC_NTXDESC);
CTASSERT(IEC_NRXDESC % IEC_NRXBUF == 0 && IEC_NRXBUF < IEC_NRXDESC);
CTASSERT(IEC_RXSTART + IEC_MAXFRAME <= IEC_BUFSIZE);

struct iec_softc {
	device_t sc_dev;
	struct ethercom sc_ec;
	struct mii_data sc_mii;
	callout_t sc_tick;
	bus_space_handle_t sc_ioh;
	bus_dma_tag_t sc_dmat;
	bus_dma_segment_t sc_seg;
	bus_dmamap_t sc_map;
	struct iec_dma *sc_dma;
	void *sc_ih;
	uint32_t sc_emcr;
	unsigned int sc_rxcons;
	unsigned int sc_txcons;
	unsigned int sc_txprod;
	unsigned int sc_txpending;
};

static int	iec_match(device_t, cfdata_t, void *);
static void	iec_attach(device_t, device_t, void *);
static int	iec_intr(void *);
static int	iec_init(struct ifnet *);
static void	iec_stop(struct ifnet *, int);
static int	iec_quiesce(struct iec_softc *);
static bool	iec_shutdown(device_t, int);
static void	iec_reclaim(struct iec_softc *, unsigned int, bool);
static void	iec_start(struct ifnet *);
static void	iec_watchdog(struct ifnet *);
static int	iec_ioctl(struct ifnet *, u_long, void *);
static void	iec_tick(void *);
static void	iec_statchg(struct ifnet *);

CFATTACH_DECL_NEW(iec, sizeof(struct iec_softc),
    iec_match, iec_attach, NULL, NULL);

static uint32_t
iec_read(struct iec_softc *sc, bus_size_t reg)
{
	return bus_space_read_4(normal_memt, sc->sc_ioh, reg);
}

static void
iec_write(struct iec_softc *sc, bus_size_t reg, uint32_t value)
{
	bus_space_write_4(normal_memt, sc->sc_ioh, reg, value);
}

#define IEC_ADDR(sc, member) \
	((sc)->sc_map->dm_segs[0].ds_addr + offsetof(struct iec_dma, member))
#define IEC_SYNC(sc, member, ops) \
	bus_dmamap_sync((sc)->sc_dmat, (sc)->sc_map, \
	    offsetof(struct iec_dma, member), sizeof((sc)->sc_dma->member), ops)

static int
iec_alloc(struct iec_softc *sc)
{
	const bus_size_t size = sizeof(struct iec_dma);
	bus_dma_tag_t tag = sc->sc_dmat;
	int error, nseg;

	error = bus_dmamem_alloc(tag, size, 16384, 0, &sc->sc_seg, 1, &nseg,
	    BUS_DMA_NOWAIT);
	if (error)
		return error;
	error = bus_dmamem_map(tag, &sc->sc_seg, nseg, size,
	    (void **)&sc->sc_dma, BUS_DMA_NOWAIT | BUS_DMA_COHERENT);
	if (error)
		goto free;
	error = bus_dmamap_create(tag, size, 1, size, 0, BUS_DMA_NOWAIT,
	    &sc->sc_map);
	if (error)
		goto unmap;
	error = bus_dmamap_load(tag, sc->sc_map, sc->sc_dma, size, NULL,
	    BUS_DMA_NOWAIT);
	if (error)
		goto destroy;
	return 0;

destroy:
	bus_dmamap_destroy(tag, sc->sc_map);
unmap:
	bus_dmamem_unmap(tag, sc->sc_dma, size);
free:
	bus_dmamem_free(tag, &sc->sc_seg, nseg);
	return error;
}

static int
iec_reset(struct iec_softc *sc)
{
	iec_write(sc, IEC_EIER, 0);
	iec_write(sc, IEC_EMCR, IEC_RESET);
	for (int i = 0; i < 10000; i++) {
		if (iec_read(sc, IEC_EMCR) & IEC_IDLE) {
			iec_write(sc, IEC_EMCR, 0);
			iec_write(sc, IEC_ETCIR, 0);
			iec_write(sc, IEC_ETPIR, 0);
			iec_write(sc, IEC_ERCIR, 0);
			iec_write(sc, IEC_ERPIR, 0);
			return 0;
		}
		delay(10);
	}
	device_printf(sc->sc_dev, "MAC reset timeout\n");
	return ETIMEDOUT;
}

static int
iec_mii_wait(struct iec_softc *sc)
{
	for (int i = 0; i < 1000; i++) {
		if ((iec_read(sc, IEC_MICR) & IEC_MII_BUSY) == 0)
			return 0;
		delay(1);
	}
	return ETIMEDOUT;
}

static int
iec_mii_read(device_t self, int phy, int reg, uint16_t *value)
{
	struct iec_softc *sc = device_private(self);

	if (iec_mii_wait(sc))
		return ETIMEDOUT;
	iec_write(sc, IEC_MICR, __SHIFTIN(phy, IEC_MII_PHY) |
	    __SHIFTIN(reg, IEC_MII_REG) | IEC_MII_READ);
	if (iec_mii_wait(sc))
		return ETIMEDOUT;
	*value = iec_read(sc, IEC_MIDR_R);
	return 0;
}

static int
iec_mii_write(device_t self, int phy, int reg, uint16_t value)
{
	struct iec_softc *sc = device_private(self);

	if (iec_mii_wait(sc))
		return ETIMEDOUT;
	iec_write(sc, IEC_MIDR_W, value);
	iec_write(sc, IEC_MICR, __SHIFTIN(phy, IEC_MII_PHY) |
	    __SHIFTIN(reg, IEC_MII_REG));
	return iec_mii_wait(sc);
}

static void
iec_statchg(struct ifnet *ifp)
{
	struct iec_softc *sc = ifp->if_softc;

	if (sc->sc_mii.mii_media_active & IFM_FDX) {
		sc->sc_emcr |= IEC_FDX;
		iec_write(sc, IEC_ETCSR, IEC_GAP_FDX);
	} else {
		sc->sc_emcr &= ~IEC_FDX;
		iec_write(sc, IEC_ETCSR, IEC_GAP_HDX);
	}
	iec_write(sc, IEC_EMCR, sc->sc_emcr);
}

static int
iec_match(device_t parent, cfdata_t match, void *aux)
{
	const struct pci_attach_args *pa = aux;

	return mach_type == MACH_SGI_IP30 && pa->pa_bus == 0 &&
	    pa->pa_device == 2 && pa->pa_function == 0 &&
	    PCI_VENDOR(pa->pa_id) == PCI_VENDOR_SGI &&
	    PCI_PRODUCT(pa->pa_id) == PCI_PRODUCT_SGI_IOC3;
}

static void
iec_attach(device_t parent, device_t self, void *aux)
{
	static const uint8_t zero[ETHER_ADDR_LEN];
	struct iec_softc *sc = device_private(self);
	struct pci_attach_args pa = *(struct pci_attach_args *)aux;
	struct ifnet *ifp = &sc->sc_ec.ec_if;
	struct mii_data *mii = &sc->sc_mii;
	pci_intr_handle_t ih;
	char intrbuf[PCI_INTRSTR_LEN];
	uint8_t enaddr[ETHER_ADDR_LEN];
	const char *mac;
	pcireg_t csr;
	int error;

	sc->sc_dev = self;
	sc->sc_dmat = pa.pa_dmat;
	aprint_naive(": Ethernet controller\n");
	aprint_normal(": SGI IOC3 Ethernet\n");

	/* ARCS obtains the station address from the base I/O 1-Wire bus. */
	mac = ip30_arcs64_getenv("eaddr");
	if (mac == NULL || ether_aton_r(enaddr, sizeof(enaddr), mac) ||
	    ETHER_IS_MULTICAST(enaddr) ||
	    memcmp(enaddr, zero, sizeof(enaddr)) == 0) {
		aprint_error_dev(self, "invalid PROM ethernet address\n");
		return;
	}
	/*
	 * BAR0 holds a PCI address.  The IOC3's native-endian XIO window
	 * is separate from the byte-swapped PCI space used by the ISPs.
	 */
	if (bus_space_map(normal_memt, IEC_BASE, IEC_SIZE, 0, &sc->sc_ioh)) {
		aprint_error_dev(self, "cannot map IOC3\n");
		return;
	}
	csr = pci_conf_read(pa.pa_pc, pa.pa_tag, PCI_COMMAND_STATUS_REG);
	pci_conf_write(pa.pa_pc, pa.pa_tag, PCI_COMMAND_STATUS_REG,
	    (csr & 0xffff) | PCI_COMMAND_MEM_ENABLE | PCI_COMMAND_MASTER_ENABLE);
	if (iec_reset(sc))
		goto unmap;

	/* The IOC3 has no PCI interrupt pin register. */
	pa.pa_intrpin = PCI_INTERRUPT_PIN_A;
	if (pci_intr_map(&pa, &ih)) {
		aprint_error_dev(self, "cannot map interrupt\n");
		goto unmap;
	}
	sc->sc_ih = pci_intr_establish(pa.pa_pc, ih, IPL_NET, iec_intr, sc);
	if (sc->sc_ih == NULL) {
		aprint_error_dev(self, "cannot establish interrupt\n");
		goto unmap;
	}
	error = iec_alloc(sc);
	if (error) {
		aprint_error_dev(self, "cannot allocate DMA rings: %d\n", error);
		pci_intr_disestablish(pa.pa_pc, sc->sc_ih);
		goto unmap;
	}

	/* A 64 KB part aliases the two halves of the SSRAM window. */
	iec_write(sc, IEC_EMCR, IEC_SSRAM128 | IEC_PARITY);
	iec_write(sc, IEC_SSRAM, 0x5555);
	iec_write(sc, IEC_SSRAM + 0x20000, 0xaaaa);
	sc->sc_emcr = IEC_PARITY;
	if ((iec_read(sc, IEC_SSRAM) & 0xffff) == 0x5555 &&
	    (iec_read(sc, IEC_SSRAM + 0x20000) & 0xffff) == 0xaaaa)
		sc->sc_emcr |= IEC_SSRAM128;
	iec_write(sc, IEC_EMCR, sc->sc_emcr);
	aprint_normal_dev(self, "address %s, %u KB SSRAM, %s\n",
	    ether_sprintf(enaddr), (sc->sc_emcr & IEC_SSRAM128) ? 128 : 64,
	    pci_intr_string(pa.pa_pc, ih, intrbuf, sizeof(intrbuf)));

	/* Pulse just the active-low PHY reset line. */
	iec_write(sc, IEC_GPPR5, 0);
	iec_write(sc, IEC_GPCR_SET, IEC_PHY_OUTPUT);
	delay(10);
	iec_write(sc, IEC_GPPR5, 1);
	delay(500);

	strlcpy(ifp->if_xname, device_xname(self), sizeof(ifp->if_xname));
	ifp->if_softc = sc;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_ioctl = iec_ioctl;
	ifp->if_init = iec_init;
	ifp->if_stop = iec_stop;
	ifp->if_start = iec_start;
	ifp->if_watchdog = iec_watchdog;
	IFQ_SET_READY(&ifp->if_snd);
	callout_init(&sc->sc_tick, 0);
	callout_setfunc(&sc->sc_tick, iec_tick, sc);

	mii->mii_ifp = ifp;
	mii->mii_readreg = iec_mii_read;
	mii->mii_writereg = iec_mii_write;
	mii->mii_statchg = iec_statchg;
	sc->sc_ec.ec_mii = mii;
	ifmedia_init(&mii->mii_media, 0, ether_mediachange, ether_mediastatus);
	mii_attach(self, mii, 0xffffffff, MII_PHY_ANY, MII_OFFSET_ANY, 0);
	if (LIST_EMPTY(&mii->mii_phys)) {
		aprint_error_dev(self, "no PHY found\n");
		ifmedia_add(&mii->mii_media, IFM_ETHER | IFM_NONE, 0, NULL);
		ifmedia_set(&mii->mii_media, IFM_ETHER | IFM_NONE);
	} else {
		ifmedia_set(&mii->mii_media, IFM_ETHER | IFM_AUTO);
	}
	sc->sc_ec.ec_capabilities |= ETHERCAP_VLAN_MTU;
	if_attach(ifp);
	if_deferred_start_init(ifp, NULL);
	ether_ifattach(ifp, enaddr);
	if (pmf_device_register1(self, NULL, NULL, iec_shutdown))
		pmf_class_network_register(self, ifp);
	else
		aprint_error_dev(self, "cannot register power management\n");
	return;

unmap:
	bus_space_unmap(normal_memt, sc->sc_ioh, IEC_SIZE);
}

static void
iec_filter(struct iec_softc *sc)
{
	struct ethercom *ec = &sc->sc_ec;
	struct ifnet *ifp = &ec->ec_if;
	struct ether_multistep step;
	struct ether_multi *enm;
	uint64_t hash = 0;

	ETHER_LOCK(ec);
	ec->ec_flags &= ~ETHER_F_ALLMULTI;
	sc->sc_emcr &= ~IEC_PROMISC;
	if (ifp->if_flags & IFF_PROMISC) {
		sc->sc_emcr |= IEC_PROMISC;
		hash = UINT64_MAX;
	} else {
		ETHER_FIRST_MULTI(step, ec, enm);
		while (enm != NULL) {
			if (memcmp(enm->enm_addrlo, enm->enm_addrhi,
			    ETHER_ADDR_LEN)) {
				hash = UINT64_MAX;
				break;
			}
			hash |= 1ULL << (ether_crc32_be(enm->enm_addrlo,
			    ETHER_ADDR_LEN) >> 26);
			ETHER_NEXT_MULTI(step, enm);
		}
	}
	if (hash == UINT64_MAX)
		ec->ec_flags |= ETHER_F_ALLMULTI;
	ETHER_UNLOCK(ec);
	iec_write(sc, IEC_EHAR_H, hash >> 32);
	iec_write(sc, IEC_EHAR_L, hash);
	iec_write(sc, IEC_EMCR, sc->sc_emcr);
}

static int
iec_init(struct ifnet *ifp)
{
	struct iec_softc *sc = ifp->if_softc;
	struct iec_dma *dma = sc->sc_dma;
	const uint8_t *ea = (const uint8_t *)CLLADDR(ifp->if_sadl);
	int error;

	error = iec_quiesce(sc);
	if (error)
		return error;

	sc->sc_emcr &= IEC_PARITY | IEC_SSRAM128;
	sc->sc_emcr |= IEC_PAD | __SHIFTIN(IEC_RXSTART / 2, IEC_RXOFF);
	iec_filter(sc);
	iec_statchg(ifp);
	error = ether_mediachange(ifp);
	if (error)
		return error;

	sc->sc_txcons = sc->sc_txprod = sc->sc_txpending = 0;
	sc->sc_rxcons = 0;
	for (unsigned int i = 0; i < IEC_NRXDESC; i++)
		dma->rx[i] = IEC_ADDR(sc, rxbuf[i % IEC_NRXBUF]);
	IEC_SYNC(sc, rx, BUS_DMASYNC_PREWRITE);
	for (unsigned int i = 0; i < IEC_NRXBUF; i++) {
		struct iec_rxhdr *hdr = (void *)dma->rxbuf[i];
		hdr->status = 0;
	}
	IEC_SYNC(sc, rxbuf, BUS_DMASYNC_PREREAD | BUS_DMASYNC_PREWRITE);

	iec_write(sc, IEC_EMAR_H, ea[4] | (ea[5] << 8));
	iec_write(sc, IEC_EMAR_L, ea[0] | (ea[1] << 8) | (ea[2] << 16) |
	    ((uint32_t)ea[3] << 24));
	iec_write(sc, IEC_ETBR_H, 0);
	iec_write(sc, IEC_ETBR_L, IEC_ADDR(sc, tx));
	iec_write(sc, IEC_ERBR_H, 0);
	iec_write(sc, IEC_ERBR_L, IEC_ADDR(sc, rx));
	iec_write(sc, IEC_ERBAR, 0);
	iec_write(sc, IEC_ERTR, 0);
	iec_write(sc, IEC_ERCSR, IEC_NRXBUF / 2);
	iec_write(sc, IEC_ERSR, getticks());
	iec_write(sc, IEC_ERPIR, IEC_ARM | (IEC_NRXBUF * sizeof(uint64_t)));

	ifp->if_flags |= IFF_RUNNING;
	sc->sc_emcr |= IEC_RXDMA | IEC_RXEN | IEC_TXDMA | IEC_TXEN;
	iec_write(sc, IEC_EISR, IEC_INTRS);
	iec_write(sc, IEC_EIER, IEC_INTRS);
	iec_write(sc, IEC_EMCR, sc->sc_emcr);
	callout_schedule(&sc->sc_tick, hz);
	return 0;
}

/* Stop DMA before returning ownership of the rings to the CPU. */
static int
iec_quiesce(struct iec_softc *sc)
{
	struct ifnet *ifp = &sc->sc_ec.ec_if;
	int error;

	if ((ifp->if_flags & IFF_RUNNING) == 0)
		return iec_reset(sc);
	ifp->if_flags &= ~IFF_RUNNING;
	ifp->if_timer = 0;
	callout_stop(&sc->sc_tick);
	sc->sc_emcr &= IEC_PARITY | IEC_SSRAM128;
	iec_write(sc, IEC_EIER, 0);
	iec_write(sc, IEC_EMCR, sc->sc_emcr);
	(void)iec_read(sc, IEC_EMCR);
	mii_down(&sc->sc_mii);
	error = iec_reset(sc);
	if (error)
		return error;
	iec_reclaim(sc, sc->sc_txprod, false);
	IEC_SYNC(sc, rx, BUS_DMASYNC_POSTWRITE);
	IEC_SYNC(sc, rxbuf, BUS_DMASYNC_POSTREAD | BUS_DMASYNC_POSTWRITE);
	return 0;
}

static void
iec_stop(struct ifnet *ifp, int disable)
{
	(void)iec_quiesce(ifp->if_softc);
}

static bool
iec_shutdown(device_t self, int howto)
{
	return iec_quiesce(device_private(self)) == 0;
}

static void
iec_tick(void *arg)
{
	struct iec_softc *sc = arg;
	int s = splnet();

	if (sc->sc_ec.ec_if.if_flags & IFF_RUNNING) {
		mii_tick(&sc->sc_mii);
		callout_schedule(&sc->sc_tick, hz);
	}
	splx(s);
}

static void
iec_watchdog(struct ifnet *ifp)
{
	struct iec_softc *sc = ifp->if_softc;

	device_printf(sc->sc_dev, "transmit timeout\n");
	if_statinc(ifp, if_oerrors);
	if (iec_init(ifp) == 0)
		iec_start(ifp);
}

static int
iec_ioctl(struct ifnet *ifp, u_long cmd, void *data)
{
	int s = splnet();
	int error = ether_ioctl(ifp, cmd, data);

	if (error == ENETRESET) {
		if (ifp->if_flags & IFF_RUNNING)
			iec_filter(ifp->if_softc);
		error = 0;
	}
	iec_start(ifp);
	splx(s);
	return error;
}

static void
iec_start(struct ifnet *ifp)
{
	struct iec_softc *sc = ifp->if_softc;
	unsigned int first = sc->sc_txprod;
	struct mbuf *m;

	if ((ifp->if_flags & IFF_RUNNING) == 0)
		return;
	while (sc->sc_txpending < IEC_NTXBUF) {
		unsigned int i = sc->sc_txprod;
		unsigned int slot = i % IEC_NTXBUF;
		struct iec_txdesc *td = &sc->sc_dma->tx[i];
		unsigned int len, size;
		uint8_t *data;

		IFQ_DEQUEUE(&ifp->if_snd, m);
		if (m == NULL)
			break;
		len = m->m_pkthdr.len;
		if (len < ETHER_HDR_LEN || len > IEC_MAXFRAME - ETHER_CRC_LEN) {
			if_statinc(ifp, if_oerrors);
			m_freem(m);
			continue;
		}
		size = MAX(len, ETHER_MIN_LEN - ETHER_CRC_LEN);
		td->command = IEC_TX_INTR | __SHIFTIN(size, IEC_TX_LENGTH);
		if (size <= sizeof(td->data)) {
			data = td->data;
			td->command |= IEC_TX_INLINE;
			td->counts = size;
		} else {
			data = sc->sc_dma->txbuf[slot];
			td->command |= IEC_TX_BUF1;
			td->counts = __SHIFTIN(size, IEC_TX_NBUF1);
			td->buf1 = IEC_ADDR(sc, txbuf[slot]);
		}
		m_copydata(m, 0, len, data);
		if (size > len)
			memset(data + len, 0, size - len);
		if (td->command & IEC_TX_BUF1)
			IEC_SYNC(sc, txbuf[slot], BUS_DMASYNC_PREWRITE);
		IEC_SYNC(sc, tx[i], BUS_DMASYNC_PREWRITE);
		bpf_mtap(ifp, m, BPF_D_OUT);
		m_freem(m);
		sc->sc_txprod = (i + 1) % IEC_NTXDESC;
		sc->sc_txpending++;
	}
	if (sc->sc_txprod != first) {
		ifp->if_timer = 5;
		iec_write(sc, IEC_ETPIR,
		    sc->sc_txprod * sizeof(struct iec_txdesc));
	}
}

static void
iec_reclaim(struct iec_softc *sc, unsigned int next, bool sent)
{
	struct ifnet *ifp = &sc->sc_ec.ec_if;

	while (sc->sc_txpending != 0 && sc->sc_txcons != next) {
		unsigned int i = sc->sc_txcons;

		IEC_SYNC(sc, tx[i], BUS_DMASYNC_POSTWRITE);
		if (sc->sc_dma->tx[i].command & IEC_TX_BUF1)
			IEC_SYNC(sc, txbuf[i % IEC_NTXBUF],
			    BUS_DMASYNC_POSTWRITE);
		if (sent)
			if_statinc(ifp, if_opackets);
		sc->sc_txcons = (i + 1) % IEC_NTXDESC;
		sc->sc_txpending--;
	}
	if (sc->sc_txpending == 0)
		ifp->if_timer = 0;
}

static void
iec_rx(struct iec_softc *sc)
{
	struct ifnet *ifp = &sc->sc_ec.ec_if;
	unsigned int next, producer;

	next = (iec_read(sc, IEC_ERCIR) / sizeof(uint64_t)) % IEC_NRXDESC;
	while (sc->sc_rxcons != next) {
		unsigned int slot = sc->sc_rxcons % IEC_NRXBUF;
		uint8_t *data = sc->sc_dma->rxbuf[slot];
		struct iec_rxhdr *hdr = (void *)data;
		struct mbuf *m = NULL;
		unsigned int len;

		IEC_SYNC(sc, rxbuf[slot], BUS_DMASYNC_POSTREAD |
		    BUS_DMASYNC_POSTWRITE);
		len = __SHIFTOUT(hdr->status, IEC_RX_LENGTH);
		if ((hdr->status & IEC_RX_VALID) != 0 &&
		    (hdr->errors & (IEC_RX_BAD | IEC_RX_GOOD)) == IEC_RX_GOOD &&
		    len >= ETHER_MIN_LEN && len <= IEC_MAXFRAME) {
			m = m_devget((char *)data + IEC_RXSTART,
			    len - ETHER_CRC_LEN, 0, ifp);
		}
		if (m != NULL)
			if_percpuq_enqueue(ifp->if_percpuq, m);
		else
			if_statinc(ifp, if_ierrors);

		hdr->status = 0;
		IEC_SYNC(sc, rxbuf[slot], BUS_DMASYNC_PREREAD |
		    BUS_DMASYNC_PREWRITE);
		sc->sc_rxcons = (sc->sc_rxcons + 1) % IEC_NRXDESC;
	}
	producer = (sc->sc_rxcons + IEC_NRXBUF) % IEC_NRXDESC;
	iec_write(sc, IEC_ERPIR, IEC_ARM | (producer * sizeof(uint64_t)));
}

static int
iec_intr(void *arg)
{
	struct iec_softc *sc = arg;
	struct ifnet *ifp = &sc->sc_ec.ec_if;
	uint32_t status;

	status = iec_read(sc, IEC_EISR) & IEC_INTRS;
	if (status == 0)
		return 0;
	iec_write(sc, IEC_EISR, status);
	if ((ifp->if_flags & IFF_RUNNING) == 0)
		return 1;
	if (status & IEC_FATAL) {
		device_printf(sc->sc_dev, "DMA error %#x\n", status);
		if (iec_init(ifp) == 0)
			if_schedule_deferred_start(ifp);
		return 1;
	}
	if (status & IEC_RXERR)
		if_statinc(ifp, if_ierrors);
	if (status & IEC_TX_ERRORS)
		if_statinc(ifp, if_oerrors);
	if (status & (IEC_RX_TIMER | IEC_RXERR))
		iec_rx(sc);
	if (status & (IEC_TX_DONE | IEC_TX_ERRORS)) {
		unsigned int next = iec_read(sc, IEC_ETCIR) /
		    sizeof(struct iec_txdesc);

		iec_reclaim(sc, next % IEC_NTXDESC, true);
		if_schedule_deferred_start(ifp);
	}
	return 1;
}
