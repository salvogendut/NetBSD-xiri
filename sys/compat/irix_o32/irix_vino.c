/* SGI Indy VINO 32-bit device queries used by the video server. */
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

#include <arch/sgimips/dev/vinoio.h>
#include <compat/irix_o32/irix_vino.h>
#include <compat/irix_o32/irix_evo.h>

struct irix_vino_query {
	uint32_t board, buffer, length;
};

struct irix_vino_info {
	char name[16];
	uint32_t size, unit, flags, version;
};
CTASSERT(sizeof(struct irix_vino_query) == 12);
CTASSERT(sizeof(struct irix_vino_info) == 32);

struct irix_vino_control {
	int32_t id, value, node;
};

struct irix_vino_nodes {
	int32_t source, drain;
};

struct irix_vino_setup {
	struct irix_vino_nodes nodes;
	int32_t channel, format, timing;
};

CTASSERT(sizeof(struct irix_vino_nodes) == 8);
CTASSERT(sizeof(struct irix_vino_setup) == 20);

static int
irix_vino_connection(file_t *fp, unsigned long cmd, void *arg)
{
	struct irix_vino_setup sg = { 0 };
	struct vino_route route = { 0 };
	int error;

	error = copyin(arg, &sg, cmd == IRIX_VINO_SETUP ? sizeof(sg) :
	    sizeof(sg.nodes));
	if (error)
		return error;
	if (sg.nodes.source != 0)
		return EOPNOTSUPP;	/* only the digital input is wired */
	if (cmd == IRIX_VINO_DESTROY) {
		route.drain = sg.nodes.drain;
		return (*fp->f_ops->fo_ioctl)(fp, VINOIOC_DISCONNECT, &route);
	}

	route.channel = sg.channel;
	error = (*fp->f_ops->fo_ioctl)(fp, VINOIOC_CONNECT, &route);
	if (error)
		return error == EBUSY ? EINVAL : error;
	sg.nodes.drain = route.drain;
	sg.channel = route.channel;
	sg.format = 0;		/* digital IndyCam */
	sg.timing = 0;		/* NTSC */
	error = copyout(&sg, arg, sizeof(sg));
	if (error)
		(void)(*fp->f_ops->fo_ioctl)(fp, VINOIOC_DISCONNECT,
		    &route);
	return error;
}

static int
irix_vino_write_access(struct vnode *vp)
{
	int error;

	vn_lock(vp, LK_SHARED | LK_RETRY);
	error = VOP_ACCESS(vp, VWRITE, curlwp->l_cred);
	VOP_UNLOCK(vp);
	return error;
}

static int
irix_vino_control(file_t *fp, unsigned long cmd, void *arg, bool camera)
{
	struct irix_vino_control sg;
	struct v4l2_control vc = { 0 };
	bool set = cmd == IRIX_VINO_SETCONTROL;
	int error;

	error = copyin(arg, &sg, sizeof(sg));
	if (error)
		return error;
	if (sg.node != 0)	/* digital source */
		return EOPNOTSUPP;
	switch (sg.id) {
	case 15:	/* Digital input switch: 0 = IndyCam, 1 = CCIR 601 */
		if (!set || sg.value != 0)
			return EOPNOTSUPP;
		if (!camera)
			return ENXIO;
		/* Native capture is already wired to this input. Apply the
		 * same write-access check as the adjustable camera controls. */
		return (fp->f_flag & FWRITE) ? 0 :
		    irix_vino_write_access(fp->f_vnode);
	case 100:
		vc.id = V4L2_CID_AUTOGAIN;
		break;
	case 102:
		vc.id = V4L2_CID_AUTO_WHITE_BALANCE;
		break;
	case 105:
		vc.id = V4L2_CID_GAIN;
		break;
	default:
		return EOPNOTSUPP;
	}
	if (set)
		vc.value = sg.value;
	if (set && (fp->f_flag & FWRITE) == 0) {
		/* SGI videod opens the control device read-only. Check the
		 * caller's write access to this vnode before each hardware
		 * change. Keep the open file's flags intact. */
		struct vnode *vp = fp->f_vnode;
		error = irix_vino_write_access(vp);
		if (error == 0)
			error = VOP_IOCTL(vp, VIDIOC_S_CTRL, &vc, FWRITE,
			    curlwp->l_cred);
	} else {
		error = (*fp->f_ops->fo_ioctl)(fp,
		    set ? VIDIOC_S_CTRL : VIDIOC_G_CTRL, &vc);
	}
	if (error == 0 && !set) {
		sg.value = vc.value;
		error = copyout(&sg, arg, sizeof(sg));
	}
	return error == EPASSTHROUGH ? ENOTTY : error;
}

