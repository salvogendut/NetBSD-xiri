/*	$NetBSD$	*/

/*
 * SGI OCTANE Personal Video (EVO). The option board carries its own
 * GIO-mode Bridge, two VGI1 chips and the decoder/scaler logic. Use the
 * first capture channel for 525-line input. The routing and
 * FPGA images must already be in place, as on the IRIS model. This driver
 * does not configure the FPGAs or drive a video output.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/device.h>
#include <sys/intr.h>
#include <sys/kthread.h>
#include <sys/mutex.h>
#include <sys/condvar.h>

#include <machine/autoconf.h>
#include <machine/machtype.h>
#include <machine/sysconf.h>

#include <dev/video_if.h>
#include <sgimips/dev/bridgereg.h>
#include <sgimips/dev/heartvar.h>
#include <sgimips/dev/evoreg.h>
#include <sgimips/dev/evoio.h>

#define EVO_WINDOW		0x01000000
#define EVO_VECTOR		24	/* after base I/O vectors 16..23 */
#define EVO_DIRECT		0x80000000U
/*
 * UYVY, two bytes per pixel. SGI uses 720 for digital and analogue NTSC
 * and 640 for the camera, with all 243 lines per field. Also support
 * 640x480, cropping the last three lines per field.
 */
static const struct evo_mode {
	unsigned width, height, start;
} evo_modes[] = {
	{ 720, 486, 0x110 },
	{ 640, 480, 0x114 },
	{ 640, 486, 0x114 },
};

#define EVO_MAX_FRAME		(720 * 486 * 2)
#define EVO_NPAGES		howmany(EVO_MAX_FRAME, VGI1_PAGE_SIZE)
#define EVO_BYTES		((1 + EVO_NPAGES) * VGI1_PAGE_SIZE)

struct evo_softc {
	device_t		sc_dev;
	device_t		sc_video;
	const struct evo_mode	*sc_mode;
	bus_space_tag_t		sc_st;
	bus_space_handle_t	sc_sh;
	bus_dma_tag_t		sc_dmat;
	bus_dma_segment_t	sc_seg;
	bus_dmamap_t		sc_map;
	void			*sc_data;
	uint64_t		sc_list;
	void			*sc_ih;
	kmutex_t		sc_lock;
	kcondvar_t		sc_cv;
	struct selinfo		sc_notify;
	bool			sc_control;
	bool			sc_watch;
	bool			sc_pending;
	bool			sc_open;
	bool			sc_running;
	bool			sc_ready;
	bool			sc_error;
	lwp_t			*sc_thread;
	unsigned		sc_port;
	unsigned		sc_taken;
	int			sc_frameno;
};

#define RD4(s, r)	bus_space_read_4((s)->sc_st, (s)->sc_sh, (r))
#define WR4(s, r, v)	bus_space_write_4((s)->sc_st, (s)->sc_sh, (r), (v))
#define RD8(s, r)	bus_space_read_8((s)->sc_st, (s)->sc_sh, (r))
#define WR8(s, r, v)	bus_space_write_8((s)->sc_st, (s)->sc_sh, (r), (v))

static int	evo_match(device_t, cfdata_t, void *);
static void	evo_attach(device_t, device_t, void *);
static void	evo_setup(device_t);
static int	evo_intr(void *);
static void	evo_thread(void *);
static const struct video_hw_if evo_hw_if;

CFATTACH_DECL_NEW(evo, sizeof(struct evo_softc), evo_match, evo_attach,
    NULL, NULL);

/*
 * Do not touch the GIO slots on a PCI Bridge. In particular, the system
 * Bridge has the same widget ID. The link can also be down or unpopulated.
 */
static bool
evo_widget(bus_space_tag_t st, bus_space_handle_t sh)
{
	static const bus_size_t gio[] = {
		EVO_VGI1_A, EVO_VGI1_B, EVO_BOARD, EVO_UNUSED
	};
	uint32_t id, product = 0;

	id = bus_space_read_4(st, sh, BRIDGE_WIDGET_ID);
	if (((id >> 12) & 0xffff) != BRIDGE_PART ||
	    ((id >> 1) & 0x7ff) != BRIDGE_MANUFACTURER ||
	    (bus_space_read_4(st, sh, BRIDGE_WIDGET_STATUS) &
	    BRIDGE_STATUS_PCI_MODE) != 0)
		return false;

	for (size_t i = 0; i < __arraycount(gio); i++) {
		product = product << 8 |
		    (bus_space_read_4(st, sh, gio[i] + 4) & 0x7f);
	}
	return product == EVO_PRODUCT;
}

