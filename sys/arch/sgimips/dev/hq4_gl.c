/* HQ4 context and geometry commands for the IRIS Octane model. */
#include <sys/param.h>
#include <sys/bus.h>
#include <sys/systm.h>
#include <sgimips/gio/impactreg.h>
#include "hq4_pio.h"
#include "hq4_gl.h"

#define HQ4_CONTEXT	0x011000
#define HQ4_PENDING	0x011020
#define HQ4_ACK		0x011028
#define HQ4_IMAGE	0x120400
#define HQ4_SWITCH	0x130500
#define HQ4_SELECTED	0x00080000
#define HQ4_LOADED	0x10000000

bool
hq4_ge_idle(bus_space_tag_t st, bus_space_handle_t h)
{
	bus_space_barrier(st, h, IMPACTSR_CFIFO, 8, BUS_SPACE_BARRIER_WRITE);
	return hq4_wait(st, h, IMPACTSR_DMABUSY, IMPACT_HQ_BUSY_UPLOAD, NULL);
}

static bool
hq4_ge_ack(bus_space_tag_t st, bus_space_handle_t h, uint32_t bit)
{
	for (unsigned i = 0; i < 10000; i++) {
		if (bus_space_read_4(st, h, HQ4_PENDING) & bit) {
			bus_space_write_4(st, h, HQ4_ACK, bit);
			return true;
		}
		delay(10);
	}
	return false;
}

/*
 * Sole context for one board. IRIS models the GE token protocol without
 * the real board's microcode download. Keep this opt-in for emulation.
 * Window, masks and buffer pointers are set explicitly before each draw.
 */
bool
hq4_ge_init(bus_space_tag_t st, bus_space_handle_t h, bus_addr_t base)
{
	static const uint32_t image[63] = {
		[0] = 0xc, [1] = 0x80000000, [3] = 0x11,
		[11] = HQ4_WIDTH - 1, [12] = HQ4_HEIGHT - 1,
		[13] = HQ4_GE_FRONT, [16] = 1, [17] = 1,
	};
	bus_space_handle_t data, sel;
	bool ok = false;

	if (!hq4_ge_idle(st, h) ||
	    bus_space_map(st, base + HQ4_IMAGE, 4, 0, &data))
		return false;
	if (bus_space_map(st, base + HQ4_SWITCH, 4, 0, &sel))
		goto unmap;
	bus_space_write_4(st, h, HQ4_CONTEXT, 0);
	bus_space_write_4(st, sel, 0, 0x4fc);
	if (hq4_ge_ack(st, h, HQ4_SELECTED)) {
		for (unsigned i = 0; i < __arraycount(image); i++)
			bus_space_write_4(st, data, 0, image[i]);
		bus_space_barrier(st, data, 0, 4, BUS_SPACE_BARRIER_WRITE);
		ok = hq4_ge_ack(st, h, HQ4_LOADED) && hq4_ge_idle(st, h);
	}
	bus_space_unmap(st, sel, 4);
unmap:
	bus_space_unmap(st, data, 4);
	return ok;
}

/* Pairs of 32-bit words. Stay below the high-water mark per burst. */
bool
hq4_ge_emit(bus_space_tag_t st, bus_space_handle_t h, const uint32_t *words,
    unsigned n)
{
	if (n & 1)
		return false;
	while (n) {
		const unsigned burst = MIN(n, HQ4_GE_FIFO_WORDS);
		const uint32_t *end = words + burst;
		if (!hq4_fifo_empty(st, h))
			return false;
		/* Big-endian aligned command pairs can use one load.
		 * Short setup arrays only guarantee 32-bit alignment. */
		if (BYTE_ORDER == BIG_ENDIAN && ((uintptr_t)words & 7) == 0) {
			while (words != end) {
				const uint64_t *p = (const uint64_t *)words;
				bus_space_write_8(st, h, IMPACTSR_CFIFO, *p);
				words += 2;
			}
		} else {
			while (words != end) {
				bus_space_write_8(st, h, IMPACTSR_CFIFO,
				    (uint64_t)words[0] << 32 | words[1]);
				words += 2;
			}
		}
		n -= burst;
	}
	return true;
}
