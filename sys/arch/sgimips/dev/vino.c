/*	$NetBSD$	*/

/*
 * Driver for the SGI VINO (Video In, No Out) capture ASIC on the Indy.
 *
 * VINO is an integrated GIO-bus video capture engine: a programmable
 * descriptor-chain DMA controller fed by either the Philips SAA7191 decoder
 * (analog composite / S-video) or the digital IndyCam (through the CDMC on
 * channel A's D1 input).  This driver captures 640x480 UYVY frames from the
 * digital input into host memory and hands them to the video(4) layer, so a
 * native NetBSD process can read SGI IndyCam / test-pattern frames through
 * /dev/video0.
 *
 * Only channel A is driven, interleaving even and odd fields into one frame,
 * matching the register programming the IRIX 6.5 VINO driver uses.
 */

#include <sys/cdefs.h>
__KERNEL_RCSID(0, "$NetBSD$");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/device.h>
#include <sys/fcntl.h>
#include <sys/kmem.h>
#include <sys/bus.h>
#include <sys/intr.h>
#include <sys/kthread.h>
#include <sys/mutex.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/condvar.h>

#include <machine/autoconf.h>
#include <machine/machtype.h>

#include <sys/videoio.h>
#include <dev/video_if.h>

#include <sgimips/dev/vinoreg.h>
#include <sgimips/dev/vinoio.h>

/* Capture geometry.  UYVY (YUV 4:2:2), two bytes per pixel. */
#define	VINO_WIDTH	640
#define	VINO_HEIGHT	480
#define	VINO_BPP	2
#define	VINO_STRIDE	(VINO_WIDTH * VINO_BPP)
#define	VINO_FRAMESZ	(VINO_STRIDE * VINO_HEIGHT)
#define	VINO_DMA_PAGE	4096	/* bytes addressed by one VINO descriptor */
#define	VINO_NPAGES	(VINO_FRAMESZ / VINO_DMA_PAGE)	/* one descriptor per device page */
#define	VINO_NDESC	(VINO_NPAGES + 1)		/* + terminating STOP */

struct vino_softc {
	device_t		sc_dev;
	bus_space_tag_t		sc_st;
	bus_space_handle_t	sc_sh;
	bus_dma_tag_t		sc_dmat;
	void			*sc_ih;

	device_t		sc_videodev;
	bool			sc_indycam;
	bool			sc_control_open;
	uint32_t		sc_event_mask;
	uint64_t		sc_watched_route;
	bool			sc_capture_ready;
	struct selinfo		sc_capture_sel;
	struct vino_route	sc_routes[2];	/* zero cookie marks a free drain */
	uint64_t		sc_route_cookie;
	kmutex_t		sc_i2c_lock;	/* serialize camera controls */

	/* Frame buffer: VINO DMAs captured pixels here (coherent mapping). */
	bus_dmamap_t		sc_fb_map;
	bus_dma_segment_t	sc_fb_segs[VINO_NPAGES];
	int			sc_fb_nsegs;
	uint8_t			*sc_fb;

	/* Descriptor table: one 32-bit page pointer per frame-buffer page. */
	bus_dmamap_t		sc_dt_map;
	bus_dma_segment_t	sc_dt_seg;
	uint32_t		*sc_dt;		/* kva */
	bus_addr_t		sc_dt_pa;	/* physical, for VINO */

	bool			sc_running;
	int			sc_frameno;
	int			sc_fields;	/* fields since last frame */

	/* Frame hand-off from the interrupt to the delivery thread.  The
	 * video(4) stream lock is adaptive, so it must never be taken in hard
	 * interrupt context: on a uniprocessor the interrupt can preempt
	 * read() while it holds that lock and then spin on it forever. */
	kmutex_t		sc_lock;	/* spin, IPL_VM */
	kcondvar_t		sc_cv;
	lwp_t			*sc_thread;
	bool			sc_frame_ready;
};

static int	vino_match(device_t, cfdata_t, void *);
static void	vino_attach(device_t, device_t, void *);
static int	vino_intr(void *);
static void	vino_thread(void *);
static void	vino_reset(struct vino_softc *);
static int	vino_alloc_dma(struct vino_softc *);
static void	vino_arm(struct vino_softc *);