static unsigned
evo_find(bus_space_tag_t st)
{
	bus_space_handle_t xbow, sh;
	unsigned found = 0;

	if (bus_space_map(st, XIO_WIDGET0_BASE, 0x400, 0, &xbow) != 0)
		return 0;
	if ((bus_space_read_4(st, xbow, XBOW_ID) & 0x0fffffff) != 1)
		goto out;

	/* Exclude HEART (8) and the system Bridge (15). */
	for (unsigned p = 9; p < 15; p++) {
		bus_size_t link = XBOW_LINK_BASE + (p - 8) * XBOW_LINK_STRIDE;
		uint32_t status = bus_space_read_4(st, xbow,
		    link + XBOW_LINK_STATUS);
		if (status == 0xffffffffU || !(status & XBOW_LINK_ALIVE))
			continue;
		if (bus_space_map(st, XIO_WIDGET0_BASE + p * EVO_WINDOW,
		    EVO_WINDOW, 0, &sh) != 0)
			continue;
		if (evo_widget(st, sh))
			found = p;
		bus_space_unmap(st, sh, EVO_WINDOW);
		if (found)
			break;
	}
out:
	bus_space_unmap(st, xbow, 0x400);
	return found;
}

static int
evo_match(device_t parent, cfdata_t cf, void *aux)
{
	const struct mainbus_attach_args *ma = aux;

	return mach_type == MACH_SGI_IP30 && ma->ma_addr == XIO_WIDGET0_BASE &&
	    evo_find(normal_memt) != 0;
}

/* The descriptor list and destination are private to the kernel. The first
 * 16K page holds the list, followed by enough whole pages for both fields.
 * Only addresses in the Bridge direct window are representable here. */
static int
evo_dma_alloc(struct evo_softc *sc)
{
	const int flags = BUS_DMA_NOWAIT;
	bus_dma_tag_t tag = sc->sc_dmat;
	uint64_t *table;
	bus_addr_t pa;
	int n, error;

	error = bus_dmamem_alloc(tag, EVO_BYTES, MAX(PAGE_SIZE, VGI1_PAGE_SIZE),
	    0, &sc->sc_seg, 1, &n, flags);
	if (error)
		return error;
	error = bus_dmamem_map(tag, &sc->sc_seg, n, EVO_BYTES, &sc->sc_data,
	    flags);
	if (error)
		goto free;
	error = bus_dmamap_create(tag, EVO_BYTES, 1, EVO_BYTES, 0,
	    flags, &sc->sc_map);
	if (error)
		goto unmap;
	error = bus_dmamap_load(tag, sc->sc_map, sc->sc_data, EVO_BYTES,
	    NULL, flags);
	if (error)
		goto destroy;
	pa = sc->sc_map->dm_segs[0].ds_addr;
	if (sc->sc_map->dm_nsegs != 1 || (pa & (VGI1_PAGE_SIZE - 1)) ||
	    pa > EVO_DIRECT - EVO_BYTES) {
		error = EFBIG;
		goto unload;
	}
	memset(sc->sc_data, 0, EVO_BYTES);
	sc->sc_list = EVO_DIRECT | pa;
	table = sc->sc_data;
	for (unsigned i = 0; i < EVO_NPAGES; i++)
		table[i] = sc->sc_list / VGI1_PAGE_SIZE + 1 + i;
	table[EVO_NPAGES - 1] |= VGI1_LAST_PAGE;
	return 0;
unload:
	bus_dmamap_unload(tag, sc->sc_map);
destroy:
	bus_dmamap_destroy(tag, sc->sc_map);
unmap:
	bus_dmamem_unmap(tag, sc->sc_data, EVO_BYTES);
free:
	bus_dmamem_free(tag, &sc->sc_seg, n);
	return error;
}

static void
evo_dma_free(struct evo_softc *sc)
{
	bus_dma_tag_t tag = sc->sc_dmat;

	bus_dmamap_unload(tag, sc->sc_map);
	bus_dmamap_destroy(tag, sc->sc_map);
	bus_dmamem_unmap(tag, sc->sc_data, EVO_BYTES);
	bus_dmamem_free(tag, &sc->sc_seg, 1);
}

