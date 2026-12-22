/* Validated single-window GE11 batches for emulated Octane IMPACT. */
#include <sys/param.h>
#include <sys/bus.h>
#include <sys/systm.h>
#include <sgimips/gio/impactreg.h>
#include "hq4_pio.h"
#include "hq4_gl.h"

CTASSERT(sizeof(struct hq4_frame) == 48);
CTASSERT(sizeof(struct hq4_vertex) == 24);

bool
hq4_frame_valid(const struct hq4_frame *f, unsigned expected)
{
	const unsigned limit = expected >= HQ4_SCENE_VERSION ?
	    HQ4_SCENE_TRIANGLES : HQ4_MAX_TRIANGLES;

	if (f->version != expected ||
	    (!f->triangles && expected != HQ4_LIST_VERSION &&
	    expected != HQ4_STRIP_VERSION) ||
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
	const unsigned side = abi >= HQ4_SCENE_VERSION ?
	    HQ4_SCENE_SIDE : HQ4_MAX_SIDE;

	if (!t->texels)
		return !t->width && !t->height && !t->filter;
	return t->width >= 2 && t->width <= side &&
	    t->height >= 2 && t->height <= side &&
	    t->width * t->height <= HQ4_IMAGE_TEXELS &&
	    powerof2(t->width) && powerof2(t->height) &&
	    t->filter <= HQ4_FILTER_LINEAR;
}

CTASSERT(sizeof(struct hq4_lighting) == 240);
CTASSERT(sizeof(struct hq4_lit_scene) == 592);
CTASSERT(sizeof(struct hq4_list_scene) == 640);
CTASSERT(sizeof(struct hq4_strip_scene) == 1152);
CTASSERT(sizeof(struct hq4_object_vertex) == 24);
CTASSERT(sizeof(struct hq4_mapped_vertex) == 36);
CTASSERT(sizeof(struct hq4_list_run) == 32);

/* No user-supplied tokens. Reject non-finite or out-of-range words
 * before enabling any GE state. */
static bool
hq4_bounded(const uint32_t *p, unsigned n, uint32_t limit, uint32_t mask)
{
	for (unsigned j = 0; j < n; j++)
		if ((p[j] & mask) > limit)
			return false;
	return true;
}

#define HQ4_POSITIONS(p, n) hq4_bounded((p), (n), 0x47800000U, 0x7fffffffU)
#define HQ4_RGB(p) hq4_bounded((p), 3, HQ4_GE_ONE, 0xffffffffU)

bool
hq4_lighting_valid(const struct hq4_lighting *lights, unsigned count)
{
	for (unsigned i = 0; i < count; ++i) {
		const struct hq4_lighting *t = &lights[i];
		if (!HQ4_POSITIONS(t->view, 16) ||
		    ((t->view[3] | t->view[7] | t->view[11]) & 0x7fffffff) ||
		    t->view[15] != HQ4_GE_ONE ||
		    !HQ4_POSITIONS(t->projection, 16) ||
		    !HQ4_RGB(t->emission) || t->shininess > 0x43000000U)
			return false;
		for (unsigned j = 0; j < 2; j++) {
			const struct hq4_light *l = &t->source[j];
			if (!HQ4_POSITIONS(l->position, 3) ||
			    !HQ4_RGB(l->ambient) || !HQ4_RGB(l->diffuse) ||
			    !HQ4_RGB(l->specular))
				return false;
		}
	}
	return true;
}

#define GE_NORMAL		HQ4_GE_TOKEN(0x07, 3)
#define GE_LIGHTING_ON		HQ4_GE_TOKEN(0x0d, 0)
#define GE_LIGHTING_OFF		HQ4_GE_TOKEN(0x0e, 0)
#define GE_MATERIAL		HQ4_GE_TOKEN(0x11, 6)
#define GE_SHININESS		HQ4_GE_TOKEN(0x11, 3)
#define GE_LIGHT_AMBIENT	HQ4_GE_TOKEN(0x12, 5)
#define GE_LIGHT_DIFFUSE	HQ4_GE_TOKEN(0x13, 5)
#define GE_LIGHT_SPECULAR	HQ4_GE_TOKEN(0x14, 5)
#define GE_LOAD_MATRIX		HQ4_GE_TOKEN(0x2b, 16)
#define GE_LIGHT_POSITION	HQ4_GE_TOKEN(0x4f, 5)
#define GE_MODEL_AMBIENT	HQ4_GE_TOKEN(0x57, 4)
#define GE_LIGHT_ON		HQ4_GE_TOKEN(0x71, 1)
#define GE_LIGHT_OFF		HQ4_GE_TOKEN(0xa0, 1)
#define GE_NORMALIZE		HQ4_GE_TOKEN(0xa3, 1)

#define GE_RGB3(a) (a)[0], (a)[1], (a)[2]
#define GE_RGB4(a) GE_RGB3(a), HQ4_GE_ONE

/*
 * The two sources already include their material products. Use white
 * coefficients and put the base colour in emission. Install eye-space
 * positions under the identity transform before loading the matrices.
 */
static bool
hq4_light_begin(bus_space_tag_t st, bus_space_handle_t h,
    const struct hq4_lighting *t, const uint32_t *alpha, unsigned flags)
{
	const uint32_t begin[] __aligned(8) = {
		HQ4_GE_BLEND, !!(flags & HQ4_STRIP_BLEND),
		HQ4_GE_ZWRITE, !(flags & HQ4_STRIP_KEEP_Z),
		HQ4_GE_MATRIX, 0x1700, HQ4_GE_IDENTITY,
		GE_MODEL_AMBIENT, 0, 0, 0, HQ4_GE_ONE,
		GE_MATERIAL, 0x408, 0x1200, HQ4_GE_ONE, HQ4_GE_ONE,
		    HQ4_GE_ONE, HQ4_GE_ONE,
		GE_MATERIAL, 0x408, 0x1201, HQ4_GE_ONE, HQ4_GE_ONE,
		    HQ4_GE_ONE, alpha ? *alpha : HQ4_GE_ONE,
		GE_MATERIAL, 0x408, 0x1202, HQ4_GE_ONE, HQ4_GE_ONE,
		    HQ4_GE_ONE, HQ4_GE_ONE,
		GE_MATERIAL, 0x408, 0x1600, GE_RGB4(t->emission),
		GE_SHININESS, 0x408, 0x1601, t->shininess,
		GE_LIGHT_POSITION, 0, GE_RGB3(t->source[0].position), 0,
		GE_LIGHT_POSITION, 1, GE_RGB3(t->source[1].position),
		    alpha ? 0 : HQ4_GE_ONE,
		GE_LIGHT_AMBIENT, 0, GE_RGB4(t->source[0].ambient),
		GE_LIGHT_AMBIENT, 1, GE_RGB4(t->source[1].ambient),
		GE_LIGHT_DIFFUSE, 0, GE_RGB4(t->source[0].diffuse),
		GE_LIGHT_DIFFUSE, 1, GE_RGB4(t->source[1].diffuse),
		GE_LIGHT_SPECULAR, 0, GE_RGB4(t->source[0].specular),
		GE_LIGHT_SPECULAR, 1, GE_RGB4(t->source[1].specular),
		GE_LIGHT_ON, 0, GE_LIGHT_ON, 1, GE_NORMALIZE, 1,
		GE_LIGHTING_ON, HQ4_GE_MATRIX, 0x1701, GE_LOAD_MATRIX,
	};
	uint32_t words[36] __aligned(8);
	/* Both matrices must be loaded without an intervening identity. */
	CTASSERT(__arraycount(begin) % 2 == 0);
	memcpy(words, t->projection, sizeof(t->projection));
	words[16] = HQ4_GE_MATRIX;
	words[17] = 0x1700;
	words[18] = GE_LOAD_MATRIX;
	memcpy(words + 19, t->view, sizeof(t->view));
	words[35] = alpha ? HQ4_GE_TSTRIP : HQ4_GE_TRIANGLES;
	return hq4_ge_emit(st, h, begin, __arraycount(begin)) &&
	    hq4_ge_emit(st, h, words, __arraycount(words));
}

static bool
hq4_light_end(bus_space_tag_t st, bus_space_handle_t h, bool strip)
{
	const uint32_t end[] = {
		strip ? HQ4_GE_END_TSTRIP : HQ4_GE_END,
		GE_LIGHTING_OFF, GE_LIGHT_OFF, 0, GE_LIGHT_OFF, 1,
		HQ4_GE_BLEND, 0, HQ4_GE_ZWRITE, 1,
		GE_NORMALIZE, 0, HQ4_GE_MATRIX, 0x1701, HQ4_GE_IDENTITY,
		HQ4_GE_MATRIX, 0x1700, HQ4_GE_IDENTITY,
	};
	return hq4_ge_emit(st, h, end, __arraycount(end));
}

/* A v4 triangle defines the meaning of its vertices. Older ABIs check
 * the projected array as a whole before copying the materials.
 * Validate all state before touching the board. Keep s/w and t/w within
 * +/-2^16 and the projective divisor in [2^-16, 2^16]. Unsigned bit
 * comparisons also reject nonfinite inputs without using the FPU. */
bool
hq4_materials_valid(const struct hq4_frame *f, const struct hq4_material *m,
    const struct hq4_texture *textures, unsigned count, unsigned *blended,
    unsigned *textured, const struct hq4_vertex *v, unsigned count_lights,
    unsigned *lit, unsigned used)
{
	for (unsigned i = 0; i < f->triangles; i++, m++) {
		if (m->flags == HQ4_LIT) {
			if (!m->texture || m->texture > count_lights)
				return false;
			for (unsigned j = 0; j < 3; j++) {
				const struct hq4_vertex *p = v + 3 * i + j;
				if (m->alpha[j] != HQ4_GE_ONE ||
				    !HQ4_POSITIONS(m->stq[j], 3) ||
				    !HQ4_POSITIONS(p->rgb, 3) ||
				    p->xyz[0] || p->xyz[2] ||
				    (p->xyz[1] & 0x7fffffff) > HQ4_GE_ONE)
					return false;
			}
			(*lit)++;
			continue;
		}
		if (count_lights && !hq4_vertices_valid(v + 3 * i, 3))
			return false;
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
hq4_key(uint32_t y)
{
	return (y & 0x80000000U) ? -(int32_t)(y & 0x7fffffffU) : (int32_t)y;
}

static int32_t
hq4_ykey(const struct hq4_vertex *v)
{
	return hq4_key(v->xyz[1]);
}

/*
 * Each strip restarts winding and consumes two additional vertices.
 * Bound both the source range and the total work for repeated ranges,
 * even when using a previously compiled vertex bank.
 */
static bool
hq4_strips_valid(const struct hq4_list_scene *s, const struct hq4_list_run *r,
    const uint32_t *alpha, struct hq4_run_stats *stats)
{
	const unsigned n = s->textured * 3;
	const unsigned flags = HQ4_LIST_CCW | HQ4_LIST_OPEN |
	    HQ4_STRIP_BLEND | HQ4_STRIP_KEEP_Z;
	unsigned before = 0, submitted = 0, triangles = 0, blended = 0, used = 0;

	if (s->triangles || n < 3 || s->lit.count > HQ4_MAX_LIGHTING)
		return false;
	for (unsigned i = 0; i < s->nruns; i++, r++) {
		if (r->before < before || r->before > s->lit.scene.frame.triangles ||
		    !r->count || r->count > n - 2 ||
		    r->first > n - (r->count + 2) ||
		    r->count + 2 > HQ4_STRIP_VERTICES - submitted ||
		    !r->light || r->light > s->lit.count ||
		    alpha[r->light - 1] > HQ4_GE_ONE ||
		    !r->texture || r->texture > HQ4_SCENE_TEXTURES ||
		    (r->flags & ~flags) ||
		    (r->low & 0x7fffffffU) > HQ4_GE_ONE ||
		    (r->high & 0x7fffffffU) > HQ4_GE_ONE ||
		    hq4_key(r->low) > hq4_key(r->high))
			return false;
		used |= __BIT(r->texture - 1);
		before = r->before;
		submitted += r->count + 2;
		triangles += r->count;
		if (r->flags & HQ4_STRIP_BLEND)
			blended += r->count;
	}
	stats->triangles = stats->textured = triangles;
	stats->blended = blended;
	stats->images = used;
	return true;
}

/* A run is only a selection of complete, previously checked triangles.
 * Bound total work too, including a caller replaying the same range. */
bool
hq4_runs_valid(const struct hq4_list_scene *s, const struct hq4_list_run *r,
    const uint32_t *alpha, struct hq4_run_stats *stats)
{
	unsigned before = 0, plain = 0, mapped = 0, used = 0;

	if (!s->nruns || s->nruns > HQ4_LIST_RUNS || s->reserved ||
	    s->triangles > HQ4_LIST_TRIANGLES ||
	    s->textured > HQ4_LIST_TEXTRIANGLES)
		return false;
	if (alpha)
		return hq4_strips_valid(s, r, alpha, stats);
	for (unsigned i = 0; i < s->nruns; i++, r++) {
		const unsigned n = r->texture ? s->textured : s->triangles;
		const unsigned modes = HQ4_LIST_TWO_SIDE | HQ4_LIST_OPEN;

		if (r->before < before || r->before > s->lit.scene.frame.triangles ||
		    !r->count || r->count > n || r->first > n - r->count ||
		    r->count > HQ4_LIST_REPLAY - (plain + mapped) ||
		    !r->light || r->light > s->lit.count ||
		    (r->flags & ~(HQ4_LIST_CCW | modes)) ||
		    (r->flags & modes) == modes ||
		    (r->low & 0x7fffffffU) > HQ4_GE_ONE ||
		    (r->high & 0x7fffffffU) > HQ4_GE_ONE ||
		    hq4_key(r->low) > hq4_key(r->high))
			return false;
		if (r->texture) {
			if (r->texture > HQ4_SCENE_TEXTURES ||
			    r->count > HQ4_LIST_TEXTRIANGLES - mapped)
				return false;
			used |= __BIT(r->texture - 1);
			mapped += r->count;
		} else {
			plain += r->count;
		}
		before = r->before;
	}
	stats->triangles = plain + mapped;
	stats->textured = mapped;
	stats->blended = 0;
	stats->images = used;
	return true;
}

static bool
hq4_object_valid(const struct hq4_object_vertex *v)
{
	return HQ4_POSITIONS(v->xyz, 3) && HQ4_POSITIONS(v->normal, 3);
}

bool
hq4_objects_valid(const struct hq4_object_vertex *v, unsigned n,
    const struct hq4_mapped_vertex *t, unsigned m)
{
	for (; n; n--, v++)
		if (!hq4_object_valid(v))
			return false;
	for (; m; m--, t++)
		if (!hq4_object_valid(&t->v) || !HQ4_POSITIONS(t->stq, 2) ||
		    t->stq[2] < 0x37800000 || t->stq[2] > 0x47800000)
			return false;
	return true;
}

static inline uint32_t *
hq4_corner(uint32_t *p, const struct hq4_object_vertex *v, bool mapped)
{
	*p++ = GE_NORMAL;
	*p++ = v->normal[0];
	*p++ = v->normal[1];
	*p++ = v->normal[2];
	*p++ = mapped ? HQ4_GE_VERTEX4 : HQ4_GE_VERTEX;
	*p++ = v->xyz[0];
	*p++ = v->xyz[1];
	*p++ = v->xyz[2];
	if (mapped)
		*p++ = HQ4_GE_ONE;
	return p;
}

void
hq4_compile(uint32_t *base, const struct hq4_object_vertex *v, unsigned n,
    const struct hq4_mapped_vertex *t, unsigned m)
{
	uint32_t *p = base;

	CTASSERT(HQ4_LIST_WORDS == 3 * 8);
	CTASSERT(HQ4_MAPPED_WORDS == 3 * 14);
	for (; n; n--, v++)
		p = hq4_corner(p, v, false);
	p = base + HQ4_MAPPED_BASE;
	for (; m; m--, t++) {
		*p++ = HQ4_GE_STPQ;
		*p++ = t->stq[0];
		*p++ = t->stq[1];
		*p++ = 0;
		*p++ = t->stq[2];
		p = hq4_corner(p, &t->v, true);
	}
}

#define GE_TWO_SIDE	HQ4_GE_TOKEN(0x59, 1)
#define GE_FRONT_FACE	HQ4_GE_TOKEN(0x56, 1)
#define GE_CULL_ON	HQ4_GE_TOKEN(0x72, 0)
#define GE_CULL_OFF	HQ4_GE_TOKEN(0x73, 0)
#define GE_CULL_FACE	HQ4_GE_TOKEN(0x74, 1)

/* The list contains only vertex attributes. Face state, both
 * matrices, light products and primitive delimiters remain dynamic. */
static bool
hq4_ge_faces(bus_space_tag_t st, bus_space_handle_t h, unsigned flags,
    bool enable)
{
	const uint32_t setup[] = {
		HQ4_GE_TEX_OFF,
		GE_FRONT_FACE, flags & HQ4_LIST_CCW ? 0x901 : 0x900,
		GE_TWO_SIDE, !!(flags & HQ4_LIST_TWO_SIDE),
		GE_CULL_FACE, 0x405,
		enable && !(flags & (HQ4_LIST_TWO_SIDE | HQ4_LIST_OPEN)) ?
		    GE_CULL_ON : GE_CULL_OFF,
	};

	return hq4_ge_emit(st, h, setup, __arraycount(setup));
}

/*
 * The board owns each range until the final GE drain. A strip is
 * addressed in mapped vertices, all other ranges in triangles.
 */
static bool
hq4_ge_call(bus_space_tag_t st, bus_space_handle_t h, unsigned base,
    unsigned first, unsigned count, bool mapped, bool strip)
{
	const unsigned stride = strip ? HQ4_MAPPED_WORDS / 3 :
	    mapped ? HQ4_MAPPED_WORDS : HQ4_LIST_WORDS;
	const unsigned bank = mapped ? HQ4_MAPPED_BASE : 0;
	const uint32_t offset = base + (bank + first * stride) * 4;

	if (!hq4_fifo_empty(st, h))
		return false;
	bus_space_write_4(st, h, IMPACTSR_CFIFO,
	    (IMPACT_HQ_DMA_DL_JUMP << 8) | 8);
	bus_space_write_8(st, h, IMPACTSR_CFIFO,
	    (uint64_t)offset << 32 | (count * stride));
	bus_space_barrier(st, h, IMPACTSR_CFIFO, 8, BUS_SPACE_BARRIER_WRITE);
	return true;
}

/* Consume all lists at one insertion point. Coalesce adjacent portions
 * of the same geometry after deciding which ones overlap this strip. */
static bool
hq4_ge_lists(bus_space_tag_t st, bus_space_handle_t h,
    const struct hq4_lists *lists, const struct hq4_lighting *lights,
    const struct hq4_image *images, unsigned *next, int32_t min, int32_t max)
{
	const unsigned before = lists->runs[*next].before;
	unsigned light = 0, flags = 0, texture = 0;

	while (*next < lists->nruns && lists->runs[*next].before == before) {
		const struct hq4_list_run *r = lists->runs + (*next)++;
		if (hq4_key(r->high) < min || hq4_key(r->low) > max)
			continue;
		if (light != r->light || flags != r->flags || texture != r->texture) {
			if (light && !hq4_light_end(st, h, lists->alpha != NULL))
				return false;
			light = r->light;
			flags = r->flags;
			texture = r->texture;
			if (lists->alpha && (flags & HQ4_STRIP_BLEND)) {
				const uint32_t blend[] = {
					HQ4_GE_TEX_OFF, HQ4_GE_BLEND_FUNC, 0x302, 0x303
				};
				if (!hq4_ge_emit(st, h, blend, __arraycount(blend)))
					return false;
			}
			if (!hq4_ge_faces(st, h, flags, true) ||
			    (texture && !hq4_ge_bind(st, h, &images[texture - 1])) ||
			    !hq4_light_begin(st, h, lights + light - 1,
			        lists->alpha ? lists->alpha + light - 1 : NULL, flags))
				return false;
		} else if (lists->alpha) {
			const uint32_t restart[] = {
				HQ4_GE_END_TSTRIP, HQ4_GE_TSTRIP
			};
			if (!hq4_ge_emit(st, h, restart, __arraycount(restart)))
				return false;
		}
		if (lists->alpha) {
			if (!hq4_ge_call(st, h, lists->offset, r->first,
			    r->count + 2, true, true))
				return false;
			continue;
		}
		unsigned count = r->count;
		while (*next < lists->nruns) {
			const struct hq4_list_run *p = lists->runs + *next;
			if (p->before != before || p->first != r->first + count ||
			    p->light != light || p->flags != flags ||
			    p->texture != texture ||
			    hq4_key(p->high) < min || hq4_key(p->low) > max)
				break;
			(*next)++;
			count += p->count;
		}
		if (!hq4_ge_call(st, h, lists->offset, r->first, count,
		    texture != 0, false))
			return false;
	}
	return !light || (hq4_light_end(st, h, lists->alpha != NULL) &&
	    hq4_ge_faces(st, h, HQ4_LIST_CCW, false));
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

/* A lit group owns the matrix and light state. Reset it before the
 * next group, including an ordinary unlit texture or a new strip. */
static bool
hq4_ge_end(bus_space_tag_t st, bus_space_handle_t h,
    const struct hq4_material *m)
{
	const uint32_t end[] = {
		m->texture ? HQ4_GE_END_TSTRIP : HQ4_GE_END, HQ4_GE_TEX_OFF
	};
	if (m->flags == HQ4_LIT)
		return hq4_light_end(st, h, false);
	return hq4_ge_emit(st, h, end, __arraycount(end));
}

/*
 * The lit path only needs a normal and a position, each exactly two
 * pairs. Send them straight from the checked records. The remaining
 * FIFO budget belongs to this material group alone.
 */
static inline void
hq4_vec3(bus_space_tag_t st, bus_space_handle_t h, uint32_t token,
    const uint32_t *v)
{
	bus_space_write_8(st, h, IMPACTSR_CFIFO, (uint64_t)token << 32 | v[0]);
	bus_space_write_8(st, h, IMPACTSR_CFIFO, (uint64_t)v[1] << 32 | v[2]);
}

/* Each vertex occupies whole FIFO pairs. The GE defaults the fourth
 * component to one, so an opaque untextured vertex needs just RGB and
 * XYZ. Keep RGBA + XYZW(1) for other untextured vertices, and RGBA +
 * STPQ + XYZ for textures. Restore opaque state before the next clear. */
static bool
hq4_ge_materials(bus_space_tag_t st, bus_space_handle_t h,
    const struct hq4_frame *f, const struct hq4_vertex *v,
    const struct hq4_material *m, const struct hq4_image *images,
    const struct hq4_lighting *lights, int32_t min, int32_t max,
    const struct hq4_lists *lists)
{
	const uint32_t reset[] = { HQ4_GE_BLEND, 0, HQ4_GE_ZWRITE, 1 };
	uint32_t batch[HQ4_GE_FIFO_WORDS] __aligned(8);
	unsigned used = 0, remaining = 0, next = 0;
	const struct hq4_material *last = NULL;
	const struct hq4_vertex *prev = NULL;
	bool odd = true;

	for (unsigned i = 0; ; i++, v += 3, m++) {
		if (lists && next < lists->nruns && lists->runs[next].before == i) {
			if (last && (!hq4_ge_emit(st, h, batch, used) ||
			    !hq4_ge_end(st, h, last) ||
			    !hq4_ge_emit(st, h, reset, __arraycount(reset))))
				return false;
			last = NULL;
			used = 0;
			if (!hq4_ge_lists(st, h, lists, lights, images, &next, min, max))
				return false;
		}
		if (i == f->triangles)
			break;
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
			    !hq4_ge_end(st, h, last)))
				return false;
			used = 0;
			if (m->flags == HQ4_LIT) {
				remaining = 0;
				if (!hq4_light_begin(st, h, lights + m->texture - 1, NULL, 0))
					return false;
			} else {
				if (m->texture && !hq4_ge_bind(st, h,
				    &images[m->texture - 1]))
					return false;
				if (!hq4_ge_emit(st, h, begin, __arraycount(begin)))
					return false;
			}
			odd = true;
		} else if (m->texture && m->flags != HQ4_LIT) {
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
		if (m->flags == HQ4_LIT) {
			/* The normal remains current until the group ends.
			 * Use the last triangle actually sent in this strip. */
			const uint32_t *norm = last && last->flags == HQ4_LIT &&
			    last->texture == m->texture ? last->stq[2] : NULL;
			/* Reserve the worst case before the first write. */
			if (remaining < 3 * 8) {
				if (!hq4_fifo_empty(st, h))
					return false;
				remaining = HQ4_GE_FIFO_WORDS;
			}
			for (unsigned j = 0; j < 3; j++) {
				const uint32_t *n = m->stq[j];
				if (!norm || norm[0] != n[0] ||
				    norm[1] != n[1] || norm[2] != n[2]) {
					hq4_vec3(st, h, GE_NORMAL, n);
					norm = n;
					remaining -= 4;
				}
				hq4_vec3(st, h, HQ4_GE_VERTEX, v[j].rgb);
			}
			remaining -= 3 * 4;
			last = m;
			prev = v;
			continue;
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
	    !hq4_ge_end(st, h, last) ||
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
    const struct hq4_material *m, const struct hq4_image *images,
    const struct hq4_lighting *lights, int origin,
    const struct hq4_extent *area, const struct hq4_lists *lists)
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
	uint32_t batch[HQ4_GE_FIFO_WORDS] __aligned(8);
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
	if (m || lists)
		return hq4_ge_materials(st, h, f, v, m, images, lights,
		    min, max, lists);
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
    unsigned count, const struct hq4_lighting *lights,
    const struct hq4_extent *area, const struct hq4_lists *lists)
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
		if (!hq4_ge_strip(st, h, page, f, v, m, images, lights,
		    origin, area, lists))
			return false;
		page += HQ4_STRIP / HQ4_LINES * HQ4_TILES;
		origin -= (int)HQ4_STRIP;
	}
	return true;
}
