/* OCTANE Personal Video queries and capture controls for SGI videod. */
#include <sys/param.h>
#include <sys/conf.h>
#include <sys/device.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/videoio.h>
#include <sys/vnode.h>
#include <miscfs/specfs/specdev.h>

#include <arch/sgimips/dev/evoio.h>
#include <compat/irix_o32/irix_evo.h>

/* ABI measured on IRIX 6.5.30f, Personal Video revision 2.0. */
struct irix_evo_info {
	char name[16];
	uint32_t size, sw_rev, board_rev, vgi_rev, type, pad;
	uint64_t vgi_id;
	uint32_t csc_rev[3], reserved;
};
CTASSERT(sizeof(struct irix_evo_info) == 64);

int
irix_evo_info(file_t *fp, void *arg, register_t *rval)
{
	struct irix_evo_info info = {
		.name = "evo", .size = sizeof(info), .sw_rev = 0x11,
		.type = 5, .csc_rev = { 3, 3, 3 }
	};
	struct {
		uint32_t board, buffer, length;
	} query;
	uint32_t vgi;
	size_t len;
	int error;

	if (!(fp->f_flag & FREAD))
		return EBADF;
	error = copyin(arg, &query, sizeof(query));
	if (error)
		return error;
	if (query.board != 0)
		return ENXIO;
	device_t dev = device_find_by_driver_unit_acquire("evo",
	    minor(fp->f_vnode->v_rdev));
	if (dev == NULL)
		return ENXIO;
	prop_dictionary_t props = device_properties(dev);
	if (!prop_dictionary_get_uint32(props, "evo-revision", &info.board_rev) ||
	    !prop_dictionary_get_uint32(props, "vgi1-id", &vgi))
		error = ENXIO;
	device_release(dev);
	if (error)
		return error;
	info.vgi_id = vgi;
	len = uimin(query.length, sizeof(info));
	error = copyout(&info, (void *)(uintptr_t)query.buffer, len);
	if (!error)
		*rval = len;
	return error;
}

/* The service can only select a supported NTSC capture width on the
 * underlying EVO video(4) reader it has already opened read/write. */
static int
irix_evo_format(file_t *fp, uint32_t width)
{
	struct v4l2_capability cap = { 0 };
	struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
	struct v4l2_pix_format *pix = &fmt.fmt.pix;
	int error;

	if (!(fp->f_flag & FWRITE))
		return EBADF;
	if (width != 640 && width != 720)
		return EINVAL;
	error = (*fp->f_ops->fo_ioctl)(fp, VIDIOC_QUERYCAP, &cap);
	if (error)
		return error;
	if (strcmp((char *)cap.driver, "evo") != 0)
		return ENOTTY;
	pix->width = width;
	pix->height = 486;
	pix->pixelformat = V4L2_PIX_FMT_UYVY;
	error = (*fp->f_ops->fo_ioctl)(fp, VIDIOC_S_FMT, &fmt);
	if (error)
		return error;
	if (pix->width != width || pix->height != 486 ||
	    pix->pixelformat != V4L2_PIX_FMT_UYVY)
		return EINVAL;
	return 0;
}

int
irix_evo_ioctl(int fd, unsigned long cmd, void *arg, register_t *rval)
{
	const char *driver = cmd == XIRI_EVO_FORMAT ? "video" : "evoctl";
	uint32_t value = 0;
	file_t *fp;
	int error = ENOTTY;

	if ((fp = fd_getfile(fd)) == NULL)
		return EBADF;
	if (fp->f_type != DTYPE_VNODE || fp->f_vnode->v_type != VCHR ||
	    major(fp->f_vnode->v_rdev) != devsw_name2chr(driver, NULL, 0))
		goto out;
	if (!(fp->f_flag & FREAD)) {
		error = EBADF;
		goto out;
	}

	switch (cmd) {
	case IRIX_EVO_INIT:
		/* A successful control open already verified attachment. */
		error = 0;
		break;
	case XIRI_EVO_WATCH:
	case XIRI_EVO_FORMAT:
		error = copyin(arg, &value, sizeof(value));
		if (!error)
			error = cmd == XIRI_EVO_FORMAT ?
			    irix_evo_format(fp, value) :
			    (*fp->f_ops->fo_ioctl)(fp, EVOIOC_WATCH, &value);
		break;
	case XIRI_EVO_READY:
		error = (*fp->f_ops->fo_ioctl)(fp, EVOIOC_READY, &value);
		if (!error)
			error = copyout(&value, arg, sizeof(value));
		break;
	}
	if (!error)
		*rval = 0;
out:
	fd_putfile(fd);
	return error;
}
