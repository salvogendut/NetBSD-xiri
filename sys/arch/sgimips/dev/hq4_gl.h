/* GE11 commands for the emulated Octane's HQ4 interface. */
#ifndef _IP30_HQ4_GL_H_
#define _IP30_HQ4_GL_H_

#define HQ4_GE_TOKEN(t, n)	(((t) << 8) | (4 * (n)))
#define HQ4_GE_VERTEX		HQ4_GE_TOKEN(0x00, 3)
#define HQ4_GE_COLOUR		HQ4_GE_TOKEN(0x02, 3)
#define HQ4_GE_CLEAR		HQ4_GE_TOKEN(0x15, 0)
#define HQ4_GE_TRIANGLES	HQ4_GE_TOKEN(0x1a, 0)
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

struct hq4_vertex;
struct hq4_frame;
bool hq4_frame_valid(const struct hq4_frame *);
bool hq4_vertices_valid(const struct hq4_vertex *, unsigned);
bool hq4_ge_draw(bus_space_tag_t, bus_space_handle_t, uint32_t,
    const struct hq4_frame *, const struct hq4_vertex *);

#endif
