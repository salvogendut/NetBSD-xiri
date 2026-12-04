#ifndef _COMPAT_IRIX_O32_DMS_H_
#define _COMPAT_IRIX_O32_DMS_H_

#define IRIX_DMS_POOL_CREATE	0x64660001U
#define IRIX_DMS_POOL_ATTACH	0x64660002U
#define IRIX_DMS_POOL_MAP	0x64660006U
#define IRIX_DMS_BLOCK_ALLOC	0x64660101U
#define IRIX_DMS_BLOCK_ATTACH	0x64660102U
#define IRIX_DMS_BLOCK_RELEASE	0x64660103U
#define IRIX_DMS_BLOCK_MAP	0x64660104U
#define IRIX_DMS_FIFO_CREATE	0x64660201U
#define IRIX_DMS_FIFO_ATTACH	0x64660202U
#define IRIX_DMS_FIFO_ENQ	0x64660204U
#define IRIX_DMS_FIFO_DEQ	0x64660205U
#define IRIX_DMS_FIFO_GETUSER	0x64660206U
#define IRIX_DMS_FIFO_SETUSER	0x64660207U
#define IRIX_DMS_FIFO_NFILLED	0x64660208U
/* Xiri local video service extension, only on the supervisor descriptor. */
#define XIRI_DMS_FOR_PEER	0x78640001U
#define XIRI_DMS_CHECK_ID	0x78640002U
#define IRIX_DMS_CHECK_ABI	0x64660301U
#define IRIX_DMS_ADD_POLL	0x64660302U
#define IRIX_DMS_DEL_POLL	0x64660303U
#define IRIX_DMS_VERSION	0x64660305U

/* Microsecond count at this byte offset in the read-only clock page. */
#define IRIX_CLOCK_OFFSET 4

int irix_dms_init(void);
int irix_dms_quiesce(void);
void irix_dms_resume(void);
void irix_dms_fini(void);
int irix_dms_ioctl(int, unsigned long, uint32_t, register_t *);

#endif