/* Quiesce before enabling interrupts or returning an unfinished buffer. */
static void
evo_halt(struct evo_softc *sc)
{
	WR8(sc, VGI1_INTR_ENABLE, 0);
	WR8(sc, VGI1_TRIGGER, VGI1_TRIG_ABORT);
	WR8(sc, VGI1_STATUS, VGI1_EVENTS);
	(void)RD8(sc, VGI1_STATUS);
}

static void
evo_attach(device_t parent, device_t self, void *aux)
{
	struct evo_softc *sc = device_private(self);
	unsigned port, rev;

	sc->sc_dev = self;
	sc->sc_mode = &evo_modes[0];
	sc->sc_st = normal_memt;
	sc->sc_dmat = &sgimips_default_bus_dma_tag;
	port = evo_find(sc->sc_st);
	if (!port || bus_space_map(sc->sc_st, XIO_WIDGET0_BASE +
	    port * EVO_WINDOW, EVO_WINDOW, 0, &sc->sc_sh) != 0) {
		aprint_error(": cannot map Personal Video\n");
		return;
	}
	rev = RD4(sc, EVO_REVISION) & 0xff;
	aprint_normal(": OCTANE Personal Video rev %u, XIO widget %u\n",
	    rev, port);
	if (rev != 2) {
		aprint_error_dev(self, "unsupported revision\n");
		bus_space_unmap(sc->sc_st, sc->sc_sh, EVO_WINDOW);
		return;
	}
	/* mainbus can probe EVO before HEART installs its interrupt hooks. */
	sc->sc_port = port;
	config_defer(self, evo_setup);
}

static void
evo_setup(device_t self)
{
	struct evo_softc *sc = device_private(self);
	int error;

	if (device_find_by_driver_unit("heart", 0) == NULL ||
	    platform.intr_establish == NULL) {
		aprint_error_dev(self, "no HEART interrupt controller\n");
		goto unmap;
	}
	error = evo_dma_alloc(sc);
	if (error) {
		aprint_error_dev(self, "DMA allocation failed (%d)\n", error);
		goto unmap;
	}
	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_VM);
	cv_init(&sc->sc_cv, "evofrm");
	WR4(sc, BRIDGE_INTR_ENABLE, 0);
	evo_halt(sc);
	sc->sc_ih = platform.intr_establish(EVO_VECTOR, IPL_VM, evo_intr, sc);
	if (sc->sc_ih == NULL) {
		aprint_error_dev(self, "cannot establish HEART interrupt\n");
		goto cleanup;
	}
	sc->sc_video = video_attach_mi(&evo_hw_if, self, sc);
	if (sc->sc_video == NULL) {
		aprint_error_dev(self, "cannot attach video layer\n");
		heart_intr_disestablish(sc->sc_ih);
		goto cleanup;
	}

	selinit(&sc->sc_notify);
	WR4(sc, BRIDGE_DIRECT_MAP, BRIDGE_HEART_WIDGET <<
	    BRIDGE_DIRECT_WIDGET_SHIFT);
	WR4(sc, BRIDGE_INTR_DEST_UPPER, BRIDGE_HEART_WIDGET << 16);
	WR4(sc, BRIDGE_INTR_DEST_LOWER, BRIDGE_HEART_INTR_ADDR);
	WR4(sc, BRIDGE_INTR_HOST0 + EVO_VGI1_PIN * BRIDGE_INTR_HOST_STRIDE,
	    EVO_VECTOR);
	WR4(sc, BRIDGE_INTR_MODE, RD4(sc, BRIDGE_INTR_MODE) |
	    __BIT(EVO_VGI1_PIN));
	WR4(sc, BRIDGE_INTR_ENABLE, __BIT(EVO_VGI1_PIN));
	prop_dictionary_set_uint32(device_properties(self), "evo-revision",
	    RD4(sc, EVO_REVISION) & 0xff);
	prop_dictionary_set_uint32(device_properties(self), "vgi1-id",
	    RD8(sc, EVO_VGI1_A) & 0xff);
	prop_dictionary_set_uint32(device_properties(self), "xio-widget",
	    sc->sc_port);
	return;

cleanup:
	cv_destroy(&sc->sc_cv);
	mutex_destroy(&sc->sc_lock);
	evo_dma_free(sc);
unmap:
	bus_space_unmap(sc->sc_st, sc->sc_sh, EVO_WINDOW);
}

/* The first field of a 525-line signal supplies the lower line of each
 * pair. Request the same list for both fields, displaced by one line for
 * field one. The stride skips the other field's line after each write. */
