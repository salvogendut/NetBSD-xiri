/* Private wsdisplay interface for the emulated Octane. Fixed o32/n64 ABI. */
#ifndef _SGIMIPS_DEV_HQ4IO_H_
#define _SGIMIPS_DEV_HQ4IO_H_

#include <sys/ioccom.h>

#define HQ4_FRAME_VERSION	1
/* Optional bit in frame.version for all submission formats. The
 * driver may retain colour on the board until a CPU mapping needs it.
 * The display server can retry without this bit on older kernels. */
#define HQ4_FRAME_DEFER		0x80000000U
#define HQ4_MAX_TRIANGLES	8192
#define HQ4_DEPTH_LESS		1
#define HQ4_DEPTH_LEQUAL	3

/* Binary32 bit patterns in host byte order. No user-supplied commands.
 * Positions are normalized device coordinates, with -1 at the lower
 * left and at the near plane. All colour components are in [0,1].
 */
struct hq4_vertex {
	uint32_t xyz[3];
	uint32_t rgb[3];
};

/* Each submission replaces one complete, opaque, top-origin window.
 * Clear depth is 1. Triangles are smooth shaded and write depth.
 */
struct hq4_frame {
	uint64_t vertices;	/* user address of 3 * triangles vertices */
	uint32_t version;
	uint32_t triangles;
	uint32_t x, y, width, height;
	uint32_t clear[3];
	uint32_t depth;
};

/*
 * Optional extension. The first member has the v1 layout, with version 2.
 * Materials are in triangle order. Texture zero disables sampling; 1..2
 * select a packed, level-zero RGBA8 image (0xRRGGBBAA, t = 0 first).
 * Coordinates are (s/w, t/w, q/w). Filters use repeat on both axes.
 * Neither dimension may exceed HQ4_MAX_SIDE for this version.
 */
#define HQ4_MATERIAL_VERSION	2
#define HQ4_MAX_TEXTURES	2
#define HQ4_MAX_SIDE		256
#define HQ4_FILTER_NEAREST	0
#define HQ4_FILTER_LINEAR	1
#define HQ4_SRC_ALPHA		1	/* source over, non-premultiplied */
#define HQ4_KEEP_Z		2	/* test depth without writing */

struct hq4_texture {
	uint64_t texels;
	uint16_t width, height;	/* powers of two, at least 2 */
	uint32_t filter;
};

struct hq4_material {
	uint32_t flags, texture;
	uint32_t alpha[3], stq[3][3];
};

struct hq4_material_frame {
	struct hq4_frame frame;
	uint64_t materials;	/* user address of triangles materials */
	struct hq4_texture textures[HQ4_MAX_TEXTURES];
};

/* Version 3 keeps the material and texel formats. All images must fit
 * together in four TRAMs, including page padding. A channel with two
 * identical nibbles can be stored in four bits without any loss.
 * The kernel chooses the representation and assigns all pages.
 */
#define HQ4_SCENE_VERSION	3
#define HQ4_SCENE_TRIANGLES	32768
#define HQ4_SCENE_TEXTURES	32
#define HQ4_SCENE_SIDE		1024
#define HQ4_IMAGE_TEXELS	(128 * 1024)
#define HQ4_SCENE_TEXELS	(2 * 1024 * 1024)

struct hq4_scene {
	struct hq4_frame frame;
	uint64_t materials;
	struct hq4_texture textures[HQ4_SCENE_TEXTURES];
};

/* Version 4 adds opaque triangles lit and transformed by GE11. The
 * window remains a complete scene. For HQ4_LIT only, the material's
 * texture field selects a 1-based lighting record. Vertex xyz[1] is
 * projected Y for depth strip selection. Set xyz[0] and xyz[2] to zero.
 * rgb holds object position and stq holds the object normal. Alpha must
 * be one. Lighting combines one directional light and one point light
 * with precomputed RGB material products and normal normalization.
 * Matrix, position and normal magnitudes are bounded by 65536. The
 * model-view matrix is affine. Colours and shininess are in [0,1] and
 * [0,128] respectively.
 * All other triangles have the unchanged version 3 representation.
 */
#define HQ4_LIT_VERSION		4
#define HQ4_LIT			4
#define HQ4_MAX_LIGHTING	128

struct hq4_light {
	uint32_t position[3], ambient[3], diffuse[3], specular[3];
};

struct hq4_lighting {
	uint32_t view[16], projection[16];	/* column major */
	uint32_t emission[3], shininess;
	struct hq4_light source[2];	/* eye space, directional then point */
};

