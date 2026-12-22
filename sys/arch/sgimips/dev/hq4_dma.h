/* XIO IMPACT host transfers. */
#ifndef _IP30_HQ4_DMA_H_
#define _IP30_HQ4_DMA_H_

/* The hardware translation granule is independent of PAGE_SIZE. */
#define HQ4_PAGE	4096

struct hq4_transfer {
	unsigned x, y, width, height;
	unsigned stride, start;		/* bytes in the pool */
};

bool hq4_dma_pool(bus_space_tag_t, bus_addr_t, bus_addr_t, unsigned, unsigned);
bool hq4_dma_upload(bus_space_tag_t, bus_space_handle_t,
    const struct hq4_transfer *, uint64_t *);

/* A download returns after submission. Finish it before using the data. */
void hq4_dma_download(bus_space_tag_t, bus_space_handle_t,
    const struct hq4_transfer *);
bool hq4_dma_finish(bus_space_tag_t, bus_space_handle_t, uint64_t *);

#endif
