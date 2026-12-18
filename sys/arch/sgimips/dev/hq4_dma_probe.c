/*
 * Single-user IP30 diagnostic of the HQ4 slot 0 mapping port and
 * host-to-board transfer.  The desktop framebuffer is a separate driver.
 */
#include <sys/param.h>
#include <sys/bus.h>
#include <sys/systm.h>

#include <sgimips/gio/impactreg.h>
#include "hq4_pio.h"

#define	HQ4_MAPPING	0x130400
#define	HQ4_PAGE	4096
#define	PROBE_X		117
#define	PROBE_Y		203
#define	PROBE_W		413
#define	PROBE_H		239
#define	PROBE_STRIDE	448
#define	PROBE_START	(HQ4_PAGE - 12)
#define	PROBE_BYTES	(PROBE_START + PROBE_STRIDE * PROBE_H * 4)
#define	PROBE_PAGECOUNT	howmany(PROBE_BYTES, HQ4_PAGE)
#define	PAGE_WORDS	(HQ4_PAGE / sizeof(uint32_t))

/*
 * One page list followed by the source image. Keep the memory in this
 * diagnostic kernel even if the engine does not become idle. XIO uses
 * HEART physical addresses, not the PCI Bridge's translated addresses.
 */
static uint32_t upload[1 + PROBE_PAGECOUNT][PAGE_WORDS] __aligned(HQ4_PAGE);
CTASSERT(PROBE_PAGECOUNT * sizeof(uint32_t) <= HQ4_PAGE);
CTASSERT(PROBE_STRIDE >= PROBE_W);
CTASSERT(PROBE_X + PROBE_W <= HQ4_WIDTH && PROBE_Y + PROBE_H <= HQ4_HEIGHT);

bool ip30gfx_dma(bus_space_tag_t, bus_addr_t);

static void
hq4_host(bus_space_tag_t st, bus_space_handle_t h, unsigned cmd, uint32_t v)
{
	bus_space_write_8(st, h, IMPACTSR_CFIFO,
	    (uint64_t)((cmd << 8) | 4) << 32 | v);
}

static bool
hq4_upload(bus_space_tag_t st, bus_space_handle_t h, bus_addr_t table)
{
	const uint32_t extent = IMPACTSR_YXCOORDS(PROBE_W, PROBE_H);

	if (!hq4_fifo_empty(st, h))
		return false;
	hq4_setup(st, h);
	hq4_rectangle(st, h, 0, 0, HQ4_WIDTH, HQ4_HEIGHT, 0x21354b);
	if (!hq4_fifo_empty(st, h))
		return false;

	/* Pool 0: a 64-bit list address, 32-bit page count and HEART ID. */
	bus_space_write_4(st, h, HQ4_MAPPING, 0x00482008);
	bus_space_write_8(st, h, HQ4_MAPPING, table);
	bus_space_write_8(st, h, HQ4_MAPPING,
	    0x0048300400000000ULL | PROBE_PAGECOUNT);
	bus_space_write_8(st, h, HQ4_MAPPING, 0x00484b0400080000ULL);
	bus_space_barrier(st, h, HQ4_MAPPING, 8, BUS_SPACE_BARRIER_WRITE);

	hq4_cmd(st, h, IMPACTSR_CMD_FILLMODE, 5U << 22, false);
	hq4_host(st, h, IMPACT_HQ_FORMATTER, 0x600);
	hq4_host(st, h, IMPACT_HQ_REIF_SCANWIDTH, PROBE_W * 4);
	hq4_host(st, h, IMPACT_HQ_REIF_DMACTRL, 0xc);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRMODE, 0x80, false);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRSIZE, extent, false);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRCOUNTERS, extent, false);
	hq4_cmd(st, h, IMPACTSR_CMD_BLOCKXYSTARTI,
	    IMPACTSR_XYCOORDS(PROBE_X, PROBE_Y), false);
	hq4_cmd(st, h, IMPACTSR_CMD_BLOCKXYENDI,
	    IMPACTSR_XYCOORDS(PROBE_X + PROBE_W - 1, PROBE_Y + PROBE_H - 1),
	    false);
	hq4_cmd(st, h, IMPACTSR_CMD_IR_ALIAS, 0x18, true);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRCONTROL, 1, false);
	hq4_host(st, h, IMPACT_HQ_DMA_PAGELIST, 0x80000000);
	hq4_host(st, h, IMPACT_HQ_DMA_STRIDE, PROBE_STRIDE * 4);
	hq4_host(st, h, IMPACT_HQ_DMA_ROWOFF, 0);
	hq4_host(st, h, IMPACT_HQ_DMA_ROWSTART, PROBE_START);
	hq4_host(st, h, IMPACT_HQ_DMA_LINES, PROBE_H);
	hq4_host(st, h, IMPACT_HQ_DMA_LINEBYTES, PROBE_W * 4);
	hq4_host(st, h, IMPACT_HQ_DMA_START, 0xb1);
	bus_space_barrier(st, h, IMPACTSR_CFIFO, 8, BUS_SPACE_BARRIER_WRITE);
	for (unsigned i = 0; i < 10000; i++) {
		if ((bus_space_read_4(st, h, IMPACTSR_DMABUSY) &
		    IMPACT_HQ_BUSY_UPLOAD) == 0) {
			hq4_cmd(st, h, IMPACTSR_CMD_XFRCONTROL, 0, false);
			return hq4_fifo_empty(st, h);
		}
		delay(10);
	}
	return false;
}

