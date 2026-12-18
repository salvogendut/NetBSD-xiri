/* XIO IMPACT host-to-board transfers. */
#ifndef _IP30_HQ4_DMA_H_
#define _IP30_HQ4_DMA_H_

/* The hardware translation granule is independent of PAGE_SIZE. */
#define HQ4_PAGE	4096

struct hq4_transfer {
	unsigned x, y, width, height;
	unsigned stride, start;		/* bytes in the pool */
};

bool hq4_dma_pool(bus_space_tag_t, bus_addr_t, bus_addr_t, unsigned);
bool hq4_dma_upload(bus_space_tag_t, bus_space_handle_t,
    const struct hq4_transfer *, uint64_t *);

#endif
