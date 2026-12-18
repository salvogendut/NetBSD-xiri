/* Same pair of triangles in two windows, with depth testing off and on. */
#include <sys/param.h>
#include <sys/bus.h>
#include "hq4_pio.h"
#include "hq4_gl.h"

bool ip30gfx_gl(bus_space_tag_t, bus_addr_t);

/* Binary32 literals keep floating point out of the kernel. */
static bool
scene(bus_space_tag_t st, bus_space_handle_t h, unsigned x, unsigned y,
    bool depth)
{
	const uint32_t words[] = {
		HQ4_GE_WINDOW, x | (y << 16), 0x11, 0,
		0, 0, 0, 0, 0, 0, (x << 16) | (x + 399),
		(y << 16) | (y + 299), HQ4_GE_FRONT, 0, 0, 0,
		HQ4_GE_VIEWPORT, 0, 0, 400, 300,
		HQ4_GE_MATRIX, 0x1701, HQ4_GE_IDENTITY,
		HQ4_GE_ORTHO, 0, 0x43c80000, 0, 0x43960000,
		0xbf800000, HQ4_GE_ONE,
		HQ4_GE_MATRIX, 0x1700, HQ4_GE_IDENTITY,
		HQ4_GE_SHADE, 0x1d00,
		HQ4_GE_ZTEST, depth,
		HQ4_GE_BACKGROUND, 0, HQ4_GE_ONE, 0, HQ4_GE_ONE,
		HQ4_GE_CLEAR, HQ4_GE_CLEAR_Z,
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
		HQ4_GE_END, HQ4_GE_IDENTITY,
	};
	CTASSERT(__arraycount(words) % 2 == 0);
	return hq4_ge_emit(st, h, words, __arraycount(words)) &&
	    hq4_ge_idle(st, h);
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
