#ifndef _COMPAT_IRIX_O32_VINO_H_
#define _COMPAT_IRIX_O32_VINO_H_

#define IRIX_VID_GETBOARDINFO 0x76640002U
#define IRIX_VINO_SETUP       0x76690000U
#define IRIX_VINO_DESTROY     0x76690001U
#define IRIX_VINO_GETCONTROL  0x76690007U
#define IRIX_VINO_SETCONTROL  0x76690008U
#define IRIX_VINO_GETSTATUS   0x7669000bU

int irix_vino_ioctl(int, unsigned long, void *, register_t *);

#endif