struct hq4_lit_scene {
	struct hq4_scene scene;
	uint64_t lighting;	/* user address of count lighting records */
	/*
	 * On success the driver returns the resident texture generation.
	 * Resubmit it only for identical texels in identical slots. The
	 * driver checks the layout and uses the supplied copies if the
	 * generation has expired. Pass zero with new texels.
	 */
	uint64_t generation;
	uint32_t count, reserved;
};

/*
 * Version 5 interleaves immutable, lit triangle lists with the regular
 * version 4 triangles. The lists only supply data. All opcodes, DMA
 * addresses and transfer lengths are generated inside the driver.
 *
 * The triangle counts in frame and in this extension are independent.
 * A list-only scene may have no ordinary triangles. A run appears before
 * the ordinary triangle at "before" (frame.triangles means at the end).
 * Runs with the same insertion point execute in array order. Projected Y
 * hints in [-1,1] select depth strips, never the clear or a memory address.
 */
#define HQ4_LIST_VERSION	5
#define HQ4_LIST_RUNS		2048
#define HQ4_LIST_TRIANGLES	34816
#define HQ4_LIST_TEXTRIANGLES	4096
/* Replays may use the same object storage more than once. Cap mapped
 * triangles independently to bound the number of DMA words per pass. */
#define HQ4_LIST_REPLAY		(HQ4_LIST_TRIANGLES + HQ4_LIST_TEXTRIANGLES)
#define HQ4_LIST_CCW		1	/* front in bottom-up GL coordinates */
#define HQ4_LIST_TWO_SIDE	2	/* light both faces */
#define HQ4_LIST_OPEN		4	/* keep both, light front only */

struct hq4_object_vertex {
	uint32_t xyz[3], normal[3];
};

struct hq4_mapped_vertex {
	struct hq4_object_vertex v;
	uint32_t stq[3];		/* before perspective division */
};

struct hq4_list_run {
	uint32_t before;
	uint32_t first, count;	/* offset and length in object triangles */
	uint32_t light;		/* one-based version 4 lighting index */
	uint32_t texture;	/* zero or one-based image for mapped data */
	uint32_t flags;
	uint32_t low, high;	/* conservative projected Y bounds */
};

struct hq4_list_scene {
	struct hq4_lit_scene lit;
	uint64_t objects;	/* 3 * triangles object-space vertices */
	uint64_t mapped;	/* 3 * textured hq4_mapped_vertex records */
	uint64_t runs;		/* nruns hq4_list_run records */
	/*
	 * Submit zero for new geometry. Success returns a nonzero
	 * generation covering both arrays. On a hit the driver ignores
	 * their addresses. After eviction retry with zero on ESTALE.
	 * The transform, lighting, images and runs may change on a hit.
	 */
	uint64_t compiled;
	uint32_t triangles, textured, nruns, reserved;
};

/*
 * Version 6 uses the same validated vertex bank as version 5. All runs
 * are textured triangle strips lit by two directional lights. The
 * storage size is still a count of triples. A run starts at vertex
 * "first" and emits count triangles from count + 2 consecutive vertices.
 * Use no untextured list storage or two-sided lighting. Ordinary triangles
 * may still be inserted before, between and after strips as in v5.
 */
#define HQ4_STRIP_VERSION	6
#define HQ4_STRIP_BLEND		8	/* source alpha over destination */
#define HQ4_STRIP_KEEP_Z	16	/* test, but do not write depth */
#define HQ4_STRIP_VERTICES	(3 * HQ4_LIST_TEXTRIANGLES)

struct hq4_strip_scene {
	struct hq4_list_scene lists;
	uint32_t alpha[HQ4_MAX_LIGHTING];	/* binary32 diffuse alpha */
};

/* Read-only. Older drivers return ENOTTY. */
#define HQ4_CAP_LISTS		0x00000001
#define HQ4_CAP_STRIPS		0x00000002
#define HQ4IO_STRIPS		_IOWR('W', 246, struct hq4_strip_scene)
#define HQ4IO_CAPS		_IOR('W', 245, uint32_t)
#define HQ4IO_LISTS		_IOWR('W', 244, struct hq4_list_scene)
#define HQ4IO_LIT		_IOWR('W', 243, struct hq4_lit_scene)
#define HQ4IO_SCENE		_IOW('W', 242, struct hq4_scene)
#define HQ4IO_MATERIALS	_IOW('W', 241, struct hq4_material_frame)
#define HQ4IO_PRESENT	_IOW('W', 240, struct hq4_frame)

#endif
