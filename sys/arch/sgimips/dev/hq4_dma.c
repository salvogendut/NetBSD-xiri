/* IP30 HQ4 host-to-board DMA, shared with the single-user diagnostic. */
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
    unsigned pages)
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
	bus_space_barrier(st, h, 0, 8, BUS_SPACE_BARRIER_WRITE);
	bus_space_unmap(st, h, 8);
	return true;
}

/*
 * The caller has drained the FIFO and synchronized the source for DMA.
 * The entire command stream fits below the HQ4 high-water mark. A FIFO
 * drain alone does not mean the host interface has finished with the data.
 */
bool
hq4_dma_upload(bus_space_tag_t st, bus_space_handle_t h,
    const struct hq4_transfer *r, uint64_t *stalls)
{
	const uint32_t extent = IMPACTSR_YXCOORDS(r->width, r->height);

	hq4_cmd(st, h, IMPACTSR_CMD_FILLMODE, 5U << 22, false);
	hq4_host(st, h, IMPACT_HQ_FORMATTER, 0x600);
	hq4_host(st, h, IMPACT_HQ_REIF_SCANWIDTH, r->width * 4);
	hq4_host(st, h, IMPACT_HQ_REIF_DMACTRL, 0xc);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRMODE, 0x80, false);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRSIZE, extent, false);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRCOUNTERS, extent, false);
	hq4_cmd(st, h, IMPACTSR_CMD_BLOCKXYSTARTI,
	    IMPACTSR_XYCOORDS(r->x, r->y), false);
	hq4_cmd(st, h, IMPACTSR_CMD_BLOCKXYENDI,
	    IMPACTSR_XYCOORDS(r->x + r->width - 1, r->y + r->height - 1), false);
	hq4_cmd(st, h, IMPACTSR_CMD_IR_ALIAS, 0x18, true);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRCONTROL, 1, false);
	hq4_host(st, h, IMPACT_HQ_DMA_PAGELIST, 0x80000000);
	hq4_host(st, h, IMPACT_HQ_DMA_STRIDE, r->stride);
	hq4_host(st, h, IMPACT_HQ_DMA_ROWOFF, 0);
	hq4_host(st, h, IMPACT_HQ_DMA_ROWSTART, r->start);
	hq4_host(st, h, IMPACT_HQ_DMA_LINES, r->height);
	hq4_host(st, h, IMPACT_HQ_DMA_LINEBYTES, r->width * 4);
	hq4_host(st, h, IMPACT_HQ_DMA_START, 0xb1);
	bus_space_barrier(st, h, IMPACTSR_CFIFO, 8, BUS_SPACE_BARRIER_WRITE);
	if (!hq4_wait(st, h, IMPACTSR_DMABUSY, IMPACT_HQ_BUSY_UPLOAD, stalls))
		return false;
	hq4_cmd(st, h, IMPACTSR_CMD_XFRCONTROL, 0, false);
	return true;
}
