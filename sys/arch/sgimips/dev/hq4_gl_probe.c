/*
 * Draw the same two triangles in two windows. The left uses precomputed
 * colours and window coordinates. On the right GE11 rotates and lights
 * object-space vertices, then tests their depth.
 */
#include <sys/param.h>
#include <sys/bus.h>
#include "hq4_pio.h"
#include "hq4_gl.h"

bool ip30gfx_gl(bus_space_tag_t, bus_addr_t);

/* GE11 tokens used only by the boot diagnostic. */
#define GE_NORMAL		HQ4_GE_TOKEN(0x07, 3)
#define GE_LIGHTING_ON		HQ4_GE_TOKEN(0x0d, 0)
#define GE_LIGHTING_OFF		HQ4_GE_TOKEN(0x0e, 0)
#define GE_MATERIAL		HQ4_GE_TOKEN(0x11, 6)
#define GE_LIGHT_DIFFUSE	HQ4_GE_TOKEN(0x13, 5)
#define GE_LOAD_MATRIX		HQ4_GE_TOKEN(0x2b, 16)
#define GE_LIGHT_POSITION	HQ4_GE_TOKEN(0x4f, 5)
#define GE_MODEL_AMBIENT	HQ4_GE_TOKEN(0x57, 4)
#define GE_LIGHT_ON		HQ4_GE_TOKEN(0x71, 1)
#define GE_LIGHT_OFF		HQ4_GE_TOKEN(0xa0, 1)
#define GE_NORMALIZE		HQ4_GE_TOKEN(0xa3, 1)

/* Binary32 literals keep floating point out of the kernel. */
static bool
scene(bus_space_tag_t st, bus_space_handle_t h, unsigned x, unsigned y,
    bool depth)
{
	const uint32_t setup[] = {
		HQ4_GE_WINDOW, x | (y << 16), 0x11, 0,
		0, 0, 0, 0, 0, 0, (x << 16) | (x + 399),
		(y << 16) | (y + 299), HQ4_GE_FRONT, 0, 0, 0,
		HQ4_GE_VIEWPORT, 0, 0, 400, 300,
		HQ4_GE_MATRIX, 0x1701, HQ4_GE_IDENTITY,
		HQ4_GE_ORTHO, 0, 0x43c80000, 0, 0x43960000,
		0xbf800000, HQ4_GE_ONE,
		HQ4_GE_MATRIX, 0x1700, HQ4_GE_IDENTITY,
		HQ4_GE_SHADE, 0x1d01,
		HQ4_GE_ZTEST, depth,
		HQ4_GE_BACKGROUND, 0, HQ4_GE_ONE, 0, HQ4_GE_ONE,
		HQ4_GE_CLEAR, HQ4_GE_CLEAR_Z, HQ4_GE_IDENTITY,
	};
	static const uint32_t unlit[] = {
		/* Blue at z = +0.5. */
		HQ4_GE_TRIANGLES, HQ4_GE_COLOUR, 0, 0, HQ4_GE_ONE,
		HQ4_GE_VERTEX, 0x42480000, 0x42480000, 0x3f000000,
		HQ4_GE_VERTEX, 0x437a0000, 0x42480000, 0x3f000000,
		HQ4_GE_VERTEX, 0x43160000, 0x437a0000, 0x3f000000,
		HQ4_GE_END,
		/* Red at z = -0.5. */
		HQ4_GE_TRIANGLES, HQ4_GE_COLOUR, HQ4_GE_ONE, 0, 0,
		HQ4_GE_VERTEX, 0x42c80000, 0x42200000, 0xbf000000,
		HQ4_GE_VERTEX, 0x43af0000, 0x42200000, 0xbf000000,
		HQ4_GE_VERTEX, 0x43610000, 0x43820000, 0xbf000000,
		HQ4_GE_END,
	};
	static const uint32_t lit[] = {
		/* White material with blue +Z and red +X eye-space lights. */
		GE_MODEL_AMBIENT, 0, 0, 0, HQ4_GE_ONE,
		GE_MATERIAL, 0x408, 0x1201,
		    HQ4_GE_ONE, HQ4_GE_ONE, HQ4_GE_ONE, HQ4_GE_ONE,
		GE_LIGHT_POSITION, 0, 0, 0, HQ4_GE_ONE, 0,
		GE_LIGHT_DIFFUSE, 0, 0, 0, HQ4_GE_ONE, HQ4_GE_ONE,
		GE_LIGHT_POSITION, 1, HQ4_GE_ONE, 0, 0, 0,
		GE_LIGHT_DIFFUSE, 1, HQ4_GE_ONE, 0, 0, HQ4_GE_ONE,
		GE_LIGHT_ON, 0, GE_LIGHT_ON, 1,
		GE_NORMALIZE, 1, GE_LIGHTING_ON,
		/* Column-major model view maps (x,y,z) to (200+z,150+y,-x). */
		GE_LOAD_MATRIX,
		    0, 0, 0xbf800000, 0,
		    0, HQ4_GE_ONE, 0, 0,
		    HQ4_GE_ONE, 0, 0, 0,
		    0x43480000, 0x43160000, 0, HQ4_GE_ONE,
		/*
		 * Rotate -X to +Z for the near triangle and +Z to +X
		 * for the far one. The half-length normals require
		 * normalisation to reproduce the unlit colours.
		 */
		HQ4_GE_TRIANGLES,
		GE_NORMAL, 0xbf000000, 0, 0,
		HQ4_GE_VERTEX, 0xbf000000, 0xc2c80000, 0xc3160000,
		HQ4_GE_VERTEX, 0xbf000000, 0xc2c80000, 0x42480000,
		HQ4_GE_VERTEX, 0xbf000000, 0x42c80000, 0xc2480000,
		GE_NORMAL, 0, 0, 0x3f000000,
		HQ4_GE_VERTEX, 0x3f000000, 0xc2dc0000, 0xc2c80000,
		HQ4_GE_VERTEX, 0x3f000000, 0xc2dc0000, 0x43160000,
		HQ4_GE_VERTEX, 0x3f000000, 0x42dc0000, 0x41c80000,
		HQ4_GE_END, GE_LIGHTING_OFF,
		GE_LIGHT_OFF, 0, GE_LIGHT_OFF, 1,
		GE_NORMALIZE, 0, HQ4_GE_IDENTITY,
	};

	CTASSERT(__arraycount(setup) % 2 == 0);
	CTASSERT(__arraycount(unlit) % 2 == 0);
	CTASSERT(__arraycount(lit) % 2 == 0);
	if (!hq4_ge_emit(st, h, setup, __arraycount(setup)))
		return false;
	if (depth) {
		if (!hq4_ge_emit(st, h, lit, __arraycount(lit)))
			return false;
	} else if (!hq4_ge_emit(st, h, unlit, __arraycount(unlit)))
		return false;
	return hq4_ge_idle(st, h);
}

bool
ip30gfx_gl(bus_space_tag_t st, bus_addr_t base)
{
	bus_space_handle_t h;
	bool ok;

	if (bus_space_map(st, base, HQ4_REG_SIZE, 0, &h))
		return false;
	ok = hq4_fifo_empty(st, h);
	if (ok) {
		hq4_setup(st, h);
		hq4_rectangle(st, h, 0, 0, HQ4_WIDTH, HQ4_HEIGHT, 0x21354b);
		ok = hq4_ge_init(st, h, base) &&
		    scene(st, h, 200, 362, false) &&
		    scene(st, h, 680, 362, true);
	}
	bus_space_unmap(st, h, HQ4_REG_SIZE);
	return ok;
}