static void
evo_first(struct evo_softc *sc)
{
	WR8(sc, VGI1_OFFSET, 0);
	WR8(sc, VGI1_PAGES, sc->sc_list | VGI1_LINE_DOWN);
	WR8(sc, VGI1_TRIGGER, VGI1_TRIG_ON);
}

static void
evo_arm(struct evo_softc *sc)
{
	KASSERT(mutex_owned(&sc->sc_lock));
	sc->sc_taken = 0;
	sc->sc_ready = sc->sc_error = false;
	/* On reopen we may have stopped in the middle of a pair. */
	if (RD8(sc, VGI1_STATUS) & VGI1_STAT_SECOND)
		evo_first(sc);
	WR8(sc, VGI1_INTR_ENABLE, VGI1_EVENTS);
}

static int
evo_intr(void *arg)
{
	struct evo_softc *sc = arg;
	uint64_t s;

	mutex_enter(&sc->sc_lock);
	s = RD8(sc, VGI1_STATUS);
	if (!(s & VGI1_EVENTS)) {
		mutex_exit(&sc->sc_lock);
		return 0;
	}
	if (!sc->sc_running) {
		evo_halt(sc);
		mutex_exit(&sc->sc_lock);
		return 1;
	}

	if (s & VGI1_STAT_ERROR)
		sc->sc_error = true;
	if (s & VGI1_STAT_TAKEN) {
		if (sc->sc_taken == 0 && !(s & VGI1_STAT_SECOND)) {
			/* The page register is free for field two. */
			WR8(sc, VGI1_OFFSET, 0);
			WR8(sc, VGI1_PAGES, sc->sc_list);
			sc->sc_taken++;
		} else if (sc->sc_taken == 1 && (s & VGI1_STAT_SECOND)) {
			WR8(sc, VGI1_TRIGGER, 0);
			sc->sc_taken++;
		} else {
			sc->sc_error = true;
		}
	} else if ((s & (VGI1_STAT_FIELD | VGI1_STAT_SECOND)) ==
	    (VGI1_STAT_FIELD | VGI1_STAT_SECOND) && sc->sc_taken == 0) {
		evo_first(sc);
	}

	/* A delayed field-one DONE can coincide with field-two TAKEN. */
	if (sc->sc_error || (sc->sc_taken == 2 && (s & VGI1_STAT_DONE) &&
	    !(s & VGI1_STAT_MOVING))) {
		evo_halt(sc);
		sc->sc_ready = true;
		cv_signal(&sc->sc_cv);
	} else {
		WR8(sc, VGI1_STATUS, s & VGI1_EVENTS);
	}
	mutex_exit(&sc->sc_lock);
	return 1;
}

/* video(4) takes a sleep mutex and copies the frame. Leave DMA stopped
 * during that copy. Stop joins this thread before the stream is released. */
static void
evo_thread(void *arg)
{
	struct evo_softc *sc = arg;
	struct video_payload payload = {
		.data = (uint8_t *)sc->sc_data + VGI1_PAGE_SIZE,
		.size = sc->sc_mode->width * sc->sc_mode->height * 2,
		.end_of_frame = true
	};
	bool deliver;

	bus_dmamap_sync(sc->sc_dmat, sc->sc_map, 0, VGI1_PAGE_SIZE,
	    BUS_DMASYNC_PREWRITE);
	mutex_enter(&sc->sc_lock);
	while (sc->sc_running) {
		bus_dmamap_sync(sc->sc_dmat, sc->sc_map, VGI1_PAGE_SIZE,
		    payload.size, BUS_DMASYNC_PREREAD);
		evo_arm(sc);
		while (sc->sc_running && !sc->sc_ready)
			cv_wait(&sc->sc_cv, &sc->sc_lock);
		deliver = sc->sc_running && !sc->sc_error;
		mutex_exit(&sc->sc_lock);

		bus_dmamap_sync(sc->sc_dmat, sc->sc_map, VGI1_PAGE_SIZE,
		    payload.size, BUS_DMASYNC_POSTREAD);
		if (deliver) {
			payload.frameno = sc->sc_frameno;
			video_submit_payload(sc->sc_video, &payload);
			sc->sc_frameno ^= 1;
		}
		mutex_enter(&sc->sc_lock);
		if (deliver && sc->sc_watch && !sc->sc_pending) {
			sc->sc_pending = true;
			selnotify(&sc->sc_notify, POLLIN | POLLRDNORM, NOTE_SUBMIT);
		}
	}
	mutex_exit(&sc->sc_lock);
	bus_dmamap_sync(sc->sc_dmat, sc->sc_map, 0, VGI1_PAGE_SIZE,
	    BUS_DMASYNC_POSTWRITE);
	kthread_exit(0);
}