/* video(4) hardware interface. */
static int	vino_open(void *, int);
static void	vino_close(void *);
static const char *vino_get_devname(void *);
static const char *vino_get_businfo(void *);
static int	vino_enum_format(void *, uint32_t, struct video_format *);
static int	vino_get_format(void *, struct video_format *);
static int	vino_set_format(void *, struct video_format *);
static int	vino_try_format(void *, struct video_format *);
static int	vino_control_desc(void *, struct video_control_desc_group *);
static int	vino_get_control(void *, struct video_control_group *);
static int	vino_set_control(void *, const struct video_control_group *);
static int	vino_enum_input(void *, uint32_t, struct video_input *);
static int	vino_get_input(void *, struct video_input *);
static int	vino_set_input(void *, struct video_input *);
static int	vino_start_transfer(void *);
static int	vino_stop_transfer(void *);
static int	vino_get_framerate(void *, struct video_fract *);
static int	vino_set_framerate(void *, struct video_fract *);

CFATTACH_DECL_NEW(vino, sizeof(struct vino_softc),
    vino_match, vino_attach, NULL, NULL);

static const struct video_hw_if vino_hw_if = {
	.open = vino_open,
	.close = vino_close,
	.get_devname = vino_get_devname,
	.get_businfo = vino_get_businfo,
	.enum_format = vino_enum_format,
	.get_format = vino_get_format,
	.set_format = vino_set_format,
	.try_format = vino_try_format,
	.get_control_desc_group = vino_control_desc,
	.get_control_group = vino_get_control,
	.set_control_group = vino_set_control,
	.enum_input = vino_enum_input,
	.get_input = vino_get_input,
	.set_input = vino_set_input,
	.start_transfer = vino_start_transfer,
	.stop_transfer = vino_stop_transfer,
	.get_framerate = vino_get_framerate,
	.set_framerate = vino_set_framerate,
};

#define	VINO_READ(sc, r)	bus_space_read_4((sc)->sc_st, (sc)->sc_sh, (r))
#define	VINO_WRITE(sc, r, v)	bus_space_write_4((sc)->sc_st, (sc)->sc_sh, (r), (v))

static int
vino_match(device_t parent, cfdata_t cf, void *aux)
{
	struct mainbus_attach_args *ma = aux;
	bus_space_handle_t sh;
	uint32_t rev;

	if (mach_type != MACH_SGI_IP22)
		return 0;
	if (ma->ma_addr != 0x1f080000)
		return 0;

	/* The window is VINO on the Indy and the EISA bus on the Indigo2;
	 * probe the revision register to tell them apart (VINO reads 0xb0). */
	if (bus_space_map(normal_memt, ma->ma_addr, VINO_REG_SIZE, 0, &sh) != 0)
		return 0;
	rev = bus_space_read_4(normal_memt, sh, VINO_REV_ID);
	bus_space_unmap(normal_memt, sh, VINO_REG_SIZE);

	if ((rev & 0xf0) != 0xb0)
		return 0;

	return 1;
}

/* Poll a single I2C byte/STOP, including the slave's acknowledgement. */
static bool
vino_i2c_wait(struct vino_softc *sc, uint32_t mask)
{
	for (unsigned i = 0; i < 1000; i++) {
		uint32_t status = VINO_READ(sc, VINO_I2C_CONTROL);
		if (status & VINO_I2C_ERROR)
			return false;
		if ((status & mask) == 0)
			return true;
		delay(1);
	}
	return false;
}

static bool
vino_i2c_write(struct vino_softc *sc, uint8_t byte)
{
	VINO_WRITE(sc, VINO_I2C_DATA, byte);
	return vino_i2c_wait(sc, VINO_I2C_BUSY | VINO_I2C_NACK);
}

/* Select an IndyCam register. Stop before changing bus direction. */
static bool
vino_cdmc_address(struct vino_softc *sc, uint8_t address)
{
	VINO_WRITE(sc, VINO_I2C_CONTROL, 0);
	if (!vino_i2c_wait(sc, VINO_I2C_NOT_IDLE))
		return false;
	VINO_WRITE(sc, VINO_I2C_CONTROL, VINO_I2C_NOT_IDLE | VINO_I2C_HOLD);
	return vino_i2c_write(sc, address);
}

static int
vino_cdmc_read(struct vino_softc *sc, uint8_t reg, uint8_t *value)
{
	int error = EIO;

	if (vino_cdmc_address(sc, INDYCAM_WRITE) && vino_i2c_write(sc, reg) &&
	    vino_cdmc_address(sc, INDYCAM_READ)) {
		VINO_WRITE(sc, VINO_I2C_CONTROL,
		    VINO_I2C_NOT_IDLE | VINO_I2C_HOLD | VINO_I2C_READ);
		if (vino_i2c_wait(sc, VINO_I2C_BUSY)) {
			*value = VINO_READ(sc, VINO_I2C_DATA);
			error = 0;
		}
	}
	VINO_WRITE(sc, VINO_I2C_CONTROL, 0);
	return error;
}

