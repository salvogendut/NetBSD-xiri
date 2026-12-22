/*
 * Single-user IP30 diagnostic of the HQ4 slot 0 mapping port and
 * host-to-board transfer.  The desktop framebuffer is a separate driver.
 */
#include <sys/param.h>
#include <sys/bus.h>
#include <sys/systm.h>

#include "hq4_pio.h"
#include "hq4_dma.h"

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

bool
ip30gfx_dma(bus_space_tag_t st, bus_addr_t base)
{
	const struct hq4_transfer rect = {
		.x = PROBE_X, .y = PROBE_Y, .width = PROBE_W, .height = PROBE_H,
		.stride = PROBE_STRIDE * 4, .start = PROBE_START,
	};
	bus_dma_tag_t tag = &sgimips_default_bus_dma_tag;
	bus_dmamap_t map;
	bus_space_handle_t h;
	bus_addr_t addr;
	bool ok = false;
	static bool used;

	if (used)
		return false;
	used = true;
	if (bus_space_map(st, base, HQ4_REG_SIZE, 0, &h) != 0)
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
	if (!hq4_fifo_empty(st, h))
		goto unload;
	hq4_setup(st, h);
	hq4_rectangle(st, h, 0, 0, HQ4_WIDTH, HQ4_HEIGHT, 0x21354b);
	if (!hq4_fifo_empty(st, h))
		goto unload;
	bus_dmamap_sync(tag, map, 0, sizeof(upload), BUS_DMASYNC_PREWRITE);
	if (hq4_dma_pool(st, base, addr, PROBE_PAGECOUNT, 0)) {
		ok = hq4_dma_upload(st, h, &rect, NULL) && hq4_fifo_empty(st, h);
		if (!ok) {
			/* Retain the single buffer if DMA may be pending. */
			goto unmap;
		}
	}
	bus_dmamap_sync(tag, map, 0, sizeof(upload), BUS_DMASYNC_POSTWRITE);
unload:
	bus_dmamap_unload(tag, map);
destroy:
	bus_dmamap_destroy(tag, map);
unmap:
	bus_space_unmap(st, h, HQ4_REG_SIZE);
	return ok;
}
