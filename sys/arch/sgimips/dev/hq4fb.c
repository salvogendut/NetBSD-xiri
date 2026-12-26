/*
 * Copyright (c) 2010, 2012 Miodrag Vallat.
 * Copyright (c) 2009, 2010 Joel Sing <jsing@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/* NetBSD genfb console on a PROM-initialized Octane IMPACT widget. */
#include "opt_impact.h"
#include "opt_ip30gfx.h"

#include <sys/param.h>
#include <sys/bitops.h>
#include <sys/bus.h>
#include <sys/condvar.h>
#include <sys/device.h>
#include <sys/evcnt.h>
#include <sys/kernel.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/kmem.h>
#include <sys/kthread.h>
#include <sys/lwp.h>
#include <sys/mutex.h>
#include <sys/systm.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm_page.h>
#include <dev/wsfb/genfbvar.h>

#include "hq4_pio.h"
#ifdef IP30_HQ4_RENDER
#ifndef IMPACT_DMA
#error IP30_HQ4_RENDER requires IMPACT_DMA
#endif
#include "hq4_gl.h"
#endif
#ifdef IMPACT_DMA
#include "hq4_dma.h"
#endif
#include <sgimips/gio/impactreg.h>

#ifdef IMPACT_FRAME
#include <sgimips/gio/newport_frame.h>
#endif

#define FB_BYTES (HQ4_WIDTH * HQ4_HEIGHT * sizeof(uint32_t))
#define SPAN 32
#define BAND 16
#define ROW_BYTES (HQ4_WIDTH * sizeof(uint32_t))
#define SPAN_BYTES (SPAN * sizeof(uint32_t))

CTASSERT(HQ4_WIDTH % SPAN == 0 && HQ4_WIDTH / SPAN <= 64);
CTASSERT(HQ4_HEIGHT % BAND == 0 && HQ4_HEIGHT / BAND == 64);

#ifdef IP30_HQ4_RENDER
CTASSERT(HQ4_GE_BAND == BAND);
struct hq4_tram {
	struct hq4_image images[HQ4_SCENE_TEXTURES];
};
#endif

struct hq4fb_softc {
	struct genfb_softc gen;
	bus_space_tag_t st;
	bus_space_handle_t h;
	uint32_t *pixels;
	uint32_t *previous;
#ifdef IMPACT_DMA
	bus_addr_t base;
	bus_dmamap_t map;
	uint32_t *upload;
#endif
	struct evcnt spans, fills, pio, dma, bytes, fifo_stalls, dma_stalls;
#ifdef IP30_HQ4_RENDER
	struct evcnt frames, triangles, blended, textured;
	struct evcnt builds, plays, listed, waits;
	kcondvar_t flip;
	unsigned submitted;
	bool inflight;
	uint32_t *commands;
	uint64_t compiled;
	unsigned ncompiled, nmapped;
	struct evcnt lit, retained, loads, reused;
	struct evcnt deferred, superseded, skipped, downloads, faults;
	struct wsdisplay_curpos cursor_pos, cursor_hot;
	struct evcnt cursor_moves;
	bool tram;
	struct hq4_tram *resident;
	uint64_t generation;
	uint64_t changed;
	/* Absolute screen bands where the displayed window is newer than
	 * both CPU copies. A pending band has no user PTEs. */
	uint64_t pending;
	unsigned last_x, last_y, last_w, last_h;
	struct hq4_extent occupied[2][HQ4_HEIGHT / BAND];
	bool known[2];
	struct genfb_colormap_callback cmap;
	bool gamma_set;
	bool graphics, render, ge_ready, front_b, track_writes;
#endif
	kmutex_t lock;
	bool stopped;
	bool initialized;
};

static int
hq4fb_match(device_t parent, cfdata_t cf, void *aux)
{
	/* The inventory parent offers only identified HQ4 widgets. */
	return 1;
}

static uint32_t
hq4_colour(uint32_t pixel)
{
	return ((pixel & 0xff) << 16) | (pixel & 0xff00) | ((pixel >> 16) & 0xff);
}

static bool
hq4fb_ready(struct hq4fb_softc *sc)
{
	return hq4_wait(sc->st, sc->h, IMPACTSR_FIFOSTATUS, IMPACTSR_FIFO_MASK,
	    &sc->fifo_stalls.ev_count);
}

static void
hq4fb_fill(struct hq4fb_softc *sc, unsigned x, unsigned y, unsigned w,
    unsigned height, uint32_t pixel)
{
	hq4_cmd(sc->st, sc->h, IMPACTSR_CMD_FILLMODE, 0, false);
	hq4_rectangle(sc->st, sc->h, x, y, w, height, pixel & 0xffffff);
	sc->fills.ev_count++;
}

/* A block of 32 pixels plus its setup fits below the 0x47 high-water mark. */
static void
hq4fb_span(struct hq4fb_softc *sc, unsigned x, unsigned y, const uint32_t *p)
{
	bus_space_tag_t st = sc->st;
	bus_space_handle_t h = sc->h;

	if (memcmp(p, p + 1, (SPAN - 1) * sizeof(*p)) == 0) {
		hq4fb_fill(sc, x, y, SPAN, 1, p[0]);
		return;
	}
	hq4_cmd(st, h, IMPACTSR_CMD_FILLMODE, 3U << 22, false);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRMODE, 0x80, false);
	hq4_cmd(st, h, IMPACTSR_CMD_XFRSIZE, IMPACTSR_YXCOORDS(SPAN, 1), false);
	hq4_cmd(st, h, IMPACTSR_CMD_BLOCKXYSTARTI, IMPACTSR_XYCOORDS(x, y), false);
	hq4_cmd(st, h, IMPACTSR_CMD_BLOCKXYENDI, IMPACTSR_XYCOORDS(x + SPAN - 1, y), false);
	hq4_cmd(st, h, IMPACTSR_CMD_IR_ALIAS, 0x18, true);
	for (unsigned i = 0; i < SPAN; i += 2) {
		hq4_cmd(st, h, IMPACTSR_CMD_CHAR_H, hq4_colour(p[i]), false);
		hq4_cmd(st, h, IMPACTSR_CMD_CHAR_L, hq4_colour(p[i + 1]), true);
	}
	sc->pio.ev_count++;
}

#ifdef IMPACT_DMA
#define BAND_BYTES (BAND * ROW_BYTES)
#ifdef IP30_HQ4_RENDER
#define POOL_BYTES (2 * BAND_BYTES)
#else
#define POOL_BYTES BAND_BYTES
#endif
CTASSERT(BAND_BYTES % HQ4_PAGE == 0);
CTASSERT(POOL_BYTES / HQ4_PAGE * sizeof(uint32_t) <= HQ4_PAGE);

/*
 * One private, permanently mapped DMA pool per board. XIO addresses HEART
 * memory directly. Do not use the PCI Bridge's translated DMA tag or
 * expose the pool and its page table through the wsdisplay mapping.
 */
static bool
hq4fb_pool(struct hq4fb_softc *sc, size_t capacity)
{
	const size_t bytes = HQ4_PAGE + capacity;
	bus_dma_tag_t tag = &sgimips_default_bus_dma_tag;
	bus_dma_segment_t seg;
	bus_dmamap_t map;
	bus_addr_t addr;
	void *va;
	uint32_t *table;
	int n;

	if (bus_dmamem_alloc(tag, bytes, MAX(PAGE_SIZE, HQ4_PAGE), 0,
	    &seg, 1, &n, BUS_DMA_NOWAIT))
		return false;
	if (bus_dmamem_map(tag, &seg, n, bytes, &va, BUS_DMA_NOWAIT))
		goto free;
	if (bus_dmamap_create(tag, bytes, 1, bytes, 0,
	    BUS_DMA_NOWAIT, &map))
		goto unmap;
	if (bus_dmamap_load(tag, map, va, bytes, NULL,
	    BUS_DMA_NOWAIT))
		goto destroy;
	addr = map->dm_segs[0].ds_addr;
	if (map->dm_nsegs != 1 || (addr & (HQ4_PAGE - 1)) ||
	    addr > UINT32_MAX - bytes)
		goto unload;

	table = va;
	for (unsigned i = 0; i < capacity / HQ4_PAGE; i++)
		table[i] = addr / HQ4_PAGE + 1 + i;
	bus_dmamap_sync(tag, map, 0, HQ4_PAGE, BUS_DMASYNC_PREWRITE);
	const unsigned pages = capacity > POOL_BYTES ? capacity / HQ4_PAGE : 0;
	if (!hq4_dma_pool(sc->st, sc->base, addr, POOL_BYTES / HQ4_PAGE, pages)) {
		bus_dmamap_sync(tag, map, 0, HQ4_PAGE, BUS_DMASYNC_POSTWRITE);
		goto unload;
	}
	sc->map = map;
	sc->upload = (uint32_t *)((uint8_t *)va + HQ4_PAGE);
#ifdef IP30_HQ4_RENDER
	if (pages)
		sc->commands = sc->upload + POOL_BYTES / 4;
#endif
	return true;

unload:
	bus_dmamap_unload(tag, map);
destroy:
	bus_dmamap_destroy(tag, map);
unmap:
	bus_dmamem_unmap(tag, va, bytes);
free:
	bus_dmamem_free(tag, &seg, n);
	return false;
}