static int
vino_cdmc_write(struct vino_softc *sc, uint8_t reg, uint8_t value)
{
	bool ack = vino_cdmc_address(sc, INDYCAM_WRITE) &&
	    vino_i2c_write(sc, reg) && vino_i2c_write(sc, value);

	VINO_WRITE(sc, VINO_I2C_CONTROL, 0);
	return ack ? 0 : EIO;
}

static void
vino_attach(device_t parent, device_t self, void *aux)
{
	struct vino_softc *sc = device_private(self);
	struct mainbus_attach_args *ma = aux;
	uint32_t rev;
	uint8_t camver;

	sc->sc_dev = self;
	sc->sc_st = normal_memt;
	sc->sc_dmat = &sgimips_default_bus_dma_tag;

	if (bus_space_map(sc->sc_st, ma->ma_addr, VINO_REG_SIZE, 0,
	    &sc->sc_sh) != 0) {
		aprint_error(": unable to map registers\n");
		return;
	}

	rev = VINO_READ(sc, VINO_REV_ID);
	aprint_normal(": SGI VINO rev %u\n", rev & 0x0f);

	vino_reset(sc);
	sc->sc_indycam = vino_cdmc_read(sc, INDYCAM_VERSION, &camver) == 0 &&
	    (camver == INDYCAM_VERSION_10 || camver == INDYCAM_VERSION_12);

	if (vino_alloc_dma(sc) != 0) {
		aprint_error_dev(self, "unable to allocate DMA memory\n");
		return;
	}

	selinit(&sc->sc_capture_sel);
	mutex_init(&sc->sc_lock, MUTEX_DEFAULT, IPL_VM);
	cv_init(&sc->sc_cv, "vinofrm");
	if (kthread_create(PRI_NONE, 0, NULL, vino_thread, sc,
	    &sc->sc_thread, "%s", device_xname(self)) != 0) {
		aprint_error_dev(self, "unable to create delivery thread\n");
		return;
	}

	/* VINO's field interrupt is IOC LOCAL1 bit 6 = interrupt level 14. */
	sc->sc_ih = cpu_intr_establish(14, IPL_VM, vino_intr, sc);
	if (sc->sc_ih == NULL) {
		aprint_error_dev(self, "unable to establish interrupt\n");
		return;
	}

	aprint_normal_dev(self, "%dx%d capture, IndyCam %s\n",
	    VINO_WIDTH, VINO_HEIGHT, sc->sc_indycam ? "attached" : "absent");

	mutex_init(&sc->sc_i2c_lock, MUTEX_DEFAULT, IPL_NONE);
	sc->sc_videodev = video_attach_mi(&vino_hw_if, self, sc);
	if (sc->sc_videodev == NULL) {
		aprint_error_dev(self, "unable to attach video layer\n");
		return;
	}
	prop_dictionary_set_uint32(device_properties(self), "vino-revision",
	    rev & 0x0f);
	prop_dictionary_set_bool(device_properties(self), "indycam-present",
	    sc->sc_indycam);
}

static void
vino_reset(struct vino_softc *sc)
{

	/* Stop any DMA and clear all interrupt status. */
	VINO_WRITE(sc, VINO_CONTROL, 0);
	VINO_WRITE(sc, VINO_INTR_STATUS, 0);
}

/*
 * Allocate the frame buffer (one coherent region, read back by the CPU) and
 * the descriptor table (one page, read by VINO's DMA engine), and fill the
 * descriptor table with a pointer to each 4 KB frame-buffer page followed by
 * a terminating STOP descriptor.
 */