static int
evo_start(void *addr)
{
	struct evo_softc *sc = addr;
	/* Scaler line and pixel counts, input then output, low bytes first. */
	const struct evo_mode *mode = sc->sc_mode;
	const uint16_t scale[] = { 244, mode->width, 244, mode->width };
	const unsigned stride = 2 * mode->width;
	uint64_t field = (uint64_t)(mode->height / 2) << 16 | 0x11;
	int error;

	if (sc->sc_thread != NULL)
		return EBUSY;
	evo_halt(sc);
	for (unsigned i = 0; i < sizeof(scale); i++) {
		bus_space_write_1(sc->sc_st, sc->sc_sh, EVO_SCALER_INDEX, i);
		bus_space_write_1(sc->sc_st, sc->sc_sh, EVO_SCALER_DATA,
		    scale[i / 2] >> ((i % 2) * 8));
	}
	WR8(sc, VGI1_SETUP, VGI1_CAPTURE_422);
	WR8(sc, VGI1_HORIZONTAL, (stride << 16) | mode->start);
	WR8(sc, VGI1_VERTICAL, (field << 32) | field);
	WR8(sc, VGI1_STRIDE, stride);
	sc->sc_frameno = 0;
	sc->sc_running = true;
	error = kthread_create(PRI_NONE, KTHREAD_MUSTJOIN | KTHREAD_MPSAFE,
	    NULL, evo_thread, sc, &sc->sc_thread, "%s", device_xname(sc->sc_dev));
	if (error)
		sc->sc_running = false;
	return error;
}

static int
evo_stop(void *addr)
{
	struct evo_softc *sc = addr;

	if (sc->sc_thread == NULL)
		return 0;
	mutex_enter(&sc->sc_lock);
	sc->sc_running = false;
	evo_halt(sc);
	cv_signal(&sc->sc_cv);
	mutex_exit(&sc->sc_lock);
	kthread_join(sc->sc_thread);
	sc->sc_thread = NULL;
	return 0;
}

static const char *
evo_name(void *addr)
{
	return "evo";
}

static const char *
evo_bus(void *addr)
{
	return "XIO";
}

/* The board has a single capture queue. Do not mix frames or formats
 * between simultaneous native opens. */
static int
evo_open(void *addr, int flags)
{
	struct evo_softc *sc = addr;

	if (sc->sc_open)
		return EBUSY;
	sc->sc_open = true;
	return 0;
}

static void
evo_close(void *addr)
{
	struct evo_softc *sc = addr;

	sc->sc_mode = &evo_modes[0];
	sc->sc_open = false;
}

static int
evo_format(const struct evo_mode *mode, struct video_format *fmt)
{
	memset(fmt, 0, sizeof(*fmt));
	fmt->pixel_format = VIDEO_FORMAT_UYVY;
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->aspect_x = 4;
	fmt->aspect_y = 3;
	fmt->stride = 2 * mode->width;
	fmt->sample_size = fmt->stride * mode->height;
	fmt->interlace_flags = VIDEO_INTERLACE_ON;
	return 0;
}

static int
evo_enum_format(void *addr, uint32_t index, struct video_format *fmt)
{
	if (index >= __arraycount(evo_modes))
		return EINVAL;
	return evo_format(&evo_modes[index], fmt);
}

static int
evo_get_format(void *addr, struct video_format *fmt)
{
	struct evo_softc *sc = addr;

	return evo_format(sc->sc_mode, fmt);
}

static const struct evo_mode *
evo_select(const struct video_format *fmt)
{
	if (fmt->width == 0 || fmt->width > 680)
		return &evo_modes[0];
	return &evo_modes[fmt->height > 483 ? 2 : 1];
}

static int
evo_try_format(void *addr, struct video_format *fmt)
{
	return evo_format(evo_select(fmt), fmt);
}

static int
evo_set_format(void *addr, struct video_format *fmt)
{
	struct evo_softc *sc = addr;

	if (sc->sc_thread != NULL)
		return EBUSY;
	sc->sc_mode = evo_select(fmt);
	return evo_get_format(sc, fmt);
}

static int
evo_input(void *addr, struct video_input *vi)
{
	memset(vi, 0, sizeof(*vi));
	strlcpy(vi->name, "Personal Video", sizeof(vi->name));
	vi->type = VIDEO_INPUT_TYPE_CAMERA;
	vi->standards = VIDEO_STANDARD_NTSC_M;
	return 0;
}