static bool
hq4fb_dma_init(struct hq4fb_softc *sc)
{
#ifdef IP30_HQ4_RENDER
	/* A short supply of contiguous memory should only disable lists. */
	CTASSERT(HQ4_LIST_BYTES % HQ4_PAGE == 0);
	CTASSERT((POOL_BYTES + HQ4_LIST_BYTES) / HQ4_PAGE * 4 <= HQ4_PAGE);
	if (hq4fb_pool(sc, POOL_BYTES + HQ4_LIST_BYTES))
		return true;
#endif
	return hq4fb_pool(sc, POOL_BYTES);
}

static bool
hq4fb_upload(struct hq4fb_softc *sc, unsigned x, unsigned y, unsigned w,
    unsigned height)
{
	const struct hq4_transfer rect = {
		.x = x, .y = y, .width = w, .height = height,
		.stride = w * sizeof(uint32_t), .start = 0,
	};
	const size_t bytes = rect.stride * height;
	bus_dma_tag_t tag = &sgimips_default_bus_dma_tag;
	const unsigned off = y * HQ4_WIDTH + x;
	uint32_t *first = sc->previous + off;
	bool solid = true;

	/*
	 * The board lock protects previous. Use the same snapshot both
	 * for the device and for the next comparison, even if X or wscons
	 * writes the mapped pixels while the transfer is in progress.
	 */
	for (unsigned r = 0; r < height; r++) {
		uint32_t *row = first + r * HQ4_WIDTH;
		memcpy(row, sc->pixels + off + r * HQ4_WIDTH, rect.stride);
		if (solid)
			solid = r == 0 ?
			    memcmp(row, row + 1, rect.stride - sizeof(*row)) == 0 :
			    memcmp(row, first, rect.stride) == 0;
	}
	if (!hq4fb_ready(sc))
		return false;
	if (solid) {
		hq4fb_fill(sc, x, y, w, height, first[0]);
		return true;
	}

	/* genfb stores XRGB. The host formatter takes ABGR. */
	for (unsigned r = 0; r < height; r++) {
		const uint32_t *row = first + r * HQ4_WIDTH;
		for (unsigned i = 0; i < w; i++)
			sc->upload[r * w + i] = hq4_colour(row[i]);
	}
	bus_dmamap_sync(tag, sc->map, HQ4_PAGE, bytes, BUS_DMASYNC_PREWRITE);
	if (!hq4_dma_upload(sc->st, sc->h, &rect, &sc->dma_stalls.ev_count))
		return false;
	bus_dmamap_sync(tag, sc->map, HQ4_PAGE, bytes, BUS_DMASYNC_POSTWRITE);
	sc->dma.ev_count++;
	sc->bytes.ev_count += bytes;
	return true;
}
#endif

#ifdef IP30_HQ4_RENDER
static bool hq4fb_resolve(struct hq4fb_softc *, uint64_t);

/*
 * Keep the two 24-bit surfaces coherent outside the active 3D window.
 * A regular wsdisplay upload only touches the displayed page. Before
 * rendering into the other page, copy the changed bands from previous,
 * resolving any outstanding reads before changing the window bounds.
 */
static bool
hq4fb_restore(struct hq4fb_softc *sc, const struct hq4_frame *f, uint32_t page)
{
	bus_dma_tag_t tag = &sgimips_default_bus_dma_tag;
	struct hq4_transfer r = { .width = HQ4_WIDTH, .height = BAND,
	    .stride = ROW_BYTES };
	uint64_t dirty = sc->changed;

	if (sc->last_x != f->x || sc->last_y != f->y ||
	    sc->last_w != f->width || sc->last_h != f->height) {
		if (!hq4fb_resolve(sc, UINT64_MAX))
			return false;
		dirty = UINT64_MAX;
	}
	KASSERT((dirty & sc->pending) == 0);
	/* A 2D upload or a new window invalidates both page histories. */
	if (dirty)
		sc->known[0] = sc->known[1] = false;
	hq4_cmd(sc->st, sc->h, IMPACTSR_CMD_DRBPOINTERS, page, false);
	while (dirty) {
		unsigned band = ffs64(dirty) - 1;
		dirty &= dirty - 1;
		r.y = band * BAND;
		const uint32_t *p = sc->previous + r.y * HQ4_WIDTH;
		for (unsigned i = 0; i < BAND * HQ4_WIDTH; i++)
			sc->upload[i] = hq4_colour(p[i]);
		bus_dmamap_sync(tag, sc->map, HQ4_PAGE, BAND_BYTES,
		    BUS_DMASYNC_PREWRITE);
		if (!hq4fb_ready(sc) || !hq4_dma_upload(sc->st, sc->h, &r,
		    &sc->dma_stalls.ev_count))
			return false;
		bus_dmamap_sync(tag, sc->map, HQ4_PAGE, BAND_BYTES,
		    BUS_DMASYNC_POSTWRITE);
	}
	sc->changed = 0;
	sc->last_x = f->x;
	sc->last_y = f->y;
	sc->last_w = f->width;
	sc->last_h = f->height;
	return true;
}

static inline uint64_t
hq4fb_pair(uint64_t a)
{
	const uint64_t rb = 0x000000ff000000ffULL;

	return ((a & rb) << 16) | (a & (rb << 8)) | ((a >> 16) & rb);
}

/* Both the X server and the next 2D comparison need the same XRGB. */
static void
hq4fb_pixels(struct hq4fb_softc *sc, const struct hq4_transfer *r)
{
	const uint32_t *p = sc->upload + r->start / sizeof(*p);

	for (unsigned j = 0; j < r->height; j++) {
		unsigned off = (r->y + j) * HQ4_WIDTH + r->x;
		if (((off | r->width) & 1) == 0) {
			const uint64_t *src = (const uint64_t *)p;
			uint64_t *fb = (uint64_t *)(sc->pixels + off);
			uint64_t *saved = (uint64_t *)(sc->previous + off);
			unsigned i = 0;
			for (; i + 4 <= r->width / 2; i += 4) {
				fb[i] = saved[i] = hq4fb_pair(src[i]);
				fb[i+1] = saved[i+1] = hq4fb_pair(src[i+1]);
				fb[i+2] = saved[i+2] = hq4fb_pair(src[i+2]);
				fb[i+3] = saved[i+3] = hq4fb_pair(src[i+3]);
			}
			for (; i < r->width / 2; i++)
				fb[i] = saved[i] = hq4fb_pair(src[i]);
			p += r->width;
		} else {
			for (unsigned i = 0; i < r->width; i++) {
				uint32_t pixel = hq4_colour(*p++);
				sc->pixels[off + i] = pixel;
				sc->previous[off + i] = pixel;
			}
		}
	}
}

/*
 * Conservative horizontal bounds of projected triangles for each band.
 * Input coordinates have already been checked to be finite and in [-1,1].
 * The GE uses an identity transform and a window-sized viewport. Project
 * the magnitude in integer arithmetic and round it down. At most one
 * pixel of error is introduced. Include a second pixel at both ends for
 * rasterization rounding. Y runs from the bottom in the GE viewport.
 */
static inline unsigned
hq4fb_coord(uint32_t bits, unsigned size)
{
	const unsigned exp = (bits >> 23) & 255;
	const unsigned mant = (bits & 0x7fffff) | 0x800000;
	const unsigned d = exp < 117 ? 0 :
	    (unsigned)(((uint64_t)mant * size) >> (150 - exp));

	return (bits >> 31 ? size - d : size + d) / 2;
}

static void
hq4fb_extents(const struct hq4_frame *f, const struct hq4_vertex *v,
    struct hq4_extent *bands, bool black)
{
	const unsigned n = howmany(f->height, BAND);

