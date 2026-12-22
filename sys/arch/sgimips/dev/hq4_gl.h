/* GE11 commands for the emulated Octane's HQ4 interface. */
#ifndef _IP30_HQ4_GL_H_
#define _IP30_HQ4_GL_H_

#include "hq4io.h"

/* Maximum command burst following an empty FIFO check. */
#define HQ4_GE_FIFO_WORDS	64

#define HQ4_GE_TOKEN(t, n)	(((t) << 8) | (4 * (n)))
#define HQ4_GE_VERTEX		HQ4_GE_TOKEN(0x00, 3)
#define HQ4_GE_VERTEX4		HQ4_GE_TOKEN(0x00, 4)
#define HQ4_GE_COLOUR		HQ4_GE_TOKEN(0x02, 3)
#define HQ4_GE_COLOUR4		HQ4_GE_TOKEN(0x02, 4)
#define HQ4_GE_STPQ		HQ4_GE_TOKEN(0x08, 4)
#define HQ4_GE_TEX_ON		HQ4_GE_TOKEN(0x0b, 0)
#define HQ4_GE_TEX_OFF		HQ4_GE_TOKEN(0x0c, 0)
#define HQ4_GE_SCISSOR		HQ4_GE_TOKEN(0x39, 4)
#define HQ4_GE_SCISSOR_TEST	HQ4_GE_TOKEN(0x6e, 1)
#define HQ4_GE_ZWRITE		HQ4_GE_TOKEN(0x3c, 1)
#define HQ4_GE_BLEND_FUNC	HQ4_GE_TOKEN(0x3f, 2)
#define HQ4_GE_BLEND		HQ4_GE_TOKEN(0x65, 1)
#define HQ4_GE_SHADOW		HQ4_GE_TOKEN(0x7c, 2)
#define HQ4_GE_SAVE_RSS		HQ4_GE_TOKEN(0xd2, 5)
#define HQ4_GE_RESTORE_RSS	HQ4_GE_TOKEN(0xd3, 0)
#define HQ4_GE_SHADOW_IDX	HQ4_GE_TOKEN(0xec, 4)
#define HQ4_GE_PIXELS(n)	(0x80000000U | ((n) * 4))
#define HQ4_GE_CLEAR		HQ4_GE_TOKEN(0x15, 0)
#define HQ4_GE_TRIANGLES	HQ4_GE_TOKEN(0x1a, 0)
#define HQ4_GE_TSTRIP		HQ4_GE_TOKEN(0x1b, 0)
#define HQ4_GE_END_TSTRIP	HQ4_GE_TOKEN(0x25, 0)
#define HQ4_GE_END		HQ4_GE_TOKEN(0x24, 0)
#define HQ4_GE_MATRIX		HQ4_GE_TOKEN(0x2a, 1)
#define HQ4_GE_IDENTITY		HQ4_GE_TOKEN(0x2c, 0)
#define HQ4_GE_VIEWPORT		HQ4_GE_TOKEN(0x33, 4)
#define HQ4_GE_ORTHO		HQ4_GE_TOKEN(0x35, 6)
#define HQ4_GE_ZFUNC		HQ4_GE_TOKEN(0x43, 1)
#define HQ4_GE_SHADE		HQ4_GE_TOKEN(0x47, 1)
#define HQ4_GE_CLEAR_Z		HQ4_GE_TOKEN(0x4a, 0)
#define HQ4_GE_ZTEST		HQ4_GE_TOKEN(0x66, 1)
#define HQ4_GE_BACKGROUND	HQ4_GE_TOKEN(0xba, 4)
#define HQ4_GE_WINDOW		HQ4_GE_TOKEN(0xe4, 15)

#define HQ4_GE_ONE		0x3f800000U
#define HQ4_GE_BACK		0x080U
#define HQ4_GE_FRONT		0x240U

bool hq4_ge_init(bus_space_tag_t, bus_space_handle_t, bus_addr_t);
bool hq4_ge_emit(bus_space_tag_t, bus_space_handle_t, const uint32_t *,
    unsigned);
bool hq4_ge_idle(bus_space_tag_t, bus_space_handle_t);

#define HQ4_GE_BAND		16
/* Half-open X intervals in window coordinates, one per top-down band. */
struct hq4_extent {
	unsigned left, right;
};

struct hq4_image {
	struct hq4_texture texture;
	uint32_t *pixels;
	unsigned page;
	bool compact, resident;
};

/* Normal and XYZ, or STPQ, normal and XYZW. Each DMA range is aligned. */
#define HQ4_LIST_WORDS		24
#define HQ4_MAPPED_WORDS	42
#define HQ4_MAPPED_BASE		(HQ4_LIST_TRIANGLES * HQ4_LIST_WORDS)
#define HQ4_LIST_BYTES		((HQ4_MAPPED_BASE + \
				    HQ4_LIST_TEXTRIANGLES * HQ4_MAPPED_WORDS) * 4)

struct hq4_lists {
	const struct hq4_list_run *runs;
	const uint32_t *alpha; /* v6 strips only */
	unsigned nruns;
	unsigned offset;	/* byte offset in the device list pool */
};

struct hq4_run_stats {
	unsigned triangles, textured, blended, images;
};

bool hq4_runs_valid(const struct hq4_list_scene *, const struct hq4_list_run *,
    const uint32_t *, struct hq4_run_stats *);
bool hq4_objects_valid(const struct hq4_object_vertex *, unsigned,
    const struct hq4_mapped_vertex *, unsigned);
void hq4_compile(uint32_t *, const struct hq4_object_vertex *, unsigned,
    const struct hq4_mapped_vertex *, unsigned);

bool hq4_frame_valid(const struct hq4_frame *, unsigned);
bool hq4_texture_valid(const struct hq4_texture *, unsigned);
bool hq4_lighting_valid(const struct hq4_lighting *, unsigned);
bool hq4_materials_valid(const struct hq4_frame *, const struct hq4_material *,
    const struct hq4_texture *, unsigned, unsigned *, unsigned *,
    const struct hq4_vertex *, unsigned, unsigned *, unsigned);
bool hq4_vertices_valid(const struct hq4_vertex *, unsigned);
bool hq4_ge_layout(struct hq4_image *, unsigned, const struct hq4_image *);
bool hq4_ge_draw(bus_space_tag_t, bus_space_handle_t, uint32_t,
    const struct hq4_frame *, const struct hq4_vertex *,
    const struct hq4_material *, const struct hq4_image *, unsigned,
    const struct hq4_lighting *, const struct hq4_extent *,
    const struct hq4_lists *);

#endif
