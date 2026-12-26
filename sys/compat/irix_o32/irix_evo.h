#ifndef _COMPAT_IRIX_O32_EVO_H_
#define _COMPAT_IRIX_O32_EVO_H_

#define IRIX_EVO_INIT	0x7664000aU
/* Explicit, pointer-free requests for the local SGI service adapter. */
#define XIRI_EVO_WATCH	0x78650001U
#define XIRI_EVO_READY	0x78650002U
#define XIRI_EVO_FORMAT	0x78650003U

int irix_evo_info(struct file *, void *, register_t *);
int irix_evo_ioctl(int, unsigned long, void *, register_t *);

#endif