	for (unsigned i = 0; i < n; i++) {
		bands[i].left = black ? f->width : 0;
		bands[i].right = black ? 0 : f->width;
	}
	/* Let the GE do all colour conversion on a non-black clear. */
	if (!black)
		return;
	for (unsigned i = 0; i < f->triangles; i++, v += 3) {
		unsigned x0 = f->width, x1 = 0, y0 = f->height, y1 = 0;
		for (unsigned k = 0; k < 3; k++) {
			unsigned x = hq4fb_coord(v[k].xyz[0], f->width);
			unsigned y = hq4fb_coord(v[k].xyz[1] ^ 0x80000000U,
			    f->height);
			x0 = MIN(x0, x);
			x1 = MAX(x1, x);
			y0 = MIN(y0, y);
			y1 = MAX(y1, y);
		}
		x0 = x0 > 2 ? rounddown2(x0 - 2, 8) : 0;
		x1 = MIN(f->width, roundup2(x1 + 3, 8));
		y0 = y0 > 2 ? (y0 - 2) / BAND : 0;
		y1 = MIN(f->height - 1, y1 + 2) / BAND;
		for (unsigned j = y0; j <= y1; j++) {
			bands[j].left = MIN(bands[j].left, x0);
			bands[j].right = MAX(bands[j].right, x1);
		}
	}
}

/* Keep both the X mapping and the front-page snapshot coherent, including
 * pixels occupied by a previous frame. Stay inside the window even when
 * a whole band was cleared by the GE. */
static void
hq4fb_black(struct hq4fb_softc *sc, unsigned x, unsigned y,
    unsigned width, unsigned height)
{
	if (!width)
		return;
	unsigned off = y * HQ4_WIDTH + x;
	for (unsigned i = 0; i < height; i++, off += HQ4_WIDTH) {
		memset(sc->pixels + off, 0, width * sizeof(uint32_t));
		memset(sc->previous + off, 0, width * sizeof(uint32_t));
	}
}

/*
 * The GE only writes its private video memory. Clear the guaranteed
 * black parts of the CPU mapping while it finishes the draw.
 */
static void
hq4fb_background(struct hq4fb_softc *sc, const struct hq4_frame *f,
    const struct hq4_extent *bands)
{
	for (unsigned row = 0; row < f->height; row += BAND) {
		const struct hq4_extent b = bands[row / BAND];
		const unsigned height = MIN(BAND, f->height - row);

		/* The empty band is represented by (width, 0). */
		hq4fb_black(sc, f->x, f->y + row, b.left, height);
		if (b.left < b.right)
			hq4fb_black(sc, f->x + b.right, f->y + row,
			    f->width - b.right, height);
	}
}

/* Start the next read before converting the last one. Only one transfer
 * can be outstanding. The two staging areas never share a cache line. */
static bool
hq4fb_download(struct hq4fb_softc *sc, struct hq4_transfer *last,
    unsigned x, unsigned y, unsigned width, unsigned height)
{
	bus_dma_tag_t tag = &sgimips_default_bus_dma_tag;
	struct hq4_transfer r = {
		.x = x, .y = y, .width = width, .height = height,
		.stride = width * sizeof(uint32_t),
		.start = last->height ? last->start ^ BAND_BYTES : 0,
	};
	const unsigned size = r.height * r.stride;

	KASSERT(size <= BAND_BYTES);
	if (!hq4fb_ready(sc))
		return false;
	bus_dmamap_sync(tag, sc->map, HQ4_PAGE + r.start, size,
	    BUS_DMASYNC_PREREAD);
	hq4_dma_download(sc->st, sc->h, &r);
	if (last->height)
		hq4fb_pixels(sc, last);
	if (!hq4_dma_finish(sc->st, sc->h, &sc->dma_stalls.ev_count))
		return false;
	bus_dmamap_sync(tag, sc->map, HQ4_PAGE + r.start, size,
	    BUS_DMASYNC_POSTREAD);
	*last = r;
	sc->downloads.ev_count++;
	return true;
}

static bool
hq4fb_readback(struct hq4fb_softc *sc, const struct hq4_frame *f,
    const struct hq4_extent *bands)
{
	struct hq4_transfer last = { 0 };

	for (unsigned row = 0; row < f->height; row += BAND) {
		struct hq4_extent b = bands[row / BAND];
		if (b.left < b.right && !hq4fb_download(sc, &last,
		    f->x + b.left, f->y + row, b.right - b.left,
		    MIN(BAND, f->height - row)))
			return false;
	}
	if (last.height)
		hq4fb_pixels(sc, &last);
	return true;
}

/* Return the board to the desktop's top-down pixel and register state. */
static bool
hq4fb_end_draw(struct hq4fb_softc *sc, uint32_t page)
{
	if (!hq4_ge_idle(sc->st, sc->h))
		return false;
	hq4_raster_setup(sc->st, sc->h);
	hq4_cmd(sc->st, sc->h, IMPACTSR_CMD_DRBPOINTERS, page, false);
	return true;
}

/* Switch the display pointer only after the last DMA has finished. */
static bool
hq4fb_flip(struct hq4fb_softc *sc, uint32_t page)
{
	bus_space_tag_t st = sc->st;
	bus_space_handle_t h = sc->h;

	if (!hq4_ge_idle(st, h))
		return false;
	bus_space_write_1(st, h, IMPACTSR_XMAP_BASE + IMPACTSR_XMAP_INDEX, 0);
	bus_space_write_4(st, h, IMPACTSR_XMAP_BASE + IMPACTSR_XMAP_DIB,
	    0x1c0c8000 | page);
	sc->front_b = !sc->front_b;
	sc->frames.ev_count++;
	return true;
}

/* One asynchronous draw can be outstanding, on the back page.
 * Before reusing a list or reading the display, complete the page flip
 * under the same lock as submission. The console worker can let the
 * X server keep running while the engines are still busy. */
static bool
hq4fb_finish(struct hq4fb_softc *sc, bool wait)
{
	bus_space_tag_t st = sc->st;
	bus_space_handle_t h = sc->h;
	const uint32_t page = sc->front_b ? HQ4_GE_FRONT : HQ4_GE_BACK;

	KASSERT(mutex_owned(&sc->lock));
	if (!sc->inflight)
		return true;
	if (sc->stopped)
		return false;
	if (!wait && (unsigned)(getticks() - sc->submitted) < hz &&
	    (bus_space_read_4(st, h, IMPACTSR_DMABUSY) & IMPACT_HQ_BUSY_UPLOAD))
		return true;
	if (!hq4fb_end_draw(sc, page) || !hq4fb_flip(sc, page))
		goto fail;
	sc->inflight = false;
	sc->deferred.ev_count++;
	if (wait)
		sc->waits.ev_count++;
	return true;
fail:
	sc->stopped = true;
	aprint_error_dev(sc->gen.sc_dev, "HQ4 page flip timeout\n");
	return false;
}

/*
 * The board is left in top-down 2D mode pointing at the front page.
 * Band boundaries are page aligned, window boundaries need not be.
 * Never touch the CPU's neighbouring pixels, even on a write fault.
 */
static bool
hq4fb_resolve(struct hq4fb_softc *sc, uint64_t mask)
{
	struct hq4_transfer last = { 0 };
	uint64_t todo = sc->pending & mask;

	KASSERT(mutex_owned(&sc->lock));
	if (!hq4fb_finish(sc, true))
		return false;
	if (!todo)
		return true;
	if (sc->stopped)
		return false;
	while (todo) {
		const unsigned y = (ffs64(todo) - 1) * BAND;
		const unsigned top = MAX(y, sc->last_y);
		const unsigned end = MIN(y + BAND, sc->last_y + sc->last_h);
		KASSERT(top < end);
		if (!hq4fb_download(sc, &last, sc->last_x, top,
		    sc->last_w, end - top))
			goto timeout;
		todo &= todo - 1;
	}
	hq4fb_pixels(sc, &last);
	if (!hq4_ge_idle(sc->st, sc->h))
		goto timeout;
	sc->pending &= ~mask;
	return true;

timeout:
	sc->stopped = true;
	aprint_error_dev(sc->gen.sc_dev, "HQ4 readback timeout\n");
	return false;
}

/*
 * The wired genfb allocation uses pmap_kenter_pa. Removing managed
 * user mappings leaves that kernel mapping in place. The next access
 * goes through udv_fault and hq4fb_mmap before a PTE can be installed.
 * Restrict this to the non-preemptible uniprocessor IP30 kernel, where
 * another draw cannot intervene between d_mmap and pmap_enter.
 */
static bool
hq4fb_defer(struct hq4fb_softc *sc, const struct hq4_frame *f)
{
#if defined(MULTIPROCESSOR) || defined(__HAVE_PREEMPTION)
	return false;
#else
	const uint64_t mask = __BITS((f->y + f->height - 1) / BAND, f->y / BAND);
	uint64_t todo = mask & ~sc->pending;

	KASSERT(mutex_owned(&sc->lock));
	if (BAND_BYTES % PAGE_SIZE)
		return false;
	while (todo) {
		const unsigned off = (ffs64(todo) - 1) * BAND_BYTES;
		for (unsigned i = 0; i < BAND_BYTES; i += PAGE_SIZE) {
			paddr_t pa;
			if (!pmap_extract(pmap_kernel(),
			    (vaddr_t)sc->pixels + off + i, &pa))
				return false;
			struct vm_page *pg = PHYS_TO_VM_PAGE(pa);
			if (!pg)
				return false;
			pmap_page_protect(pg, VM_PROT_NONE);
		}
		todo &= todo - 1;
	}
	sc->superseded.ev_count += popcount64(sc->pending);
	sc->pending = mask;
	return true;
#endif
}

