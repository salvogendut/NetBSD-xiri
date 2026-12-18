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

#define HQ4IO_PRESENT	_IOW('W', 240, struct hq4_frame)

#endif
