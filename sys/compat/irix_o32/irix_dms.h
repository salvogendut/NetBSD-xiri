#ifndef _COMPAT_IRIX_O32_DMS_H_
#define _COMPAT_IRIX_O32_DMS_H_

#define IRIX_DMS_POOL_CREATE	0x64660001U
#define IRIX_DMS_POOL_ATTACH	0x64660002U
#define IRIX_DMS_POOL_MAP	0x64660006U
#define IRIX_DMS_BLOCK_ALLOC	0x64660101U
#define IRIX_DMS_BLOCK_ATTACH	0x64660102U
#define IRIX_DMS_BLOCK_RELEASE	0x64660103U
#define IRIX_DMS_BLOCK_MAP	0x64660104U
#define IRIX_DMS_CHECK_ABI	0x64660301U
#define IRIX_DMS_ADD_POLL	0x64660302U
#define IRIX_DMS_DEL_POLL	0x64660303U
#define IRIX_DMS_VERSION	0x64660305U

int irix_dms_init(void);
int irix_dms_quiesce(void);
void irix_dms_resume(void);
void irix_dms_fini(void);
int irix_dms_ioctl(int, unsigned long, uint32_t, register_t *);

#endif