static int
hq4fb_present(struct hq4fb_softc *sc, const struct hq4_frame *f,
    const struct hq4_vertex *v, const struct hq4_material *m,
    const struct hq4_image *images, unsigned count,
    const struct hq4_lighting *lights, bool defer,
    const struct hq4_lists *lists)
{
	const uint32_t page = sc->front_b ? HQ4_GE_FRONT : HQ4_GE_BACK;
	bus_space_tag_t st = sc->st;
	bus_space_handle_t h = sc->h;

	KASSERT(mutex_owned(&sc->lock));
	if (!sc->graphics)
		return EBUSY;
	if (!sc->render || sc->stopped)
		return ENODEV;
	if (!sc->ge_ready) {
		if (!hq4_ge_init(st, h, sc->base)) {
			sc->render = false;
			return ENODEV;
		}
		sc->ge_ready = true;
	}
	if (!hq4fb_ready(sc) || !hq4fb_restore(sc, f, page))
		goto timeout;

	/*
	 * Keep coverage per physical page. A black frame on this same
	 * page left every pixel outside its bands black. Clear both the
	 * previous footprint (erase old pixels) and the incoming one
	 * (initialise colour and depth before blending or depth tests).
	 * The full-window path seeds each page after a move or 2D write.
	 */
	const unsigned target = sc->front_b;
	const unsigned n = howmany(f->height, BAND);
	/* Projected Y is only a strip hint. Never use it to predict the
	 * pixels covered by a matrix on the board. */
	const bool black = !lights &&
	    (f->clear[0] | f->clear[1] | f->clear[2]) == 0;
	const bool partial = black && sc->known[target];
	struct hq4_extent bands[HQ4_HEIGHT / BAND];
	struct hq4_extent *last = sc->occupied[target];
	hq4fb_extents(f, v, bands, black);
	if (partial) {
		for (unsigned i = 0; i < n; i++) {
			last[i].left = MIN(last[i].left, bands[i].left);
			last[i].right = MAX(last[i].right, bands[i].right);
		}
	}
	if (!hq4_ge_draw(st, h, page, f, v, m, images, count, lights,
	    partial ? last : NULL, lists))
		goto timeout;

	/* Only lists can reuse commands in the DMA pool. Revoke CPU
	 * access before handing this page to the worker. Other ABIs
	 * keep their existing synchronous presentation behaviour. */
	if (defer && lists && hq4fb_defer(sc, f)) {
		bus_space_barrier(st, h, IMPACTSR_CFIFO, 8, BUS_SPACE_BARRIER_WRITE);
		sc->known[target] = false;
		sc->triangles.ev_count += f->triangles;
		sc->inflight = true;
		sc->submitted = getticks();
		cv_signal(&sc->flip);
		return 0;
	}
	if (black && !defer)
		hq4fb_background(sc, f, bands);
	if (!hq4fb_end_draw(sc, page))
		goto timeout;
	if (defer && !lists && hq4fb_defer(sc, f)) {
		sc->deferred.ev_count++;
	} else {
		if (black && defer)
			hq4fb_background(sc, f, bands);
		if (!hq4fb_readback(sc, f, bands))
			goto timeout;
		sc->pending = 0;
	}
	if (!hq4fb_flip(sc, page))
		goto timeout;
	sc->known[target] = black;
	if (black)
		memcpy(last, bands, n * sizeof(*bands));
	sc->triangles.ev_count += f->triangles;
	return 0;

timeout:
	/* A timed-out DMA may still own the bounce buffer. */
	if (!sc->stopped) {
		sc->stopped = true;
		aprint_error_dev(sc->gen.sc_dev, "HQ4 presentation timeout\n");
	}
	return EIO;
}

static void
hq4fb_free_images(struct hq4_tram *list)
{
	if (!list)
		return;
	for (unsigned i = 0; i < HQ4_SCENE_TEXTURES; i++) {
		const struct hq4_image *img = &list->images[i];
		const struct hq4_texture *t = &img->texture;
		if (img->pixels)
			kmem_free(img->pixels, t->width * t->height * 4);
	}
	kmem_free(list, sizeof(*list));
}

/* A handle refers to a complete, immutable set of TRAM images. Check
 * every slot under the board lock. A stale handle takes the ordinary
 * upload path, including capacity checks and the content comparison. */
static bool
hq4fb_retained(struct hq4fb_softc *sc, const struct hq4_lit_scene *p)
{
	KASSERT(mutex_owned(&sc->lock));
	if (!sc->resident || sc->generation != p->generation)
		return false;
	for (unsigned i = 0; i < HQ4_SCENE_TEXTURES; i++) {
		const struct hq4_image *img = &sc->resident->images[i];
		const struct hq4_texture *t = &p->scene.textures[i];
		if (t->width != img->texture.width ||
		    t->height != img->texture.height ||
		    t->filter != img->texture.filter ||
		    !!t->texels != !!img->pixels)
			return false;
	}
	return true;
}

static void
hq4fb_sync_lists(struct hq4fb_softc *sc, int operations)
{
	bus_dma_tag_t tag = &sgimips_default_bus_dma_tag;
	const size_t offset = HQ4_PAGE + POOL_BYTES;

	if (sc->ncompiled)
		bus_dmamap_sync(tag, sc->map, offset,
		    sc->ncompiled * HQ4_LIST_WORDS * 4, operations);
	if (sc->nmapped)
		bus_dmamap_sync(tag, sc->map, offset + HQ4_MAPPED_BASE * 4,
		    sc->nmapped * HQ4_MAPPED_WORDS * 4, operations);
}

/* Upload and display lists occupy separate DMA ranges. Drain the previous
 * frame before writes. Do not reuse storage after a board timeout. */
static int
hq4fb_lists(struct hq4fb_softc *sc, const struct hq4_list_scene *p,
    const struct hq4_object_vertex *objects, const struct hq4_mapped_vertex *t)
{
	KASSERT(mutex_owned(&sc->lock));
	if (!sc->graphics)
		return EBUSY;
	if (!sc->render || sc->stopped || !sc->commands)
		return ENODEV;
	if (p->compiled)
		return p->compiled == sc->compiled && p->triangles == sc->ncompiled &&
		    p->textured == sc->nmapped ? 0 : ESTALE;
	hq4fb_sync_lists(sc, BUS_DMASYNC_POSTWRITE);
	hq4_compile(sc->commands, objects, 3 * p->triangles, t, 3 * p->textured);
	sc->ncompiled = p->triangles;
	sc->nmapped = p->textured;
	/* Zero requests compilation. The provider reserves UINT64_MAX
	 * for a kernel without display-list support. */
	if (++sc->compiled == UINT64_MAX)
		sc->compiled = 1;
	hq4fb_sync_lists(sc, BUS_DMASYNC_PREWRITE);
	return 0;
}

static int
hq4fb_draw(struct hq4fb_softc *sc, const struct hq4_frame *f,
    unsigned abi, uint64_t materials, const struct hq4_texture *textures,
    struct hq4_lit_scene *extra, int flags, struct lwp *l)
{
	struct hq4_frame frame = *f;
	const bool defer = (frame.version & HQ4_FRAME_DEFER) != 0;
	struct hq4_vertex *v = NULL;
	struct hq4_strip_scene *strips = abi == HQ4_STRIP_VERSION ?
	    (struct hq4_strip_scene *)extra : NULL;
	struct hq4_list_scene *program = strips ? &strips->lists :
	    abi == HQ4_LIST_VERSION ? (struct hq4_list_scene *)extra : NULL;
	struct hq4_list_run *runs = NULL;
	struct hq4_object_vertex *objects = NULL;
	struct hq4_mapped_vertex *mapped = NULL;
	struct hq4_lists lists;
	size_t rsize = 0, osize = 0, tsize = 0;
	unsigned listed = 0, used = 0;
	struct hq4_material *m = NULL;
	struct hq4_tram *next = NULL;
	struct hq4_image *images = NULL;
	const unsigned count = !textures ? 0 :
	    abi >= HQ4_SCENE_VERSION ? HQ4_SCENE_TEXTURES : HQ4_MAX_TEXTURES;
	size_t size, msize = 0;
	unsigned total = 0;
	unsigned blended = 0, textured = 0, lit = 0;
	struct hq4_lighting *lights = NULL;
	const unsigned nlights = extra ? extra->count : 0;
	size_t lsize = 0;
	bool retained = false;
	int error;

