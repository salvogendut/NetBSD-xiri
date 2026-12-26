/* Capture notifications on the OCTANE Personal Video control node. */
#ifndef _SGIMIPS_DEV_EVOIO_H_
#define _SGIMIPS_DEV_EVOIO_H_

#include <sys/types.h>
#include <sys/ioccom.h>

#define EVOIOC_WATCH	_IOW('E', 1, uint32_t)	/* enable or disable */
#define EVOIOC_READY	_IOR('E', 2, uint32_t)	/* consume pending flag */

#endif
