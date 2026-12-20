/* Validated single-window GE11 batches for emulated Octane IMPACT. */
#include <sys/param.h>
#include <sys/bus.h>
#include <sys/systm.h>
#include "hq4_pio.h"
#include "hq4_gl.h"

CTASSERT(sizeof(struct hq4_frame) == 48);
CTASSERT(sizeof(struct hq4_vertex) == 24);

bool
hq4_frame_valid(const struct hq4_frame *f, unsigned expected)
{
	const unsigned limit = expected == HQ4_SCENE_VERSION ?
	    HQ4_SCENE_TRIANGLES : HQ4_MAX_TRIANGLES;

	if (f->version != expected || f->triangles == 0 ||
	    f->triangles > limit ||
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

CTASSERT(sizeof(struct hq4_material_frame) == 88);
CTASSERT(sizeof(struct hq4_material) == 56);
CTASSERT(sizeof(struct hq4_texture) == 16);
CTASSERT(sizeof(struct hq4_scene) == 568);
CTASSERT(HQ4_SCENE_TEXTURES <= 32);

bool
hq4_texture_valid(const struct hq4_texture *t, unsigned abi)
{
	const unsigned side = abi == HQ4_SCENE_VERSION ?
	    HQ4_SCENE_SIDE : HQ4_MAX_SIDE;

	if (!t->texels)
		return !t->width && !t->height && !t->filter;
	return t->width >= 2 && t->width <= side &&
	    t->height >= 2 && t->height <= side &&
	    t->width * t->height <= HQ4_IMAGE_TEXELS &&
	    powerof2(t->width) && powerof2(t->height) &&
	    t->filter <= HQ4_FILTER_LINEAR;
}

/* Validate all state before touching the board. Keep s/w and t/w within
 * +/-2^16 and the projective divisor in [2^-16, 2^16]. Unsigned bit
 * comparisons also reject nonfinite inputs without using the FPU. */
bool
hq4_materials_valid(const struct hq4_frame *f, const struct hq4_material *m,
    const struct hq4_texture *textures, unsigned count, unsigned *blended,
    unsigned *textured)
{
	unsigned used = 0;

	for (unsigned i = 0; i < f->triangles; i++, m++) {
		if ((m->flags & ~(HQ4_KEEP_Z | HQ4_SRC_ALPHA)) != 0 ||
		    m->texture > count)
			return false;
		if (m->flags & HQ4_SRC_ALPHA)
			(*blended)++;
		if (m->texture) {
			used |= __BIT(m->texture - 1);
			(*textured)++;
		}
		for (unsigned k = 0; k < 3; k++) {
			const uint32_t *c = m->stq[k];
			if (m->alpha[k] > HQ4_GE_ONE)
				return false;
			if (m->texture &&
			    ((c[0] & 0x7fffffff) > 0x47800000 ||
			    (c[1] & 0x7fffffff) > 0x47800000 ||
			    c[2] < 0x37800000 || c[2] > 0x47800000))
				return false;
		}
	}
	for (unsigned i = 0; i < count; i++)
		if (((used & __BIT(i)) != 0) != (textures[i].texels != 0))
			return false;
	return true;
}

/*
 * The four TRAMs have 256 pages of 16 KiB. Plan the entire frame on
 * private copies before touching the board. TL_MODE can store RGBA4
 * instead of RGBA8 when widening every high nibble reproduces the byte.
 * This also handles fully opaque RGB4 texels with no format hint.
 */
static bool
hq4_rgba4(const uint32_t *pixels, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		const uint32_t v = pixels[i];
		if ((v ^ (v >> 4)) & 0x0f0f0f0f)
			return false;
	}
	return true;
}

bool
hq4_ge_layout(struct hq4_image *images, unsigned count,
    const struct hq4_image *previous)
{
	unsigned page = 0;

	for (unsigned i = 0; i < count; i++) {
		struct hq4_image *img = &images[i];
		if (!img->pixels)
			continue;
		const struct hq4_texture *t = &img->texture;
		const unsigned n = t->width * t->height;
		/*
		 * Compare the two kernel snapshots with the board locked.
		 * Identical compact texels already passed the nibble test.
		 * Reuse the upload only at the same page and format. The
		 * sampler is still programmed at every bind.
		 */
		const struct hq4_image *old = previous ? previous + i : NULL;
		const bool same = old && old->pixels &&
		    t->width == old->texture.width &&
		    t->height == old->texture.height &&
		    memcmp(img->pixels, old->pixels,
		    n * sizeof(*img->pixels)) == 0;
		img->compact = count > HQ4_MAX_TEXTURES &&
		    ((same && old->compact) || hq4_rgba4(img->pixels, n));
		img->page = page;
		img->resident = same && old->page == page &&
		    img->compact == old->compact;
		page += howmany(n * (img->compact ? 2 : 4), 16384);
	}
	return page <= 256;
}

/* The GE shadow command takes a padded list of (register, value, shadow).
 * All register numbers, layouts and load destinations are driver-owned. */
#define SHADOW(r, v)	(r), (v), 0x200 + (r)
#define REG1(r, v)	HQ4_GE_SHADOW, 1, 4, HQ4_GE_PIXELS(4), \
			SHADOW(r, v), 0x189
#define REG3		HQ4_GE_SHADOW, 3, 10, HQ4_GE_PIXELS(10)

static unsigned
hq4_size(const struct hq4_texture *t)
{
	return (ffs(t->width) - 1) | ((ffs(t->height) - 1) << 4);
}

static bool
hq4_ge_upload(bus_space_tag_t st, bus_space_handle_t h,
    const struct hq4_image *img)
{
	const struct hq4_texture *t = &img->texture;
	const uint32_t w = t->width, height = t->height;
	const uint32_t load[] = {
		HQ4_GE_IDENTITY, HQ4_GE_TEX_OFF,
		REG3, SHADOW(0x1a0, 0), SHADOW(0x18b, 0),
		SHADOW(0x111, 0x40858), 0x189,
		REG1(0x1a1, img->compact ? 0x34e06 : 0x34e26),
		REG1(0x1a2, hq4_size(t) << 4),
		HQ4_GE_SAVE_RSS, UINT32_MAX, 0x01400000, 0, 0, 3,
		/* HQ4 transfer bounds, destination and element size. These
		 * GE state blocks are 0x8c words above their HQ3 addresses. */
		HQ4_GE_TOKEN(0xcd, 13), 1, 1, 0x14, 0xe34, 0, 2, 5,
		0, 0, w, height, (height << 16) | w, 0,
		HQ4_GE_TOKEN(0xcd, 14), 1, 2, 0x18, 0xe3d, 0, 2, 6,
		w, 0, 0, img->page, 0, 0, 0,
		HQ4_GE_TOKEN(0xcd, 14), 1, 2, 0x18, 0xe43, 0, 2, 6,
		0, 0, 0, 0, 1, 0, 0,
		HQ4_GE_TOKEN(0x8d, 8), w * height, 0, 0, 1, 0, 1,
		0x511a, 0x98, HQ4_GE_PIXELS(w * height),
	};
	const uint32_t end[] = { HQ4_GE_RESTORE_RSS, HQ4_GE_IDENTITY };
	CTASSERT(__arraycount(load) % 2 == 0);
	return hq4_ge_emit(st, h, load, __arraycount(load)) &&
	    hq4_ge_emit(st, h, img->pixels, w * height) &&
	    hq4_ge_emit(st, h, end, __arraycount(end));
}

static bool
hq4_ge_bind(bus_space_tag_t st, bus_space_handle_t h,
    const struct hq4_image *img)
{
	const struct hq4_texture *t = &img->texture;
	const uint32_t depth = img->compact ? 0 : 4;
	const uint32_t size = hq4_size(t);
	const uint32_t bind[] = {
		HQ4_GE_TEX_ON,
		REG1(0x180, 0x10000 | depth |
		    (t->filter == HQ4_FILTER_LINEAR ? 0x180 : 0)),
		REG1(0x111, 0x40859),	/* modulate RGBA */
		REG3, SHADOW(0x184, 0), SHADOW(0x185, 0), SHADOW(0x190, 0), 0x189,
		HQ4_GE_SHADOW_IDX, 0xbc6, 0xbc7, 0x191, img->page,
		REG3, SHADOW(0x181, size | (size << 8)), SHADOW(0x183, 1),
		SHADOW(0x18c, 0x8004), 0x189,
	};
	CTASSERT(__arraycount(bind) % 2 == 0);
	return hq4_ge_emit(st, h, bind, __arraycount(bind));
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
hq4_in_strip(const struct hq4_vertex *v, int32_t min, int32_t max)
{
	return !((hq4_ykey(v) < min && hq4_ykey(v + 1) < min &&
	    hq4_ykey(v + 2) < min) ||
	    (hq4_ykey(v) > max && hq4_ykey(v + 1) > max &&
	    hq4_ykey(v + 2) > max));
}

/* A repeated position alone is insufficient. A seam can change the
 * colour, alpha or projective texture coordinates on either vertex. */
static inline bool
hq4_same_vertex(const struct hq4_vertex *a, const struct hq4_material *ma,
    unsigned i, const struct hq4_vertex *b, const struct hq4_material *mb,
    unsigned j)
{
	return ma->alpha[i] == mb->alpha[j] &&
	    memcmp(a + i, b + j, sizeof(*a)) == 0 &&
	    memcmp(ma->stq[i], mb->stq[j], sizeof(ma->stq[i])) == 0;
}

/* Each vertex occupies whole FIFO pairs. The GE defaults the fourth
 * component to one, so an opaque untextured vertex needs just RGB and
 * XYZ. Keep RGBA + XYZW(1) for other untextured vertices, and RGBA +
 * STPQ + XYZ for textures. Restore opaque state before the next clear. */
static bool
hq4_ge_materials(bus_space_tag_t st, bus_space_handle_t h,
    const struct hq4_frame *f, const struct hq4_vertex *v,
    const struct hq4_material *m, const struct hq4_image *images,
    int32_t min, int32_t max)
{
	uint32_t end[] = { HQ4_GE_END, HQ4_GE_TEX_OFF };
	const uint32_t reset[] = { HQ4_GE_BLEND, 0, HQ4_GE_ZWRITE, 1 };
	uint32_t batch[64] __aligned(8);
	unsigned used = 0;
	const struct hq4_material *last = NULL;
	const struct hq4_vertex *prev = NULL;
	bool odd = true;

	for (unsigned i = 0; i < f->triangles; i++, v += 3, m++) {
		if (!hq4_in_strip(v, min, max))
			continue;
		unsigned first = 0;
		if (last == NULL || m->flags != last->flags ||
		    m->texture != last->texture) {
			const uint32_t begin[] = {
				HQ4_GE_BLEND_FUNC, 0x302, 0x303, /* src alpha, 1-a */
				HQ4_GE_BLEND, !!(m->flags & HQ4_SRC_ALPHA),
				HQ4_GE_ZWRITE, !(m->flags & HQ4_KEEP_Z),
				m->texture ? HQ4_GE_TSTRIP : HQ4_GE_TRIANGLES,
			};
			if (last && (!hq4_ge_emit(st, h, batch, used) ||
			    !hq4_ge_emit(st, h, end, __arraycount(end))))
				return false;
			used = 0;
			if (m->texture && !hq4_ge_bind(st, h,
			    &images[m->texture - 1]))
				return false;
			if (!hq4_ge_emit(st, h, begin, __arraycount(begin)))
				return false;
			end[0] = m->texture ? HQ4_GE_END_TSTRIP : HQ4_GE_END;
			odd = true;
		} else if (m->texture) {
			/* A strip retains the last two vertices. The GE reverses
			 * them on odd triangles. Restart on any difference. */
			if (hq4_same_vertex(v, m, 0, prev, last, odd ? 2 : 0) &&
			    hq4_same_vertex(v, m, 1, prev, last, odd ? 1 : 2)) {
				first = 2;
				odd = !odd;
			} else {
				if (used + 2 > __arraycount(batch)) {
					if (!hq4_ge_emit(st, h, batch, used))
						return false;
					used = 0;
				}
				batch[used++] = HQ4_GE_END_TSTRIP;
				batch[used++] = HQ4_GE_TSTRIP;
				odd = true;
			}
		}
		last = m;
		prev = v;
		for (unsigned k = first; k < 3; k++) {
			if (used + 14 > __arraycount(batch)) {
				if (!hq4_ge_emit(st, h, batch, used))
					return false;
				used = 0;
			}
			if (!m->texture && m->alpha[k] == HQ4_GE_ONE) {
				batch[used++] = HQ4_GE_COLOUR;
				for (unsigned j = 0; j < 3; j++)
					batch[used++] = v[k].rgb[j];
				batch[used++] = HQ4_GE_VERTEX;
				for (unsigned j = 0; j < 3; j++)
					batch[used++] = v[k].xyz[j];
				continue;
			}
			batch[used++] = HQ4_GE_COLOUR4;
			for (unsigned j = 0; j < 3; j++)
				batch[used++] = v[k].rgb[j];
			batch[used++] = m->alpha[k];
			if (m->texture) {
				batch[used++] = HQ4_GE_STPQ;
				batch[used++] = m->stq[k][0];
				batch[used++] = m->stq[k][1];
				batch[used++] = 0;
				batch[used++] = m->stq[k][2];
			}
			batch[used++] = m->texture ?
			    HQ4_GE_VERTEX : HQ4_GE_VERTEX4;
			for (unsigned j = 0; j < 3; j++)
				batch[used++] = v[k].xyz[j];
			if (!m->texture)
				batch[used++] = HQ4_GE_ONE;
		}
	}
	if (last && (!hq4_ge_emit(st, h, batch, used) ||
	    !hq4_ge_emit(st, h, end, __arraycount(end)) ||
	    !hq4_ge_emit(st, h, reset, __arraycount(reset))))
		return false;
	return true;
}

/*
 * Coalesce up to four adjacent bands to amortise the scissor commands.
 * The window mask still clips each rectangle to this depth strip.
 * Restore the scissor test before the first primitive. The setup has
 * already selected the identity modelview, so repeating it keeps each
 * clear an even number of FIFO words without changing the transform.
 */
static bool
hq4_clear_bands(bus_space_tag_t st, bus_space_handle_t h, int origin,
    unsigned height, const struct hq4_extent *area)
{
	const uint32_t on[] = { HQ4_GE_SCISSOR_TEST, 1 };
	const uint32_t off[] = { HQ4_GE_SCISSOR_TEST, 0 };
	if (!hq4_ge_emit(st, h, on, 2))
		return false;
	for (unsigned row = 0; row < height; row += 4 * HQ4_GE_BAND) {
		unsigned end = MIN(height, row + 4 * HQ4_GE_BAND);
		if (origin + (int)(height - row) <= 0 ||
		    origin + (int)(height - end) >= (int)HQ4_STRIP)
			continue;
		unsigned x0 = HQ4_WIDTH, x1 = 0;
		for (unsigned i = row; i < end; i += HQ4_GE_BAND) {
			unsigned j = i / HQ4_GE_BAND;
			x0 = MIN(x0, area[j].left);
			x1 = MAX(x1, area[j].right);
		}
		if (x0 >= x1)
			continue;
		/* Inclusive scissor, Y measured from the window bottom. */
		const uint32_t clear[] = {
			HQ4_GE_SCISSOR, x0, x1 - x0 - 1,
			height - end, end - row - 1,
			HQ4_GE_CLEAR, HQ4_GE_CLEAR_Z, HQ4_GE_IDENTITY,
		};
		if (!hq4_ge_emit(st, h, clear, __arraycount(clear)))
			return false;
	}
	return hq4_ge_emit(st, h, off, 2);
}

static bool
hq4_ge_strip(bus_space_tag_t st, bus_space_handle_t h, uint32_t page,
    const struct hq4_frame *f, const struct hq4_vertex *v,
    const struct hq4_material *m, const struct hq4_image *images, int origin,
    const struct hq4_extent *area)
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
	uint32_t batch[64] __aligned(8);
	uint32_t last[3] = { UINT32_MAX, 0, 0 };
	unsigned used = 0;

	CTASSERT(__arraycount(setup) % 2 == 0);
	/* Replace just the final colour and depth clears on a warm page. */
	unsigned n = __arraycount(setup) - (area ? 2 : 0);
	if (!hq4_ge_emit(st, h, setup, n) ||
	    (area && !hq4_clear_bands(st, h, origin, f->height, area)))
		return false;
	const int32_t min = hq4_bound(-origin - 1, f->height);
	const int32_t max = hq4_bound(HQ4_STRIP - origin + 1, f->height);
	if (m)
		return hq4_ge_materials(st, h, f, v, m, images, min, max);
	const uint32_t begin[] = { HQ4_GE_IDENTITY, HQ4_GE_TRIANGLES };
	if (!hq4_ge_emit(st, h, begin, __arraycount(begin)))
		return false;
	for (unsigned i = 0; i < f->triangles; i++, v += 3) {
		if (!hq4_in_strip(v, min, max))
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
	    hq4_ge_emit(st, h, end, __arraycount(end));
}

/* Queue strips in order. The caller waits for the GE before starting
 * any DMA reads or changing the display pointer. */
bool
hq4_ge_draw(bus_space_tag_t st, bus_space_handle_t h, uint32_t page,
    const struct hq4_frame *f, const struct hq4_vertex *v,
    const struct hq4_material *m, const struct hq4_image *images,
    unsigned count, const struct hq4_extent *area)
{
	const unsigned bottom = HQ4_HEIGHT - f->y - f->height;
	int origin = bottom % HQ4_LINES;

	/* Load changed images once. All strips share the same texture RAM. */
	for (unsigned i = 0; i < count; i++) {
		if (images[i].pixels && !images[i].resident &&
		    !hq4_ge_upload(st, h, &images[i]))
			return false;
	}
	page += bottom / HQ4_LINES * HQ4_TILES;
	while (origin + (int)f->height > 0) {
		if (!hq4_ge_strip(st, h, page, f, v, m, images, origin, area))
			return false;
		page += HQ4_STRIP / HQ4_LINES * HQ4_TILES;
		origin -= (int)HQ4_STRIP;
	}
	return true;
}