	/*
	 * Like Newport decoration, this is a privileged display operation.
	 * The server can only submit bounded drawing data. Registers, DMA
	 * addresses and the page layout belong exclusively to the driver.
	 */
	if (!(flags & FWRITE))
		return EBADF;
	error = kauth_authorize_generic(l->l_cred, KAUTH_GENERIC_ISSUSER, NULL);
	if (error)
		return error;
	if (extra && (!nlights || nlights > HQ4_MAX_LIGHTING ||
	    extra->reserved))
		return EINVAL;
	frame.version &= ~HQ4_FRAME_DEFER;
	f = &frame;
	if (!hq4_frame_valid(f, abi))
		return EINVAL;
	for (unsigned i = 0; i < count; i++) {
		const struct hq4_texture *t = &textures[i];
		if (!hq4_texture_valid(t, abi))
			return EINVAL;
		if (t->texels && !sc->tram)
			return EOPNOTSUPP;
		total += t->width * t->height;
		if (total > HQ4_SCENE_TEXELS)
			return E2BIG;
	}
	size = 3 * f->triangles * sizeof(*v);
	if (program) {
		if (!program->nruns || program->nruns > HQ4_LIST_RUNS ||
		    program->triangles > HQ4_LIST_TRIANGLES ||
		    program->textured > HQ4_LIST_TEXTRIANGLES)
			return EINVAL;
		rsize = program->nruns * sizeof(*runs);
		runs = kmem_alloc(rsize, KM_SLEEP);
		error = copyin((const void *)(uintptr_t)program->runs, runs, rsize);
		lists.alpha = strips ? strips->alpha : NULL;
		if (!error) {
			struct hq4_run_stats stats;
			if (!hq4_runs_valid(program, runs, lists.alpha, &stats))
				error = EINVAL;
			else {
				listed = stats.triangles;
				textured = stats.textured;
				blended = stats.blended;
				used = stats.images;
			}
		}
		lists.runs = runs;
		lists.nruns = program->nruns;
		lists.offset = POOL_BYTES;
		if (!error && !program->compiled) {
			osize = 3 * program->triangles * sizeof(*objects);
			tsize = 3 * program->textured * sizeof(*mapped);
			if (osize) {
				objects = kmem_alloc(osize, KM_SLEEP);
				error = copyin((const void *)(uintptr_t)program->objects,
				    objects, osize);
			}
			if (!error && tsize) {
				mapped = kmem_alloc(tsize, KM_SLEEP);
				error = copyin((const void *)(uintptr_t)program->mapped,
				    mapped, tsize);
			}
			if (!error && !hq4_objects_valid(objects, 3 * program->triangles,
			    mapped, 3 * program->textured))
				error = EINVAL;
		}
	}
	if (!error && size) {
		v = kmem_alloc(size, KM_SLEEP);
		error = copyin((const void *)(uintptr_t)f->vertices, v, size);
	}
	if (error == 0 && !extra && !hq4_vertices_valid(v, 3 * f->triangles))
		error = EINVAL;
	if (error == 0 && textures) {
		msize = f->triangles * sizeof(*m);
		if (msize) {
			m = kmem_alloc(msize, KM_SLEEP);
			error = copyin((const void *)(uintptr_t)materials, m, msize);
		}
		if (!error && !hq4_materials_valid(f, m, textures, count,
		    &blended, &textured, v, nlights, &lit, used))
			error = EINVAL;
		if (!error && extra && !lit && !listed)
			error = EINVAL;
		if (!error && extra) {
			lsize = nlights * sizeof(*lights);
			lights = kmem_alloc(lsize, KM_SLEEP);
			error = copyin((const void *)(uintptr_t)extra->lighting,
			    lights, lsize);
			if (!error && !hq4_lighting_valid(lights, nlights))
				error = EINVAL;
		}
		/* On a hit, keep the board locked through the draw. On a
		 * miss, release it before allocating or touching user memory.
		 * The normal path rechecks TRAM contents under this lock. */
		if (!error && textured && extra && extra->generation) {
			mutex_enter(&sc->lock);
			retained = hq4fb_retained(sc, extra);
			if (retained)
				images = sc->resident->images;
			else
				mutex_exit(&sc->lock);
		}
		if (!error && textured && !retained) {
			next = kmem_zalloc(sizeof(*next), KM_SLEEP);
			images = next->images;
		}
		for (unsigned i = 0; next && !error && i < count; i++) {
			const struct hq4_texture *t = &textures[i];
			if (!t->texels)
				continue;
			const size_t bytes = t->width * t->height * 4;
			images[i].texture = *t;
			images[i].texture.texels = 0;
			images[i].pixels = kmem_alloc(bytes, KM_SLEEP);
			error = copyin((const void *)(uintptr_t)t->texels,
			    images[i].pixels, bytes);
		}
	}
	if (error == 0) {
		if (!retained)
			mutex_enter(&sc->lock);
		if (!hq4fb_finish(sc, true))
			error = EIO;
		if (!error && next && !hq4_ge_layout(images, count,
		    sc->resident ? sc->resident->images : NULL))
			error = E2BIG;
		if (!error && program)
			error = hq4fb_lists(sc, program, objects, mapped);
		if (!error)
			error = hq4fb_present(sc, f, v, m, images,
			    images ? count : 0, lights, defer, program ? &lists : NULL);
		if (!error) {
			if (retained) {
				sc->retained.ev_count++;
			} else {
				struct hq4_tram *old = sc->resident;
				sc->resident = next;
				next = old;
				if (++sc->generation == 0)
					sc->generation++;
			}
			if (extra)
				extra->generation = images ? sc->generation : 0;
			sc->blended.ev_count += blended;
			sc->textured.ev_count += textured;
			sc->lit.ev_count += lit + listed;
			if (program) {
				if (program->compiled)
					sc->plays.ev_count++;
				else
					sc->builds.ev_count++;
				sc->listed.ev_count += listed;
				sc->triangles.ev_count += listed;
				program->compiled = sc->compiled;
			}
			for (unsigned i = 0; images && i < count; i++) {
				if (images[i].resident)
					sc->reused.ev_count++;
				else if (images[i].pixels) {
					sc->loads.ev_count++;
					images[i].resident = true;
				}
			}
		}
		mutex_exit(&sc->lock);
	}
	hq4fb_free_images(next);
	if (lights)
		kmem_free(lights, lsize);
	if (m)
		kmem_free(m, msize);
	if (v)
		kmem_free(v, size);
	if (objects)
		kmem_free(objects, osize);
	if (mapped)
		kmem_free(mapped, tsize);
	if (runs)
		kmem_free(runs, rsize);
	return error;
}

/*
 * The genfb allocation is wired. Clear the modify bits for all user
 * mappings before comparing the band, so a later store through any
 * alias will be noticed. A pending frame implies whole pages per band
 * on a non-preemptible uniprocessor (see hq4fb_defer). In graphics
 * mode our own stores through the kernel mapping update both copies.
 */
static bool
hq4fb_modified(struct hq4fb_softc *sc, unsigned y)
{
	const vaddr_t start = (vaddr_t)sc->pixels + y * ROW_BYTES;
	bool dirty = false;

	for (unsigned i = 0; i < BAND_BYTES; i += PAGE_SIZE) {
		if (pmap_clear_modify(uvm_pageratop(start + i)))
			dirty = true;
	}
	return dirty;
}
#endif

static bool
hq4fb_band(struct hq4fb_softc *sc, unsigned y)
{
	uint64_t dirty[BAND] = { 0 };
	unsigned count = 0;

	for (unsigned r = 0; r < BAND; r++) {
		unsigned off = (y + r) * HQ4_WIDTH;
		const uint32_t *p = sc->pixels + off, *prev = sc->previous + off;
		if (memcmp(p, prev, ROW_BYTES) == 0)
			continue;
		for (unsigned x = 0; x < HQ4_WIDTH; x += SPAN) {
			if (memcmp(p + x, prev + x, SPAN_BYTES) != 0) {
				dirty[r] |= __BIT(x / SPAN);
				count++;
			}
		}
	}
	if (count == 0)
		return true;
	sc->spans.ev_count += count;
#ifdef IP30_HQ4_RENDER
	/* A wide upload may bridge clean columns inside a GE window.
	 * Merge any board-owned pixels before taking the upload snapshot. */
	if (!hq4fb_resolve(sc, __BIT(y / BAND)))
		return false;
	sc->changed |= __BIT(y / BAND);
#endif
#ifdef IMPACT_DMA
	if (sc->upload != NULL && count >= 4) {
		unsigned top = 0, end = BAND;
		uint64_t columns = 0;
		while (!dirty[top])
			top++;
		while (!dirty[end - 1])
			end--;
		for (unsigned r = top; r < end; r++)
			columns |= dirty[r];
		unsigned left = ffs64(columns) - 1;
		unsigned wide = fls64(columns) - left;
		/* Avoid copying a wide clean gap between distant changes. */
		if (count * 2 >= wide * (end - top))
			return hq4fb_upload(sc, SPAN * left, y + top,
			    SPAN * wide, end - top);
	}
#endif
	for (unsigned r = 0; r < BAND; r++) {
		for (uint64_t bits = dirty[r]; bits; bits &= bits - 1) {
			unsigned x = (ffs64(bits) - 1) * SPAN;
			unsigned off = (y + r) * HQ4_WIDTH + x;
			if (!hq4fb_ready(sc))
				return false;
			memcpy(sc->previous + off, sc->pixels + off, SPAN_BYTES);
			hq4fb_span(sc, x, y + r, sc->previous + off);
		}
	}
	return true;
}