static int
vino_alloc_dma(struct vino_softc *sc)
{
	int err, i, n;
	bus_size_t off;

	/* Frame buffer. */
	err = bus_dmamem_alloc(sc->sc_dmat, VINO_FRAMESZ, PAGE_SIZE, 0,
	    sc->sc_fb_segs, VINO_NPAGES, &sc->sc_fb_nsegs, BUS_DMA_WAITOK);
	if (err)
		return err;
	err = bus_dmamem_map(sc->sc_dmat, sc->sc_fb_segs, sc->sc_fb_nsegs,
	    VINO_FRAMESZ, (void **)&sc->sc_fb,
	    BUS_DMA_WAITOK | BUS_DMA_COHERENT);
	if (err)
		goto fail_fb_free;
	err = bus_dmamap_create(sc->sc_dmat, VINO_FRAMESZ, VINO_NPAGES,
	    PAGE_SIZE, 0, BUS_DMA_WAITOK, &sc->sc_fb_map);
	if (err)
		goto fail_fb_unmap;
	err = bus_dmamap_load(sc->sc_dmat, sc->sc_fb_map, sc->sc_fb,
	    VINO_FRAMESZ, NULL, BUS_DMA_WAITOK);
	if (err)
		goto fail_fb_destroy;

	/* The clip window leaves some scan lines untouched by DMA.
	 * Initialize them to studio-range black in UYVY (Cb Y Cr Y). */
	for (size_t k = 0; k < VINO_FRAMESZ; k += 2) {
		sc->sc_fb[k] = 128;
		sc->sc_fb[k + 1] = 16;
	}

	/* Descriptor table (one page is plenty for 151 32-bit entries). */
	err = bus_dmamem_alloc(sc->sc_dmat, PAGE_SIZE, PAGE_SIZE, 0,
	    &sc->sc_dt_seg, 1, &n, BUS_DMA_WAITOK);
	if (err)
		goto fail_fb_unload;
	err = bus_dmamem_map(sc->sc_dmat, &sc->sc_dt_seg, 1, PAGE_SIZE,
	    (void **)&sc->sc_dt, BUS_DMA_WAITOK | BUS_DMA_COHERENT);
	if (err)
		goto fail_dt_free;
	err = bus_dmamap_create(sc->sc_dmat, PAGE_SIZE, 1, PAGE_SIZE, 0,
	    BUS_DMA_WAITOK, &sc->sc_dt_map);
	if (err)
		goto fail_dt_unmap;
	err = bus_dmamap_load(sc->sc_dmat, sc->sc_dt_map, sc->sc_dt,
	    PAGE_SIZE, NULL, BUS_DMA_WAITOK);
	if (err)
		goto fail_dt_destroy;
	sc->sc_dt_pa = sc->sc_dt_map->dm_segs[0].ds_addr;

	/* One descriptor per 4 KB frame-buffer page, in order. */
	i = 0;
	for (n = 0; n < sc->sc_fb_map->dm_nsegs; n++) {
		bus_addr_t pa = sc->sc_fb_map->dm_segs[n].ds_addr;
		bus_size_t len = sc->sc_fb_map->dm_segs[n].ds_len;
		for (off = 0; off < len; off += VINO_DMA_PAGE) {
			if (i >= VINO_NPAGES)
				break;
			sc->sc_dt[i++] = (uint32_t)(pa + off) & VINO_DESC_PTR_MASK;
		}
	}
	/* Terminating STOP: end DMA after the frame's last page. */
	sc->sc_dt[i] = VINO_DESC_STOP;

	return 0;

fail_dt_destroy:
	bus_dmamap_destroy(sc->sc_dmat, sc->sc_dt_map);
fail_dt_unmap:
	bus_dmamem_unmap(sc->sc_dmat, sc->sc_dt, PAGE_SIZE);
fail_dt_free:
	bus_dmamem_free(sc->sc_dmat, &sc->sc_dt_seg, 1);
fail_fb_unload:
	bus_dmamap_unload(sc->sc_dmat, sc->sc_fb_map);
fail_fb_destroy:
	bus_dmamap_destroy(sc->sc_dmat, sc->sc_fb_map);
fail_fb_unmap:
	bus_dmamem_unmap(sc->sc_dmat, sc->sc_fb, VINO_FRAMESZ);
fail_fb_free:
	bus_dmamem_free(sc->sc_dmat, sc->sc_fb_segs, sc->sc_fb_nsegs);
	return err;
}

/*
 * Program channel A and enable DMA to capture one interleaved frame.  Mirrors
 * the IRIX 6.5 VINO driver's register programming, less the RGB colour-space
 * bit (we capture UYVY).  Called to start capture and to re-arm after each
 * completed frame.
 */
