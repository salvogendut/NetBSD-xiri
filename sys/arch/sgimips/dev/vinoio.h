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

#endif
