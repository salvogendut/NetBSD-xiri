/* IP30 HQ4 host DMA, shared with the single-user diagnostic. */
#include <sys/param.h>
#include <sys/bus.h>
#include <sys/systm.h>
#include <sgimips/gio/impactreg.h>
#include "hq4_pio.h"
#include "hq4_dma.h"

#define HQ4_MAPPING	0x130400

static void
hq4_host(bus_space_tag_t st, bus_space_handle_t h, unsigned cmd, uint32_t v)
{
	bus_space_write_8(st, h, IMPACTSR_CFIFO,
	    (uint64_t)((cmd << 8) | 4) << 32 | v);
}

/* Only the CPU writes this mapping port. The table must stay wired. */
bool
hq4_dma_pool(bus_space_tag_t st, bus_addr_t base, bus_addr_t table,
    unsigned pages, unsigned list_pages)
{
	bus_space_handle_t h;

	if (bus_space_map(st, base + HQ4_MAPPING, 8, 0, &h) != 0)
		return false;
	/* Pool 0: a 64-bit list address, 32-bit page count and HEART ID. */
	bus_space_write_4(st, h, 0, 0x00482008);
	bus_space_write_8(st, h, 0, table);
	bus_space_write_8(st, h, 0,
	    0x0048300400000000ULL | pages);
	bus_space_write_8(st, h, 0, 0x00484b0400080000ULL);

	/* The display-list port has its own table base and limit.
	 * Map the same wired pages but allow only this port to reach
	 * the compiled commands that follow the two image buffers. */
	if (list_pages) {
		bus_space_write_4(st, h, 0, 0x00482808);
		bus_space_write_8(st, h, 0, table);
		bus_space_write_8(st, h, 0, 0x0048340400000000ULL | list_pages);
	}
	bus_space_barrier(st, h, 0, 8, BUS_SPACE_BARRIER_WRITE);
	bus_space_unmap(st, h, 8);
	return true;
}

/*
 * The caller has drained the FIFO and synchronized the buffer for DMA.
 * The entire command stream fits below the HQ4 high-water mark. A FIFO
 * drain alone does not mean the host interface has finished with the data.
 */
static void
hq4_dma_begin(bus_space_tag_t st, bus_space_handle_t h,
    const struct hq4_transfer *r, bool read)
{
	const uint32_t extent = IMPACTSR_YXCOORDS(r->width, r->height);

	hq4_cmd(st, h, IMPACTSR_CMD_FILLMODE, (read ? 4U : 5U) << 22, false);
	if (read)
		hq4_cmd(st, h, IMPACTSR_CMD_XFRCONTROL, 8, false);
	hq4_host(st, h, IMPACT_HQ_FORMATTER, 0x600);
	hq4_host(st, h, IMPACT_HQ_REIF_SCANWIDTH, r->width * 4);
	hq4_host(st, h, IMPACT_HQ_REIF_DMACTRL, read ? 0x4 : 0xc);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRMODE, 0x80, false);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRSIZE, extent, false);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRCOUNTERS, extent, false);
	hq4_cmd(st, h, IMPACTSR_CMD_BLOCKXYSTARTI,
	    IMPACTSR_XYCOORDS(r->x, r->y), false);
	hq4_cmd(st, h, IMPACTSR_CMD_BLOCKXYENDI,
	    IMPACTSR_XYCOORDS(r->x + r->width - 1, r->y + r->height - 1), false);
	hq4_cmd(st, h, IMPACTSR_CMD_IR_ALIAS, 0x18, true);
	if (!read)
		hq4_cmd(st, h, IMPACTSR_CMD_XFRCONTROL, 1, false);
	hq4_host(st, h, IMPACT_HQ_DMA_PAGELIST, 0x80000000);
	hq4_host(st, h, IMPACT_HQ_DMA_STRIDE, r->stride);
	hq4_host(st, h, IMPACT_HQ_DMA_ROWOFF, 0);
	hq4_host(st, h, IMPACT_HQ_DMA_ROWSTART, r->start);
	hq4_host(st, h, IMPACT_HQ_DMA_LINES, r->height);
	hq4_host(st, h, IMPACT_HQ_DMA_LINEBYTES, r->width * 4);
	hq4_host(st, h, IMPACT_HQ_DMA_START, read ? 0xb9 : 0xb1);
	bus_space_barrier(st, h, IMPACTSR_CFIFO, 8, BUS_SPACE_BARRIER_WRITE);
}

bool
hq4_dma_finish(bus_space_tag_t st, bus_space_handle_t h, uint64_t *stalls)
{
	if (!hq4_wait(st, h, IMPACTSR_DMABUSY, IMPACT_HQ_BUSY_UPLOAD, stalls))
		return false;
	hq4_cmd(st, h, IMPACTSR_CMD_XFRCONTROL, 0, false);
	return true;
}

bool
hq4_dma_upload(bus_space_tag_t st, bus_space_handle_t h,
    const struct hq4_transfer *r, uint64_t *stalls)
{
	hq4_dma_begin(st, h, r, false);
	return hq4_dma_finish(st, h, stalls);
}

void
hq4_dma_download(bus_space_tag_t st, bus_space_handle_t h,
    const struct hq4_transfer *r)
{
	hq4_dma_begin(st, h, r, true);
}