static void
vino_arm(struct vino_softc *sc)
{
	uint32_t ctrl;

	/* Point the descriptor walk at the start of the table. */
	VINO_WRITE(sc, VINO_CHA(VINO_CH_DESC_TABLE_PTR), (uint32_t)sc->sc_dt_pa);
	VINO_WRITE(sc, VINO_CHA(VINO_CH_NEXT_4_DESC), (uint32_t)sc->sc_dt_pa);
	VINO_WRITE(sc, VINO_CHA(VINO_CH_PAGE_INDEX), 0);
	VINO_WRITE(sc, VINO_CHA(VINO_CH_LINE_COUNT), 0);

	/* Capture geometry: full 640x480, both fields, no decimation. */
	VINO_WRITE(sc, VINO_CHA(VINO_CH_ALPHA), 0xff);
	VINO_WRITE(sc, VINO_CHA(VINO_CH_CLIP_START), VINO_CLIP(0, 1, 2));
	VINO_WRITE(sc, VINO_CHA(VINO_CH_CLIP_END),
	    VINO_CLIP(VINO_WIDTH - 1, VINO_HEIGHT / 2, VINO_HEIGHT / 2));
	VINO_WRITE(sc, VINO_CHA(VINO_CH_FRAME_RATE), 0x1fff);
	VINO_WRITE(sc, VINO_CHA(VINO_CH_LINE_SIZE), VINO_STRIDE - 8);
	VINO_WRITE(sc, VINO_CHA(VINO_CH_FIFO_THRESHOLD), 0x180);

	/* Clear stale interrupt status (write 0 in a bit to clear it). */
	VINO_WRITE(sc, VINO_INTR_STATUS, ~VINO_ISR_MASK);

	/* Digital IndyCam input, interleave fields, field+desc interrupts,
	 * then enable DMA. */
	ctrl = VINO_CTRL_A_FIELD_INT | VINO_CTRL_A_FIFO_INT |
	    VINO_CTRL_A_DESC_INT | VINO_CTRL_A_INTERLEAVE | VINO_CTRL_A_SYNC |
	    VINO_CTRL_A_SELECT_D1 | VINO_CTRL_A_DMA_EN;
	VINO_WRITE(sc, VINO_CONTROL, ctrl);
}

static int
vino_intr(void *arg)
{
	struct vino_softc *sc = arg;
	uint32_t isr;

	isr = VINO_READ(sc, VINO_INTR_STATUS) & VINO_ISR_MASK;
	if (isr == 0)
		return 0;

	/* Acknowledge the pending bits (write 0 in a bit to clear it). */
	VINO_WRITE(sc, VINO_INTR_STATUS, ~isr);

	if (!sc->sc_running) {
		/* Capture stopped while a re-arm was in flight. */
		VINO_WRITE(sc, VINO_CONTROL, 0);
		return 1;
	}

	/* Each interleaved frame is two fields (even rows, then odd rows) into
	 * the shared frame buffer.  The capture clips a few lines short of the
	 * terminating STOP descriptor, so completion is end-of-field driven:
	 * hand up one frame every second field. */
	if ((isr & VINO_ISR_A_EOF) != 0) {
		if (++sc->sc_fields >= 2) {
			sc->sc_fields = 0;
			/* One frame per arm: stop DMA so the buffer is stable
			 * while it is handed up and the pump is idle meanwhile. */
			VINO_WRITE(sc, VINO_CONTROL, 0);
			mutex_enter(&sc->sc_lock);
			sc->sc_frame_ready = true;
			cv_signal(&sc->sc_cv);
			mutex_exit(&sc->sc_lock);
		}
	}

	return 1;
}


/*
 * Delivery thread: waits for the interrupt to mark a frame complete, then
 * hands it to video(4) from thread context, where taking the stream's
 * adaptive mutex is legal.
 */
static void
vino_thread(void *arg)
{
	struct vino_softc *sc = arg;
	struct video_payload payload;

	for (;;) {
		mutex_enter(&sc->sc_lock);
		while (!sc->sc_frame_ready)
			cv_wait(&sc->sc_cv, &sc->sc_lock);
		sc->sc_frame_ready = false;
		mutex_exit(&sc->sc_lock);

		if (!sc->sc_running)
			continue;

		payload.data = sc->sc_fb;
		payload.size = VINO_FRAMESZ;
		payload.frameno = sc->sc_frameno;
		payload.end_of_frame = true;
		sc->sc_frameno ^= 1;
		video_submit_payload(sc->sc_videodev, &payload);
		mutex_enter(&sc->sc_lock);
		if (sc->sc_watched_route && (sc->sc_event_mask & VINO_EVENT_FRAME)) {
			sc->sc_capture_ready = true;
			selnotify(&sc->sc_capture_sel, POLLIN | POLLRDNORM, NOTE_SUBMIT);
		}
		mutex_exit(&sc->sc_lock);

		/* The interrupt stopped DMA after the frame; capture the next
		 * one now that this buffer has been copied out. */
		if (sc->sc_running)
			vino_arm(sc);
	}
}

/* ---- video(4) hardware interface ---- */

static int
vino_open(void *addr, int flags)
{
	return 0;
}

static void
vino_close(void *addr)
{
	struct vino_softc *sc = addr;

	if (sc->sc_running)
		vino_stop_transfer(sc);
}

static const char *
vino_get_devname(void *addr)
{
	return "vino";
}

static const char *
vino_get_businfo(void *addr)
{
	return "mainbus";
}

