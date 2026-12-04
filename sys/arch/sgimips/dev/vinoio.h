/* Control-device requests for reserving a logical IndyCam input route. */
#ifndef _SGIMIPS_DEV_VINOIO_H_
#define _SGIMIPS_DEV_VINOIO_H_

#include <sys/ioccom.h>

struct vino_route {
	int channel;	/* 0 or 1, or 2 to request either channel */
	int drain;	/* allocated logical output */
	uint64_t cookie;	/* allocation identity for conditional rollback */
};
#define VINOIOC_CONNECT	_IOWR('V', 0, struct vino_route)
#define VINOIOC_DISCONNECT	_IOW('V', 1, struct vino_route)

struct vino_events {
	uint32_t mask;
	uint32_t pending;
};
#define VINOIOC_SETEVENTMASK	_IOW('V', 2, uint32_t)
/* The registered drain receives readiness after video(4) takes a frame. */
#define VINO_EVENT_FRAME	0x40
#define VINOIOC_WATCH_CAPTURE	_IOW('V', 4, int)
#define VINOIOC_GETEVENTS	_IOR('V', 3, struct vino_events)

#endif
