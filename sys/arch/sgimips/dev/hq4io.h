/* Private wsdisplay interface for the emulated Octane. Fixed o32/n64 ABI. */
#ifndef _SGIMIPS_DEV_HQ4IO_H_
#define _SGIMIPS_DEV_HQ4IO_H_

#include <sys/ioccom.h>

#define HQ4_FRAME_VERSION	1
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

#define HQ4IO_SCENE		_IOW('W', 242, struct hq4_scene)
#define HQ4IO_MATERIALS	_IOW('W', 241, struct hq4_material_frame)
#define HQ4IO_PRESENT	_IOW('W', 240, struct hq4_frame)

#endif