static void
hq4fb_update(void *arg)
{
	struct hq4fb_softc *sc = arg;
	const char *group = device_xname(sc->gen.sc_dev);

#define COUNT(field, name) \
	evcnt_attach_dynamic(&sc->field, EVCNT_TYPE_MISC, NULL, group, name)
	COUNT(spans, "changed spans");
	COUNT(pio, "PIO spans");
	COUNT(fills, "fills");
	COUNT(dma, "DMA uploads");
	COUNT(bytes, "DMA bytes");
	COUNT(fifo_stalls, "FIFO stalls");
	COUNT(dma_stalls, "DMA stalls");
#ifdef IP30_HQ4_RENDER
	COUNT(frames, "GE frames");
	COUNT(triangles, "GE triangles");
	COUNT(blended, "GE blended");
	COUNT(textured, "GE textured");
	COUNT(lit, "GE lit");
	COUNT(builds, "GE builds");
	COUNT(waits, "GE waits");
	COUNT(plays, "GE plays");
	COUNT(listed, "GE listed");
	COUNT(retained, "GE retained");
	COUNT(loads, "GE loads");
	COUNT(reused, "GE reused");
	COUNT(deferred, "GE deferred");
	COUNT(superseded, "GE superseded");
	COUNT(skipped, "GE skipped");
	COUNT(downloads, "GE downloads");
	COUNT(faults, "GE faults");
	COUNT(cursor_moves, "VC3 moves");
#endif
#undef COUNT
#ifdef IMPACT_DMA
	if (hq4fb_dma_init(sc))
		aprint_normal_dev(sc->gen.sc_dev, "HQ4 DMA uploads enabled\n");
	else
		aprint_normal_dev(sc->gen.sc_dev, "DMA unavailable, using PIO\n");
#endif
#ifdef IP30_HQ4_RENDER
	mutex_enter(&sc->lock);
	sc->render = sc->upload != NULL;
	mutex_exit(&sc->lock);
	const unsigned interval = MAX(1, hz / 10);
	unsigned last = getticks() - interval;
#endif
	for (;;) {
		mutex_enter(&sc->lock);
#ifdef IP30_HQ4_RENDER
		/* Poll for a newly submitted flip once per tick. The more
		 * expensive console scan retains its own 10 Hz cadence. */
		if (sc->inflight)
			(void)hq4fb_finish(sc, false);
		unsigned elapsed = getticks() - last;
		if (!sc->stopped && (sc->inflight || elapsed < interval)) {
			cv_timedwait(&sc->flip, &sc->lock,
			    sc->inflight ? 1 : interval - elapsed);
			mutex_exit(&sc->lock);
			continue;
		}
#endif
		for (unsigned y = 0; !sc->stopped && y < HQ4_HEIGHT; y += BAND) {
#ifdef IP30_HQ4_RENDER
			/* Compare every band at least once after console I/O. */
			if (sc->track_writes && sc->pending != 0 &&
			    !hq4fb_modified(sc, y)) {
				sc->skipped.ev_count++;
				continue;
			}
#endif
			if (!hq4fb_band(sc, y)) {
				/* Never reuse a possibly active DMA buffer. */
				aprint_error_dev(sc->gen.sc_dev,
				    "HQ4 upload timeout, display updates stopped\n");
				sc->stopped = true;
			}
		}
#ifdef IP30_HQ4_RENDER
		sc->track_writes = sc->graphics && sc->pending != 0;
#endif
		bool stopped = sc->stopped;
#ifdef IP30_HQ4_RENDER
		last = getticks();
		if (!stopped)
			cv_timedwait(&sc->flip, &sc->lock, interval);
#endif
		mutex_exit(&sc->lock);
		if (stopped)
			kthread_exit(ETIMEDOUT);
#ifndef IP30_HQ4_RENDER
		kpause("hq4fb", false, MAX(1, hz / 10), NULL);
#endif
	}
}

#ifdef IP30_HQ4_RENDER
/* HQ4 DCB device 6. The address register takes one byte. Three
 * writes to CRS 1 set one RGB entry, most significant byte first.
 * Keep the firmware's half-step offset in the low two bits. */
#define	HQ4_DAC_ADDR	0x071808
#define	HQ4_DAC_RGB	0x071890

static void
hq4fb_gamma(struct hq4fb_softc *sc, int idx, int r, int g, int b)
{
	KASSERT(mutex_owned(&sc->lock));
	bus_space_write_1(sc->st, sc->h, HQ4_DAC_ADDR, idx);
	bus_space_write_2(sc->st, sc->h, HQ4_DAC_RGB, (r << 8) | 2);
	bus_space_write_2(sc->st, sc->h, HQ4_DAC_RGB, (g << 8) | 2);
	bus_space_write_2(sc->st, sc->h, HQ4_DAC_RGB, (b << 8) | 2);
}

static void
hq4fb_setcolor(void *cookie, int idx, int r, int g, int b)
{
	struct hq4fb_softc *sc = cookie;

	mutex_enter(&sc->lock);
	if (sc->graphics && !sc->stopped) {
		hq4fb_gamma(sc, idx, r, g, b);
		sc->gamma_set = true;
	}
	mutex_exit(&sc->lock);
}

/* The IRIS VC3 display engine composites two 32x32 bit planes after
 * buffer selection. Leave the firmware's WID tables alone and put
 * the glyph in the last 128 words of the 32K-word VC3 SRAM. */
#define	HQ4_CURSOR_SIZE		32
#define	HQ4_CURSOR_ADDR		0x7f80
#define	HQ4_VC3_GLYPH		0x01
#define	HQ4_VC3_X		0x02
#define	HQ4_VC3_Y		0x03
#define	HQ4_VC3_ADDRESS		0x07
#define	HQ4_VC3_CURSOR		0x1d
#define	HQ4_CMAP_ADDR		0x070c10
#define	HQ4_CMAP_RGB		0x070d18

static void
hq4fb_vc3(struct hq4fb_softc *sc, unsigned reg, uint16_t val)
{
	KASSERT(mutex_owned(&sc->lock));
	bus_space_write_4(sc->st, sc->h,
	    IMPACTSR_VC3_BASE + IMPACTSR_VC3_INDEXDATA, reg << 24 | val << 8);
}