static void
vino_fill_format(struct video_format *fmt)
{
	fmt->pixel_format = VIDEO_FORMAT_UYVY;
	fmt->width = VINO_WIDTH;
	fmt->height = VINO_HEIGHT;
	fmt->aspect_x = 4;
	fmt->aspect_y = 3;
	fmt->sample_size = VINO_FRAMESZ;
	fmt->stride = VINO_STRIDE;
	fmt->color.primaries = VIDEO_COLOR_PRIMARIES_UNSPECIFIED;
	fmt->color.gamma_function = VIDEO_GAMMA_FUNCTION_UNSPECIFIED;
	fmt->color.matrix_coeff = VIDEO_MATRIX_COEFF_UNSPECIFIED;
	fmt->interlace_flags = VIDEO_INTERLACE_ON;
	fmt->priv = 0;
}

static int
vino_enum_format(void *addr, uint32_t index, struct video_format *fmt)
{
	if (index != 0)
		return EINVAL;
	vino_fill_format(fmt);
	return 0;
}

static int
vino_get_format(void *addr, struct video_format *fmt)
{
	vino_fill_format(fmt);
	return 0;
}

static int
vino_set_format(void *addr, struct video_format *fmt)
{
	vino_fill_format(fmt);
	return 0;
}

static int
vino_try_format(void *addr, struct video_format *fmt)
{
	vino_fill_format(fmt);
	return 0;
}

static const struct vino_control {
	uint16_t id;
	uint8_t reg, mask, def;
	const char *name;
} vino_controls[] = {
	{ VIDEO_CONTROL_GAIN_AUTO, INDYCAM_CONTROL, INDYCAM_CONTROL_AGC, 1,
	    "Automatic gain" },
	{ VIDEO_CONTROL_WHITE_BALANCE_AUTO, INDYCAM_CONTROL, INDYCAM_CONTROL_AWB,
	    0, "Automatic white balance" },
	{ VIDEO_CONTROL_GAIN, INDYCAM_GAIN, 0xff, 128, "Gain" }
};

static const struct vino_control *
vino_control_lookup(struct vino_softc *sc, uint16_t id)
{
	if (!sc->sc_indycam)
		return NULL;
	for (size_t i = 0; i < __arraycount(vino_controls); i++)
		if (vino_controls[i].id == id)
			return &vino_controls[i];
	return NULL;
}

static int
vino_control_desc(void *addr, struct video_control_desc_group *group)
{
	const struct vino_control *ctl = vino_control_lookup(addr, group->group_id);
	struct video_control_desc *desc = group->desc;

	if (ctl == NULL || group->length != 1)
		return EINVAL;
	*desc = (struct video_control_desc) {
		.group_id = ctl->id,
		.control_id = ctl->id,
		.type = ctl->mask == 0xff ? VIDEO_CONTROL_TYPE_INT :
		    VIDEO_CONTROL_TYPE_BOOL,
		.flags = VIDEO_CONTROL_FLAG_READ | VIDEO_CONTROL_FLAG_WRITE,
		.max = ctl->mask == 0xff ? 255 : 1,
		.step = 1,
		.def = ctl->def
	};
	strlcpy((char *)desc->name, ctl->name, sizeof(desc->name));
	return 0;
}

static int
vino_get_control(void *addr, struct video_control_group *group)
{
	struct vino_softc *sc = addr;
	const struct vino_control *ctl = vino_control_lookup(sc, group->group_id);
	uint8_t value;
	int error;

	if (ctl == NULL || group->length != 1)
		return EINVAL;
	mutex_enter(&sc->sc_i2c_lock);
	error = vino_cdmc_read(sc, ctl->reg, &value);
	mutex_exit(&sc->sc_i2c_lock);
	if (error == 0)
		group->control->value = ctl->mask == 0xff ? value :
		    (value & ctl->mask) != 0;
	return error;
}

static int
vino_set_control(void *addr, const struct video_control_group *group)
{
	struct vino_softc *sc = addr;
	const struct vino_control *ctl = vino_control_lookup(sc, group->group_id);
	uint8_t value;
	int error = 0;

	if (ctl == NULL || group->length != 1)
		return EINVAL;
	if (group->control->value < 0 ||
	    group->control->value > (ctl->mask == 0xff ? 255 : 1))
		return ERANGE;

	mutex_enter(&sc->sc_i2c_lock);
	if (ctl->mask == 0xff)
		value = group->control->value;
	else {
		error = vino_cdmc_read(sc, ctl->reg, &value);
		if (error == 0) {
			if (group->control->value)
				value |= ctl->mask;
			else
				value &= ~ctl->mask;
		}
	}
	if (error == 0)
		error = vino_cdmc_write(sc, ctl->reg, value);
	mutex_exit(&sc->sc_i2c_lock);
	return error;
}

