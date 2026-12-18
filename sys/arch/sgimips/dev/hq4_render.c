/* Validated single-window GE11 batches for emulated Octane IMPACT. */
#include <sys/param.h>
#include <sys/bus.h>
#include <sys/systm.h>
#include "hq4_pio.h"
#include "hq4_gl.h"
#include "hq4io.h"

CTASSERT(sizeof(struct hq4_frame) == 48);
CTASSERT(sizeof(struct hq4_vertex) == 24);

bool
hq4_frame_valid(const struct hq4_frame *f)
{
	if (f->version != HQ4_FRAME_VERSION || f->triangles == 0 ||
	    f->triangles > HQ4_MAX_TRIANGLES ||
	    (f->depth != HQ4_DEPTH_LESS && f->depth != HQ4_DEPTH_LEQUAL) ||
	    f->x >= HQ4_WIDTH || f->y >= HQ4_HEIGHT ||
	    f->width == 0 || f->width > HQ4_WIDTH - f->x ||
	    f->height == 0 || f->height > HQ4_HEIGHT - f->y)
		return false;
	for (unsigned j = 0; j < 3; j++)
		if (f->clear[j] > HQ4_GE_ONE)
			return false;
	return true;
}

/* Checking unsigned magnitude also excludes infinities and NaNs. */
bool
hq4_vertices_valid(const struct hq4_vertex *v, unsigned n)
{
	for (; n; n--, v++) {
		for (unsigned j = 0; j < 3; j++)
			if ((v->xyz[j] & 0x7fffffff) > HQ4_GE_ONE ||
			    v->rgb[j] > HQ4_GE_ONE)
				return false;
	}
	return true;
}

/*
 * A single RE4 has 1,024 pages. Each 1280x1024 24-bit surface needs
 * 7 * 64 pages, leaving 128 for Z. The Z base is fixed at zero. Move
 * the colour base up by whole tile rows and shift the window origin
 * down by the same number of lines. Screen masks then bound each pass
 * to the 18 tile rows that fit in the depth store.
 */
#define HQ4_TILES 7
#define HQ4_LINES 16
#define HQ4_STRIP (HQ4_GE_BACK / HQ4_TILES * HQ4_LINES)
CTASSERT(HQ4_GE_FRONT + HQ4_HEIGHT / HQ4_LINES * HQ4_TILES == 1024);
CTASSERT(HQ4_GE_BACK + HQ4_HEIGHT / HQ4_LINES * HQ4_TILES == HQ4_GE_FRONT);

/* Compare normalized Y without using floating point in the kernel.
 * The sign-magnitude field is monotonic once its sign is applied.
 * Make a conservative boundary one pixel beyond each strip end. */
static int32_t
hq4_ykey(const struct hq4_vertex *v)
{
	uint32_t y = v->xyz[1];
	return (y & 0x80000000U) ? -(int32_t)(y & 0x7fffffffU) : (int32_t)y;
}

static int32_t
hq4_bound(int row, int height)
{
	int delta = 2 * row - height;
	unsigned n = abs(delta);
	unsigned exponent = 127;

	if (n == 0)
		return 0;
	if (n >= (unsigned)height)
		return delta < 0 ? -(int32_t)HQ4_GE_ONE : HQ4_GE_ONE;
	while (n < (unsigned)height) {
		n <<= 1;
		exponent--;
	}
	int32_t key = (exponent << 23) |
	    (uint32_t)(((uint64_t)(n - height) << 23) / height);
	return delta < 0 ? -key : key;
}

static bool
hq4_ge_strip(bus_space_tag_t st, bus_space_handle_t h, uint32_t page,
    const struct hq4_frame *f, const struct hq4_vertex *v, int origin)
{
	const unsigned x = f->x;
	const unsigned low = MAX(0, origin);
	const unsigned high = MIN((unsigned)(origin + (int)f->height), HQ4_STRIP) - 1;
	const uint32_t setup[] = {
		HQ4_GE_WINDOW, x | ((uint32_t)origin << 16), 0x11, 0,
		0, 0, 0, 0, 0, 0, (x << 16) | (x + f->width - 1),
		(low << 16) | high, page, 0, 0, 0,
		HQ4_GE_VIEWPORT, 0, 0, f->width, f->height,
		HQ4_GE_MATRIX, 0x1701, HQ4_GE_IDENTITY,
		HQ4_GE_MATRIX, 0x1700, HQ4_GE_IDENTITY,
		HQ4_GE_SHADE, 0x1d01, HQ4_GE_ZTEST, 1,
		HQ4_GE_ZFUNC, f->depth,
		HQ4_GE_BACKGROUND, f->clear[0], f->clear[1], f->clear[2],
		HQ4_GE_ONE, HQ4_GE_CLEAR, HQ4_GE_CLEAR_Z,
	};
	const uint32_t end[] = { HQ4_GE_END, HQ4_GE_IDENTITY };
	uint32_t batch[64];
	uint32_t last[3] = { UINT32_MAX, 0, 0 };
	unsigned used = 0;

	CTASSERT(__arraycount(setup) % 2 == 0);
	if (!hq4_ge_emit(st, h, setup, __arraycount(setup)))
		return false;
	const uint32_t begin[] = { HQ4_GE_IDENTITY, HQ4_GE_TRIANGLES };
	if (!hq4_ge_emit(st, h, begin, __arraycount(begin)))
		return false;
	const int32_t min = hq4_bound(-origin - 1, f->height);
	const int32_t max = hq4_bound(HQ4_STRIP - origin + 1, f->height);
	for (unsigned i = 0; i < f->triangles; i++, v += 3) {
		if ((hq4_ykey(v) < min && hq4_ykey(v + 1) < min &&
		    hq4_ykey(v + 2) < min) ||
		    (hq4_ykey(v) > max && hq4_ykey(v + 1) > max &&
		    hq4_ykey(v + 2) > max))
			continue;
		for (unsigned k = 0; k < 3; k++) {
			const struct hq4_vertex *p = v + k;
			if (used + 8 > __arraycount(batch)) {
				if (!hq4_ge_emit(st, h, batch, used))
					return false;
				used = 0;
			}
			if (p->rgb[0] != last[0] || p->rgb[1] != last[1] ||
			    p->rgb[2] != last[2]) {
				batch[used++] = HQ4_GE_COLOUR;
				for (unsigned j = 0; j < 3; j++)
					batch[used++] = last[j] = p->rgb[j];
			}
			batch[used++] = HQ4_GE_VERTEX;
			for (unsigned j = 0; j < 3; j++)
				batch[used++] = p->xyz[j];
		}
	}
	return hq4_ge_emit(st, h, batch, used) &&
	    hq4_ge_emit(st, h, end, __arraycount(end)) && hq4_ge_idle(st, h);
}

bool
hq4_ge_draw(bus_space_tag_t st, bus_space_handle_t h, uint32_t page,
    const struct hq4_frame *f, const struct hq4_vertex *v)
{
	const unsigned bottom = HQ4_HEIGHT - f->y - f->height;
	int origin = bottom % HQ4_LINES;

	page += bottom / HQ4_LINES * HQ4_TILES;
	while (origin + (int)f->height > 0) {
		if (!hq4_ge_strip(st, h, page, f, v, origin))
			return false;
		page += HQ4_STRIP / HQ4_LINES * HQ4_TILES;
		origin -= (int)HQ4_STRIP;
	}
	return true;
}