static int
evo_enum_input(void *addr, uint32_t index, struct video_input *vi)
{
	return index == 0 ? evo_input(addr, vi) : EINVAL;
}

static int
evo_set_input(void *addr, struct video_input *vi)
{
	return evo_enum_input(addr, vi->index, vi);
}

static int
evo_rate(void *addr, struct video_fract *rate)
{
	rate->numerator = 1001;
	rate->denominator = 30000;
	return 0;
}

static const struct video_hw_if evo_hw_if = {
	.open = evo_open,
	.close = evo_close,
	.get_devname = evo_name,
	.get_businfo = evo_bus,
	.enum_format = evo_enum_format,
	.get_format = evo_get_format,
	.set_format = evo_set_format,
	.try_format = evo_try_format,
	.enum_input = evo_enum_input,
	.get_input = evo_input,
	.set_input = evo_set_input,
	.start_transfer = evo_start,
	.stop_transfer = evo_stop,
	.get_framerate = evo_rate,
	.set_framerate = evo_rate,
};

/*
 * Keep the control descriptor separate from video(4). The local video
 * service selects on this fd even when there are no clients. Polling a
 * video(4) reader would start DMA and turn the camera on at login.
 */
static int
evoctl_open(dev_t dev, int flags, int fmt, struct lwp *l)
{
	device_t dv = device_find_by_driver_unit_acquire("evo", minor(dev));
	int error = 0;

	if (dv == NULL)
		return ENXIO;
	struct evo_softc *sc = device_private(dv);
	if (sc->sc_video == NULL) {
		device_release(dv);
		return ENXIO;
	}
	mutex_enter(&sc->sc_lock);
	if (sc->sc_control)
		error = EBUSY;
	else
		sc->sc_control = true;
	mutex_exit(&sc->sc_lock);
	device_release(dv);
	return error;
}

static int
evoctl_close(dev_t dev, int flags, int fmt, struct lwp *l)
{
	device_t dv = device_find_by_driver_unit_acquire("evo", minor(dev));

	if (dv == NULL)
		return ENXIO;
	struct evo_softc *sc = device_private(dv);
	mutex_enter(&sc->sc_lock);
	sc->sc_control = sc->sc_watch = sc->sc_pending = false;
	mutex_exit(&sc->sc_lock);
	device_release(dv);
	return 0;
}

static int
evoctl_poll(dev_t dev, int events, struct lwp *l)
{
	device_t dv = device_find_by_driver_unit_acquire("evo", minor(dev));
	int ready = 0;

	if (dv == NULL)
		return POLLHUP;
	struct evo_softc *sc = device_private(dv);
	mutex_enter(&sc->sc_lock);
	if (events & (POLLIN | POLLRDNORM)) {
		if (sc->sc_pending)
			ready = events & (POLLIN | POLLRDNORM);
		else
			selrecord(l, &sc->sc_notify);
	}
	mutex_exit(&sc->sc_lock);
	device_release(dv);
	return ready;
}

static int
evoctl_ioctl(dev_t dev, u_long cmd, void *data, int flags, struct lwp *l)
{
	device_t dv = device_find_by_driver_unit_acquire("evo", minor(dev));
	int error = 0;

	if (dv == NULL)
		return ENXIO;
	struct evo_softc *sc = device_private(dv);
	mutex_enter(&sc->sc_lock);
	switch (cmd) {
	case EVOIOC_WATCH:
		sc->sc_watch = *(uint32_t *)data != 0;
		sc->sc_pending = false;
		break;
	case EVOIOC_READY:
		*(uint32_t *)data = sc->sc_pending;
		sc->sc_pending = false;
		break;
	default:
		error = EPASSTHROUGH;
		break;
	}
	mutex_exit(&sc->sc_lock);
	device_release(dv);
	return error;
}

const struct cdevsw evoctl_cdevsw = {
	.d_open = evoctl_open,
	.d_close = evoctl_close,
	.d_read = noread,
	.d_write = nowrite,
	.d_ioctl = evoctl_ioctl,
	.d_stop = nostop,
	.d_tty = notty,
	.d_poll = evoctl_poll,
	.d_mmap = nommap,
	.d_kqfilter = nokqfilter,
	.d_discard = nodiscard,
	.d_flag = D_OTHER | D_MPSAFE,
};