/*
 * The SGI video service opens a control descriptor for the whole session.
 * Its select() must not consume frames or wake up when the capture engine
 * has data. Native readers and writers continue to use video(4).
 */
static int
vinoctl_open(dev_t dev, int flags, int fmt, struct lwp *l)
{
	device_t dv = device_find_by_driver_unit_acquire("vino", minor(dev));
	struct vino_softc *sc;
	int error;

	if (dv == NULL)
		return ENXIO;
	sc = device_private(dv);
	if (sc->sc_videodev == NULL) {
		device_release(dv);
		return ENXIO;
	}
	mutex_enter(&sc->sc_lock);
	if (sc->sc_control_open)
		error = EBUSY;
	else {
		sc->sc_control_open = true;
		error = 0;
	}
	mutex_exit(&sc->sc_lock);
	device_release(dv);
	return error;
}

static int
vinoctl_close(dev_t dev, int flags, int fmt, struct lwp *l)
{
	device_t dv = device_find_by_driver_unit_acquire("vino", minor(dev));
	struct vino_softc *sc;

	if (dv == NULL)
		return ENXIO;
	sc = device_private(dv);
	mutex_enter(&sc->sc_lock);
	memset(sc->sc_routes, 0, sizeof(sc->sc_routes));
	sc->sc_watched_route = 0;
	sc->sc_capture_ready = false;
	sc->sc_control_open = false;
	mutex_exit(&sc->sc_lock);
	device_release(dv);
	return 0;
}

/* Route negotiation precedes buffer registration and does not start DMA. */
static int
vinoctl_route(struct vino_softc *sc, u_long cmd, void *data)
{
	struct vino_route *r = data;
	int channel, drain, free_drain = -1;
	unsigned used = 0;

	KASSERT(mutex_owned(&sc->sc_lock));
	if (cmd == VINOIOC_DISCONNECT) {
		drain = r->drain;
		if (drain < 0 || drain >= __arraycount(sc->sc_routes))
			return EINVAL;
		if (r->cookie == 0 || r->cookie == sc->sc_routes[drain].cookie) {
			if (sc->sc_watched_route == sc->sc_routes[drain].cookie) {
				sc->sc_watched_route = 0;
				sc->sc_capture_ready = false;
			}
			sc->sc_routes[drain].cookie = 0;
		}
		return 0;
	}
	if (!sc->sc_indycam)
		return ENXIO;
	channel = r->channel;
	if (channel < 0 || channel > 2)
		return EINVAL;
	for (drain = 0; drain < __arraycount(sc->sc_routes); drain++) {
		if (sc->sc_routes[drain].cookie != 0)
			used |= 1U << sc->sc_routes[drain].channel;
		else if (free_drain < 0)
			free_drain = drain;
	}
	if (channel == 2)
		channel = (used & 1) != 0;
	if (free_drain < 0 || (used & (1U << channel)))
		return EBUSY;
	if (++sc->sc_route_cookie == 0)
		++sc->sc_route_cookie;
	r->channel = channel;
	r->drain = free_drain;
	r->cookie = sc->sc_route_cookie;
	sc->sc_routes[free_drain] = *r;
	return 0;
}