int
irix_vino_ioctl(int fd, unsigned long cmd, void *arg, register_t *rval)
{
	const struct irix_vino_info info = {
		.name = "vino",
		.size = sizeof(info),
		.version = 3
	};
	struct irix_vino_query query;
	struct vino_events events;
	uint8_t status[5] = { 0 };
	device_t vino;
	bool camera;
	file_t *fp;
	int error = ENOTTY;

	if ((fp = fd_getfile(fd)) == NULL)
		return EBADF;
	/* Both boards implement the SGI video board query, but their
	 * response structures and all other controls differ. */
	if (cmd == IRIX_VID_GETBOARDINFO && fp->f_type == DTYPE_VNODE &&
	    fp->f_vnode->v_type == VCHR &&
	    major(fp->f_vnode->v_rdev) == devsw_name2chr("evoctl", NULL, 0)) {
		error = irix_evo_info(fp, arg, rval);
		goto out;
	}
	if (fp->f_type != DTYPE_VNODE || fp->f_vnode->v_type != VCHR ||
	    major(fp->f_vnode->v_rdev) != devsw_name2chr("vinoctl", NULL, 0))
		goto out;
	if ((fp->f_flag & FREAD) == 0) {
		error = EBADF;
		goto out;
	}
	vino = device_find_by_driver_unit_acquire("vino",
	    minor(fp->f_vnode->v_rdev));
	if (vino == NULL)
		goto out;
	if (!prop_dictionary_get_bool(device_properties(vino), "indycam-present",
	    &camera))
		goto release;

	switch (cmd) {
	case IRIX_VINO_SETUP:
	case IRIX_VINO_DESTROY:
		error = irix_vino_connection(fp, cmd, arg);
		if (error == 0)
			*rval = 0;
		break;
	case IRIX_VID_GETBOARDINFO:
		error = copyin(arg, &query, sizeof(query));
		if (error == 0) {
			size_t len = uimin(query.length, sizeof(info));
			error = copyout(&info, (void *)(uintptr_t)query.buffer, len);
			if (error == 0)
				*rval = len;
		}
		break;
	case IRIX_VINO_GETCONTROL:
	case IRIX_VINO_SETCONTROL:
		error = irix_vino_control(fp, cmd, arg, camera);
		if (error == 0)
			*rval = 0;
		break;
	case XIRI_VINO_WATCH_CAPTURE:
	case IRIX_VINO_SETEVENTMASK:
		error = copyin(arg, &events.mask, sizeof(events.mask));
		if (!error)
			error = (*fp->f_ops->fo_ioctl)(fp, cmd == IRIX_VINO_SETEVENTMASK ?
			    VINOIOC_SETEVENTMASK : VINOIOC_WATCH_CAPTURE, &events.mask);
		if (!error)
			*rval = 0;
		break;
	case IRIX_VINO_GETEVENTS:
		error = (*fp->f_ops->fo_ioctl)(fp, VINOIOC_GETEVENTS, &events);
		if (!error)
			error = copyout(&events, arg, sizeof(events));
		if (!error)
			*rval = 0;
		break;
	case IRIX_VINO_GETSTATUS:
		/* Composite and S-video have no native capture route. The
		 * fifth byte is the live digital-input status. */
		status[4] = camera;
		error = copyout(status, arg, sizeof(status));
		if (error == 0)
			*rval = 0;
		break;
	}
release:
	device_release(vino);
out:
	fd_putfile(fd);
	return error;
}