bool
ip30gfx_dma(bus_space_tag_t st, bus_addr_t base)
{
	bus_dma_tag_t tag = &sgimips_default_bus_dma_tag;
	bus_dmamap_t map;
	bus_space_handle_t h;
	bus_addr_t addr;
	bool ok = false;
	static bool used;

	if (used)
		return false;
	used = true;
	if (bus_space_map(st, base, HQ4_MAPPING + 8, 0, &h) != 0)
		return false;
	if (bus_dmamap_create(tag, sizeof(upload), 1, sizeof(upload), 0,
	    BUS_DMA_NOWAIT, &map) != 0)
		goto unmap;
	if (bus_dmamap_load(tag, map, upload, sizeof(upload), NULL,
	    BUS_DMA_NOWAIT | BUS_DMA_WRITE) != 0)
		goto destroy;
	addr = map->dm_segs[0].ds_addr;
	if (map->dm_nsegs != 1 || (addr & (HQ4_PAGE - 1)) ||
	    addr > UINT32_MAX - sizeof(upload))
		goto unload;

	/*
	 * Map data pages in reverse order so a linear read cannot pass.
	 * The first row crosses a page after three pixels.  Leave distinct
	 * padding after each row to expose errors in the transfer pitch.
	 */
	memset(upload, 0xd5, sizeof(upload));
	for (unsigned i = 0; i < PROBE_PAGECOUNT; i++)
		upload[0][i] = addr / HQ4_PAGE + PROBE_PAGECOUNT - i;
	for (unsigned y = 0; y < PROBE_H; y++) {
		for (unsigned x = 0; x < PROBE_W; x++) {
			unsigned pos = PROBE_START / 4 + y * PROBE_STRIDE + x;
			unsigned page = PROBE_PAGECOUNT - pos / PAGE_WORDS;
			unsigned r = (17 + x + 3 * y) & 255;
			unsigned g = (43 + 5 * x + y) & 255;
			unsigned b = (155 ^ x ^ y) & 255;
			/* The 32-bit formatter consumes ABGR in memory. */
			upload[page][pos % PAGE_WORDS] =
			    r | (g << 8) | (b << 16);
		}
	}
	bus_dmamap_sync(tag, map, 0, sizeof(upload), BUS_DMASYNC_PREWRITE);
	ok = hq4_upload(st, h, addr);
	if (!ok) {
		/* Leave the single test buffer mapped in case DMA is pending. */
		goto unmap;
	}
	bus_dmamap_sync(tag, map, 0, sizeof(upload), BUS_DMASYNC_POSTWRITE);
unload:
	bus_dmamap_unload(tag, map);
destroy:
	bus_dmamap_destroy(tag, map);
unmap:
	bus_space_unmap(st, h, HQ4_MAPPING + 8);
	return ok;
}