static int
vinoctl_ioctl(dev_t dev, u_long cmd, void *data, int flags, struct lwp *l)
{
	struct v4l2_control *vctl = data;
	struct video_control ctl;
	struct video_control_group group;
	device_t dv;
	int error;

	if (cmd == VINOIOC_CONNECT || cmd == VINOIOC_DISCONNECT ||
	    cmd == VINOIOC_SETEVENTMASK || cmd == VINOIOC_GETEVENTS ||
	    cmd == VINOIOC_WATCH_CAPTURE) {
		dv = device_find_by_driver_unit_acquire("vino", minor(dev));
		if (dv == NULL)
			return ENXIO;
		struct vino_softc *sc = device_private(dv);
		mutex_enter(&sc->sc_lock);
		error = 0;
		switch (cmd) {
		case VINOIOC_SETEVENTMASK:
			sc->sc_event_mask = *(uint32_t *)data;
			break;
		case VINOIOC_WATCH_CAPTURE: {
			int drain = *(int *)data;
			if (drain == -1)
				sc->sc_watched_route = 0;
			else if ((unsigned)drain >= __arraycount(sc->sc_routes) ||
			    sc->sc_routes[drain].cookie == 0) {
				error = EINVAL;
				break;
			} else
				sc->sc_watched_route = sc->sc_routes[drain].cookie;
			sc->sc_capture_ready = false;
			break;
		}
		case VINOIOC_GETEVENTS: {
			struct vino_events *ev = data;
			ev->mask = sc->sc_event_mask;
			ev->pending = sc->sc_capture_ready ? ev->mask & VINO_EVENT_FRAME : 0;
			sc->sc_capture_ready = false;
			break;
		}
		default:
			error = vinoctl_route(sc, cmd, data);
			break;
		}
		mutex_exit(&sc->sc_lock);
		device_release(dv);
		return error;
	}
	if (cmd != VIDIOC_G_CTRL && cmd != VIDIOC_S_CTRL)
		return ENOTTY;
	if (cmd == VIDIOC_S_CTRL && (flags & FWRITE) == 0)
		return EBADF;
	switch (vctl->id) {
	case V4L2_CID_AUTOGAIN:
		ctl.control_id = VIDEO_CONTROL_GAIN_AUTO;
		break;
	case V4L2_CID_AUTO_WHITE_BALANCE:
		ctl.control_id = VIDEO_CONTROL_WHITE_BALANCE_AUTO;
		break;
	case V4L2_CID_GAIN:
		ctl.control_id = VIDEO_CONTROL_GAIN;
		break;
	default:
		return EINVAL;
	}
	group.group_id = ctl.group_id = ctl.control_id;
	group.length = 1;
	group.control = &ctl;
	dv = device_find_by_driver_unit_acquire("vino", minor(dev));
	if (dv == NULL)
		return ENXIO;
	if (cmd == VIDIOC_S_CTRL) {
		ctl.value = vctl->value;
		error = vino_set_control(device_private(dv), &group);
	} else {
		error = vino_get_control(device_private(dv), &group);
		if (error == 0)
			vctl->value = ctl.value;
	}
	device_release(dv);
	return error;
}

static int
vinoctl_poll(dev_t dev, int events, struct lwp *l)
{
	device_t dv = device_find_by_driver_unit_acquire("vino", minor(dev));
	int revents = 0;

	if (dv == NULL)
		return POLLHUP;
	struct vino_softc *sc = device_private(dv);
	mutex_enter(&sc->sc_lock);
	if (events & (POLLIN | POLLRDNORM)) {
		if (sc->sc_capture_ready && (sc->sc_event_mask & VINO_EVENT_FRAME))
			revents = events & (POLLIN | POLLRDNORM);
		else
			selrecord(l, &sc->sc_capture_sel);
	}
	mutex_exit(&sc->sc_lock);
	device_release(dv);
	return revents;
}

const struct cdevsw vinoctl_cdevsw = {
	.d_open = vinoctl_open,
	.d_close = vinoctl_close,
	.d_read = noread,
	.d_write = nowrite,
	.d_ioctl = vinoctl_ioctl,
	.d_stop = nostop,
	.d_tty = notty,
	.d_poll = vinoctl_poll,
	.d_mmap = nommap,
	.d_kqfilter = nokqfilter,
	.d_discard = nodiscard,
	.d_flag = D_OTHER | D_MPSAFE,
};

static int
vino_enum_input(void *addr, uint32_t index, struct video_input *vi)
{
	struct vino_softc *sc = addr;

	if (index != 0)
		return EINVAL;
	strlcpy(vi->name, "IndyCam", sizeof(vi->name));
	vi->index = index;
	vi->type = VIDEO_INPUT_TYPE_CAMERA;
	vi->audiomask = 0;
	vi->tuner_index = 0;
	vi->standards = 0;
	vi->status = sc->sc_indycam ? 0 : VIDEO_STATUS_NO_SIGNAL;
	return 0;
}

static int
vino_get_input(void *addr, struct video_input *vi)
{
	return vino_enum_input(addr, 0, vi);
}

static int
vino_set_input(void *addr, struct video_input *vi)
{
	if (vi->index != 0)
		return EINVAL;
	return vino_enum_input(addr, 0, vi);
}

static int
vino_start_transfer(void *addr)
{
	struct vino_softc *sc = addr;

	if (sc->sc_running)
		return 0;
	sc->sc_frameno = 0;
	sc->sc_fields = 0;
	sc->sc_running = true;
	vino_arm(sc);
	return 0;
}

static int
vino_stop_transfer(void *addr)
{
	struct vino_softc *sc = addr;

	sc->sc_running = false;
	VINO_WRITE(sc, VINO_CONTROL, 0);
	VINO_WRITE(sc, VINO_INTR_STATUS, ~VINO_ISR_MASK);
	return 0;
}

static int
vino_get_framerate(void *addr, struct video_fract *fract)
{
	fract->numerator = 1;
	fract->denominator = 30;
	return 0;
}

static int
vino_set_framerate(void *addr, struct video_fract *fract)
{
	fract->numerator = 1;
	fract->denominator = 30;
	return 0;
}