static int
hq4fb_cursor(struct hq4fb_softc *sc, const struct wsdisplay_cursor *c,
    int flag, struct lwp *l)
{
	const unsigned which = c->which;
	const struct wsdisplay_cmap *cm = &c->cmap;
	uint8_t red[2], green[2], blue[2];
	uint8_t image[128], mask[128];
	int error;

	if (!(flag & FWRITE))
		return EBADF;
	error = kauth_authorize_generic(l->l_cred, KAUTH_GENERIC_ISSUSER, NULL);
	if (error)
		return error;
	if (which & ~WSDISPLAY_CURSOR_DOALL)
		return EINVAL;
	if ((which & WSDISPLAY_CURSOR_DOHOT) &&
	    (c->hot.x >= HQ4_CURSOR_SIZE || c->hot.y >= HQ4_CURSOR_SIZE))
		return EINVAL;
	if ((which & WSDISPLAY_CURSOR_DOPOS) &&
	    (c->pos.x >= HQ4_WIDTH || c->pos.y >= HQ4_HEIGHT))
		return EINVAL;
	/* Copy and validate every component before touching the board. */
	if (which & WSDISPLAY_CURSOR_DOCMAP) {
		if (cm->index > 2 || cm->count > 2 - cm->index)
			return EINVAL;
		if (cm->count && (copyin(cm->red, red, cm->count) ||
		    copyin(cm->green, green, cm->count) ||
		    copyin(cm->blue, blue, cm->count)))
			return EFAULT;
	}
	if (which & WSDISPLAY_CURSOR_DOSHAPE) {
		if (c->size.x != HQ4_CURSOR_SIZE || c->size.y != HQ4_CURSOR_SIZE)
			return EINVAL;
		if (copyin(c->image, image, sizeof(image)) ||
		    copyin(c->mask, mask, sizeof(mask)))
			return EFAULT;
	}
	mutex_enter(&sc->lock);
	if (!sc->graphics || sc->stopped) {
		mutex_exit(&sc->lock);
		return EBUSY;
	}
	if (which & WSDISPLAY_CURSOR_DOSHAPE) {
		hq4fb_vc3(sc, HQ4_VC3_ADDRESS, HQ4_CURSOR_ADDR);
		/* wsfb supplies the left pixel in bit zero of each byte.
		 * VC3 wants bit 15 first. Index 0 is transparent, 1 is the
		 * background and 2 is the foreground. */
		for (unsigned p = 0; p < 2; p++) {
			for (unsigned i = 0; i < sizeof(image); i += 2) {
				unsigned word = 0;
				for (unsigned j = 0; j < 16; j++) {
					unsigned n = i + j / 8;
					unsigned b = p ? image[n] : ~image[n];
					word = word << 1 |
					    ((mask[n] & b) >> (j % 8) & 1);
				}
				bus_space_write_2(sc->st, sc->h,
				    IMPACTSR_VC3_BASE + IMPACTSR_VC3_RAM, word);
			}
		}
		hq4fb_vc3(sc, HQ4_VC3_GLYPH, HQ4_CURSOR_ADDR);
	}
	if ((which & WSDISPLAY_CURSOR_DOCMAP) && cm->count) {
		/* XMAP's cursor base is in units of four palette entries.
		 * Address both CMAPs together, low byte first. */
		bus_space_write_1(sc->st, sc->h,
		    IMPACTSR_XMAP_BASE + IMPACTSR_XMAP_INDEX, 0);
		uint32_t cfg = bus_space_read_4(sc->st, sc->h,
		    IMPACTSR_XMAP_BASE + IMPACTSR_XMAP_CONFIG);
		unsigned index = 4 * (cfg & 0x7ff) + 1 + cm->index;
		bus_space_write_2(sc->st, sc->h, HQ4_CMAP_ADDR, bswap16(index));
		for (unsigned i = 0; i < cm->count; i++)
			bus_space_write_4(sc->st, sc->h, HQ4_CMAP_RGB,
			    (uint32_t)red[i] << 24 | green[i] << 16 | blue[i] << 8);
	}
	if (which & WSDISPLAY_CURSOR_DOHOT)
		sc->cursor_hot = c->hot;
	if (which & WSDISPLAY_CURSOR_DOPOS)
		sc->cursor_pos = c->pos;
	if (which & (WSDISPLAY_CURSOR_DOHOT | WSDISPLAY_CURSOR_DOPOS)) {
		hq4fb_vc3(sc, HQ4_VC3_X, sc->cursor_pos.x + 31 - sc->cursor_hot.x);
		hq4fb_vc3(sc, HQ4_VC3_Y, sc->cursor_pos.y + 31 - sc->cursor_hot.y);
		sc->cursor_moves.ev_count++;
	}
	if (which & WSDISPLAY_CURSOR_DOCUR)
		hq4fb_vc3(sc, HQ4_VC3_CURSOR, c->enable ? 3 : 1);
	mutex_exit(&sc->lock);
	return 0;
}
#endif

static int
hq4fb_ioctl(void *v, void *vs, u_long cmd, void *data, int flag, struct lwp *l)
{
#ifdef IP30_HQ4_RENDER
	struct hq4fb_softc *sc = v;

	if (cmd == WSDISPLAYIO_SMODE) {
		struct hq4_tram *old;

		mutex_enter(&sc->lock);
		/* Hand a coherent mapping back to genfb before console I/O. */
		(void)hq4fb_resolve(sc, UINT64_MAX);
		if (!sc->stopped) {
			hq4fb_sync_lists(sc, BUS_DMASYNC_POSTWRITE);
			sc->ncompiled = sc->nmapped = 0;
		}
		old = sc->resident;
		sc->resident = NULL;
		sc->known[0] = sc->known[1] = false;
		sc->track_writes = false;
		sc->graphics = *(int *)data == WSDISPLAYIO_MODE_DUMBFB;
		if (!sc->graphics && !sc->stopped)
			hq4fb_vc3(sc, HQ4_VC3_CURSOR, 1);
		if (!sc->graphics && sc->gamma_set && !sc->stopped) {
			for (int i = 0; i < 256; i++)
				hq4fb_gamma(sc, i, i, i, i);
			sc->gamma_set = false;
		}
		mutex_exit(&sc->lock);
		hq4fb_free_images(old);
	}
	if (cmd == WSDISPLAYIO_GCURMAX) {
		struct wsdisplay_curpos *p = data;
		p->x = p->y = HQ4_CURSOR_SIZE;
		return 0;
	}
	if (cmd == WSDISPLAYIO_GCURPOS) {
		mutex_enter(&sc->lock);
		*(struct wsdisplay_curpos *)data = sc->cursor_pos;
		mutex_exit(&sc->lock);
		return 0;
	}
	if (cmd == WSDISPLAYIO_SCURPOS) {
		struct wsdisplay_cursor c = {
			.which = WSDISPLAY_CURSOR_DOPOS,
			.pos = *(struct wsdisplay_curpos *)data,
		};
		return hq4fb_cursor(sc, &c, flag, l);
	}
	if (cmd == WSDISPLAYIO_SCURSOR)
		return hq4fb_cursor(sc, data, flag, l);
	if (cmd == HQ4IO_CAPS) {
		mutex_enter(&sc->lock);
		uint32_t caps = 0;
		if (sc->commands && sc->render && !sc->stopped) {
			caps = HQ4_CAP_LISTS;
			if (sc->tram)
				caps |= HQ4_CAP_STRIPS;
		}
		*(uint32_t *)data = caps;
		mutex_exit(&sc->lock);
		return 0;
	}
	if (cmd == HQ4IO_PRESENT)
		return hq4fb_draw(sc, data, HQ4_FRAME_VERSION, 0, NULL, NULL,
		    flag, l);
	if (cmd == HQ4IO_MATERIALS) {
		const struct hq4_material_frame *p = data;
		return hq4fb_draw(sc, &p->frame, HQ4_MATERIAL_VERSION,
		    p->materials, p->textures, NULL, flag, l);
	}
	if (cmd == HQ4IO_STRIPS) {
		struct hq4_strip_scene *scene = data;
		struct hq4_lit_scene *p = &scene->lists.lit;
		return hq4fb_draw(sc, &p->scene.frame, HQ4_STRIP_VERSION,
		    p->scene.materials, p->scene.textures, p, flag, l);
	}
	if (cmd == HQ4IO_LISTS) {
		struct hq4_list_scene *p = data;
		return hq4fb_draw(sc, &p->lit.scene.frame, HQ4_LIST_VERSION,
		    p->lit.scene.materials, p->lit.scene.textures, &p->lit, flag, l);
	}
	if (cmd == HQ4IO_LIT) {
		struct hq4_lit_scene *p = data;
		return hq4fb_draw(sc, &p->scene.frame, HQ4_LIT_VERSION,
		    p->scene.materials, p->scene.textures, p, flag, l);
	}
	if (cmd == HQ4IO_SCENE) {
		const struct hq4_scene *p = data;
		return hq4fb_draw(sc, &p->frame, HQ4_SCENE_VERSION,
		    p->materials, p->textures, NULL, flag, l);
	}
#endif
	if (cmd == WSDISPLAYIO_GTYPE) {
		*(u_int *)data = WSDISPLAY_TYPE_GENFB;
		return 0;
	}
	return EPASSTHROUGH;
}

static paddr_t
hq4fb_mmap(void *v, void *vs, off_t off, int prot)
{
	struct hq4fb_softc *sc = v;
	paddr_t pa;

	if (off < 0 || off >= FB_BYTES || (off & PAGE_MASK) != 0 ||
	    (prot & VM_PROT_EXECUTE) != 0)
		return -1;
	if (!pmap_extract(pmap_kernel(), (vaddr_t)sc->pixels + off, &pa))
		return -1;
#ifdef IP30_HQ4_RENDER
	const uint64_t band = __BIT(off / BAND_BYTES);
	mutex_enter(&sc->lock);
	if (sc->pending & band) {
		if (!hq4fb_resolve(sc, band)) {
			mutex_exit(&sc->lock);
			return -1;
		}
		sc->faults.ev_count++;
	}
	mutex_exit(&sc->lock);
#endif
	return mips_btop(pa);
}

#ifdef IMPACT_FRAME
CTASSERT(NEWPORT_FRAME_WIDTH >= HQ4_WIDTH);
CTASSERT(NEWPORT_FRAME_HEIGHT == HQ4_HEIGHT);
CTASSERT(2 * NEWPORT_FRAME_TEXT_X + NEWPORT_FRAME_TEXT_WIDTH == HQ4_WIDTH);
CTASSERT(2 * NEWPORT_FRAME_TEXT_Y + NEWPORT_FRAME_TEXT_HEIGHT == HQ4_HEIGHT);

static uint32_t
hq4fb_frame_colour(unsigned index)
{
	const uint8_t *rgb = newport_frame_cmap[index];

	return ((uint32_t)rgb[0] << 16) | ((uint32_t)rgb[1] << 8) | rgb[2];
}

/* Draw into the ordinary genfb RAM that hq4fb_update uploads to scanout. */
static void
hq4fb_frame_rect(struct rasops_info *ri, unsigned x, unsigned y,
    unsigned width, unsigned height, uint32_t colour)
{
	uint8_t *line = ri->ri_origbits + y * ri->ri_stride;

	for (unsigned row = 0; row < height; row++, line += ri->ri_stride) {
		uint32_t *p = (uint32_t *)line + x;
		for (unsigned col = 0; col < width; col++)
			p[col] = colour;
	}
}

static void
hq4fb_eraserows(void *v, int row, int num, long attr)
{
	struct rasops_info *ri = v;
	const uint32_t bg = ri->ri_devcmap[((uint32_t)attr >> 16) & 0xff];

	if (row != 0 || num != ri->ri_rows) {
		ri->ri_real_ops.eraserows(v, row, num, attr);
		return;
	}
	for (size_t i = 0; i < __arraycount(newport_frame_rects); i++) {
		const struct newport_frame_rect *r = &newport_frame_rects[i];
		if (r->x < HQ4_WIDTH)
			hq4fb_frame_rect(ri, r->x, r->y,
			    MIN(r->width, HQ4_WIDTH - r->x), r->height,
			    hq4fb_frame_colour(r->colour));
	}
	if (bg != hq4fb_frame_colour(NEWPORT_FRAME_PANEL))
		hq4fb_frame_rect(ri, ri->ri_xorigin, ri->ri_yorigin,
		    ri->ri_emuwidth, ri->ri_emuheight, bg);
}

static void
hq4fb_putchar(void *v, int row, int col, u_int c, long attr)
{
	struct rasops_info *ri = v;

	/* Reserve colour zero for the panel, keeping black foregrounds black. */
	if ((((uint32_t)attr >> 24) & 0xff) == 0)
		attr |= 16UL << 24;
	ri->ri_real_ops.putchar(v, row, col, c, attr);
}

static void
hq4fb_init_screen(struct genfb_softc *gen, struct vcons_screen *scr)
{
	struct rasops_info *ri = &scr->scr_ri;
	const unsigned rows = NEWPORT_FRAME_TEXT_HEIGHT / ri->ri_font->fontheight;
	const unsigned cols = NEWPORT_FRAME_TEXT_WIDTH / ri->ri_font->fontwidth;

	if (FONT_IS_ALPHA(ri->ri_font) || rows < 10 || cols < 20)
		return;
	/* Reconfigure only the centered cell grid; wsfb maps the full display. */
	ri->ri_flg &= ~RI_CLEAR;
	ri->ri_flg |= RI_FULLCLEAR;
	rasops_reconfig(ri, rows, cols);
	ri->ri_devcmap[0] = hq4fb_frame_colour(NEWPORT_FRAME_PANEL);
	ri->ri_devcmap[16] = 0;
	ri->ri_real_ops = ri->ri_ops;
	ri->ri_ops.eraserows = hq4fb_eraserows;
	ri->ri_ops.putchar = hq4fb_putchar;
	scr->scr_flags &= ~VCONS_DONT_READ;
}
#endif

static int
hq4fb_finalize(device_t self)
{
	struct hq4fb_softc *sc = device_private(self);
	prop_dictionary_t props = device_properties(self);
	struct genfb_ops ops = {
		.genfb_ioctl = hq4fb_ioctl,
		.genfb_mmap = hq4fb_mmap,
#ifdef IMPACT_FRAME
		.genfb_init_screen = hq4fb_init_screen,
#endif
	};
	int error;

	if (sc->initialized)
		return 0;
	sc->initialized = true;
	hq4_setup(sc->st, sc->h);
	hq4_rectangle(sc->st, sc->h, 0, 0, HQ4_WIDTH, HQ4_HEIGHT, 0);
	sc->pixels = (void *)uvm_km_alloc(kernel_map, FB_BYTES, 0,
	    UVM_KMF_WIRED | UVM_KMF_ZERO);
	if (sc->pixels == NULL) {
		aprint_error_dev(self, "cannot allocate framebuffer\n");
		goto unmap;
	}
	sc->previous = kmem_zalloc(FB_BYTES, KM_SLEEP);
	prop_dictionary_set_uint32(props, "width", HQ4_WIDTH);
	prop_dictionary_set_uint32(props, "height", HQ4_HEIGHT);
	prop_dictionary_set_uint32(props, "depth", 32);
	prop_dictionary_set_uint32(props, "linebytes", HQ4_WIDTH * 4);
	prop_dictionary_set_uint64(props, "address", 0);
	prop_dictionary_set_uint64(props, "virtual_address", (uintptr_t)sc->pixels);
	prop_dictionary_set_bool(props, "enable_shadowfb", false);
	prop_dictionary_set_bool(props, "is_console", device_unit(self) == 0);
	mutex_init(&sc->lock, MUTEX_DEFAULT, IPL_NONE);
#ifdef IP30_HQ4_RENDER
	cv_init(&sc->flip, "hq4flip");
#endif
#ifdef IP30_HQ4_RENDER
	sc->cmap.gcc_cookie = sc;
	sc->cmap.gcc_set_mapreg = hq4fb_setcolor;
	prop_dictionary_set_uint64(props, "cmap_callback", (uintptr_t)&sc->cmap);
#endif
	genfb_init(&sc->gen);
	if (sc->gen.sc_private == NULL || genfb_attach(&sc->gen, &ops) != 0) {
		aprint_error_dev(self, "cannot initialize genfb\n");
#ifdef IP30_HQ4_RENDER
		cv_destroy(&sc->flip);
#endif
		mutex_destroy(&sc->lock);
	kmem_free(sc->previous, FB_BYTES);
		uvm_km_free(kernel_map, (vaddr_t)sc->pixels, FB_BYTES, UVM_KMF_WIRED);
		goto unmap;
	}
	error = kthread_create(PRI_NONE, KTHREAD_MPSAFE, NULL, hq4fb_update,
	    sc, NULL, "hq4fb");
	if (error)
		aprint_error_dev(self, "cannot start display updates: %d\n", error);
	return 0;
unmap:
	bus_space_unmap(sc->st, sc->h, HQ4_REG_SIZE);
	return 0;
}

static void
hq4fb_attach(device_t parent, device_t self, void *aux)
{
	struct hq4fb_softc *sc = device_private(self);
	const struct hq4_attach_args *ha = aux;

	sc->gen.sc_dev = self;
	sc->st = ha->st;
#ifdef IMPACT_DMA
	sc->base = ha->base;
#endif
	aprint_normal(": IMPACT HQ4, %ux%u RGB shadow framebuffer\n",
	    HQ4_WIDTH, HQ4_HEIGHT);
	if (bus_space_map(sc->st, ha->base, HQ4_REG_SIZE, 0, &sc->h) != 0) {
		aprint_error_dev(self, "cannot map HQ4\n");
		return;
	}
	if (!hq4_fifo_empty(sc->st, sc->h)) {
		aprint_error_dev(self, "FIFO not ready\n");
		bus_space_unmap(sc->st, sc->h, HQ4_REG_SIZE);
		return;
	}
#ifdef IP30_HQ4_RENDER
	/* The single-GE SI with texture option has four TRAMs on RE A.
	 * Decline other identities, including the SI without a mezzanine. */
	sc->tram = (bus_space_read_4(sc->st, sc->h, 0x72488) >> 24) == 0x45 &&
	    (bus_space_read_4(sc->st, sc->h, 0x72408) >> 24) == 0x0c;
#endif
	/* Hand over after deferred PCI/SCSI attachment. genfb replays msgbuf. */
	if (config_finalize_register(self, hq4fb_finalize) != 0) {
		aprint_error_dev(self, "cannot register framebuffer handoff\n");
		bus_space_unmap(sc->st, sc->h, HQ4_REG_SIZE);
	}
}

CFATTACH_DECL_NEW(hq4fb, sizeof(struct hq4fb_softc),
    hq4fb_match, hq4fb_attach, NULL, NULL);
