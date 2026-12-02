/* IRIX digital-media shared frame pools. The control file is a clone. */
#include <sys/param.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/kauth.h>
#include <sys/kmem.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/rwlock.h>
#include <sys/stat.h>
#include <sys/systm.h>

#include <uvm/uvm_extern.h>
#include <compat/irix_o32/irix_dms.h>

#define DMS_NO_MAP	(-1)
#define DMS_WHOLE_POOL	(-2)
#define DMS_SLOTS	8
#define DMS_MAX_FRAME	(2U * 1024 * 1024)
#define DMS_TOTAL	(32U * 1024 * 1024)

struct dms_params {
	uint32_t count, bytes, alignment, flags, pages, reserved, id;
	uint32_t options[7];
};
struct dms_info {
	uint32_t id, pages, offset, reserved, allocated, bytes, pool, span;
	uint32_t extra[8];
};
CTASSERT(sizeof(struct dms_params) == 56);
CTASSERT(sizeof(struct dms_info) == 64);

struct dms_pool {
	LIST_ENTRY(dms_pool) link;
	struct dms_params params;
	struct uvm_object *object;
	unsigned block_refs[DMS_SLOTS];
	struct selinfo sel;
	uid_t uid;
	unsigned refs;
};

struct dms_watch {
	struct dms_pool *pool;
	unsigned bytes;
};

struct dms_file {
	struct dms_watch watches[DMS_SLOTS];
	struct dms_pool *pool;
	unsigned held[DMS_SLOTS];
	int mapped;
};

static const struct fileops dms_ops;
static LIST_HEAD(, dms_pool) pools = LIST_HEAD_INITIALIZER(pools);
static krwlock_t lock;
static unsigned files, reserved_bytes, next_id;
static devmajor_t cmajor;
static bool stopping;

static unsigned
blockpages(const struct dms_pool *p)
{
	return howmany(p->params.bytes, PAGE_SIZE);
}

static void
drop_block(struct dms_file *f, int slot, unsigned n)
{
	unsigned *refs = &f->pool->block_refs[slot];

	KASSERT(n > 0 && n <= f->held[slot] && n <= *refs);
	f->held[slot] -= n;
	*refs -= n;
	if (f->held[slot] == 0 && f->mapped == slot)
		f->mapped = DMS_NO_MAP;
	if (*refs == 0)
		selnotify(&f->pool->sel, POLLOUT, NOTE_SUBMIT);
}

static void
release_pool(struct dms_pool *p)
{
	if (--p->refs != 0)
		return;
	LIST_REMOVE(p, link);
	reserved_bytes -= p->params.count * round_page(p->params.bytes);
	seldestroy(&p->sel);
	uao_detach(p->object);
	kmem_free(p, sizeof(*p));
}

static void
drop_pool(struct dms_file *f)
{
	struct dms_pool *p = f->pool;
	unsigned i;

	for (i = 0; i < p->params.count; i++)
		if (f->held[i])
			drop_block(f, i, f->held[i]);
	f->pool = NULL;
	release_pool(p);
}

static struct dms_pool *
find_pool(uint32_t id)
{
	struct dms_pool *p;

	LIST_FOREACH(p, &pools, link)
		if (p->params.id == id)
			return p;
	return NULL;
}

static int
pool_request(struct dms_file *f, bool create, void *arg)
{
	struct dms_params req;
	struct dms_pool *p;
	unsigned size;
	int error;

	if ((error = copyin(arg, &req, sizeof(req))) != 0)
		return error;
	rw_enter(&lock, RW_WRITER);
	if (f->pool != NULL) {
		error = EBUSY;
		goto out;
	}
	if (create) {
		if (!req.count || req.count > DMS_SLOTS || !req.bytes ||
		    req.bytes > DMS_MAX_FRAME ||
		    (req.alignment != 4096 && req.alignment != (unsigned)PAGE_SIZE) ||
		    req.flags != 1) {
			error = EINVAL;
			goto out;
		}
		size = req.count * round_page(req.bytes);
		if (size > DMS_TOTAL - reserved_bytes) {
			error = ENOSPC;
			goto out;
		}
		p = kmem_zalloc(sizeof(*p), KM_SLEEP);
		selinit(&p->sel);
		p->params = req;
		/* The block ID uses 15 bits for the pool. The byte limit
		 * permits fewer live pools than IDs, even at one page each. */
		do {
			p->params.id = next_id++;
			if (next_id > 0x7fff)
				next_id = 1;
		} while (find_pool(p->params.id) != NULL);
		p->params.pages = size / PAGE_SIZE;
		p->object = uao_create(size, 0);
		p->params.reserved = 0;
		p->uid = kauth_cred_geteuid(curlwp->l_cred);
		reserved_bytes += size;
		LIST_INSERT_HEAD(&pools, p, link);
		req = p->params;
	} else {
		p = find_pool(req.id);
		if (p == NULL || p->uid != kauth_cred_geteuid(curlwp->l_cred)) {
			error = EINVAL;
			goto out;
		}
		/* Attach returns the seven layout words; the last is status. */
		memcpy(&req, &p->params, offsetof(struct dms_params, options));
		req.options[6] = 0;
	}
	f->pool = p;
	p->refs++;
	error = copyout(&req, arg, sizeof(req));
	if (error)
		drop_pool(f);
out:
	rw_exit(&lock);
	return error;
}

static int
select_pool(struct dms_file *f, void *arg)
{
	uint32_t map[2];
	int error;

	if ((error = copyin(arg, map, sizeof(map))) != 0)
		return error;
	rw_enter(&lock, RW_WRITER);
	if (f->pool == NULL || f->pool->params.id != map[0] || map[1] > 1)
		error = EINVAL;
	else
		f->mapped = DMS_WHOLE_POOL;
	rw_exit(&lock);
	return error;
}

static int
block_request(struct dms_file *f, u_long cmd, uint32_t raw)
{
	struct dms_info info = { 0 };
	struct dms_pool *p;
	unsigned *refs;
	void *arg = (void *)(uintptr_t)raw;
	uint32_t map[2], id = raw, slot;
	int error = 0;

	if (cmd == IRIX_DMS_BLOCK_MAP) {
		if ((error = copyin(arg, map, sizeof(map))) != 0)
			return error;
		if (map[1] != 1)
			return EINVAL;
		id = map[0];
	} else if (cmd == IRIX_DMS_BLOCK_ATTACH) {
		if ((error = copyin(arg, &id, sizeof(id))) != 0)
			return error;
	}
	rw_enter(&lock, RW_WRITER);
	if ((p = f->pool) == NULL) {
		error = EINVAL;
		goto out;
	}
	if (cmd == IRIX_DMS_BLOCK_ALLOC) {
		for (slot = p->params.count; slot > 0; slot--)
			if (p->block_refs[slot - 1] == 0)
				break;
		if (slot == 0) {
			error = EAGAIN;
			goto out;
		}
		slot--;
	} else {
		slot = id & 0xffff;
		if ((id >> 16) != p->params.id || slot >= p->params.count ||
		    p->block_refs[slot] == 0) {
			error = EINVAL;
			goto out;
		}
	}
	refs = &p->block_refs[slot];
	if (cmd == IRIX_DMS_BLOCK_MAP || cmd == IRIX_DMS_BLOCK_RELEASE) {
		if (!f->held[slot])
			error = EINVAL;
		else if (cmd == IRIX_DMS_BLOCK_MAP)
			f->mapped = slot;
		else
			drop_block(f, slot, 1);
		goto out;
	}
	if (*refs == UINT_MAX) {
		error = EOVERFLOW;
		goto out;
	}
	(*refs)++;
	f->held[slot]++;
	info.id = p->params.id << 16 | slot;
	info.pages = info.allocated = info.span = blockpages(p);
	info.offset = slot * blockpages(p);
	info.bytes = p->params.bytes;
	info.pool = p->params.id;
	error = copyout(&info, arg, sizeof(info));
	if (error)
		drop_block(f, slot, 1);
out:
	rw_exit(&lock);
	return error;
}

/* dmClientAddPoll registers a pool and a minimum number of free bytes
 * on a separate DMS descriptor. Multiple pools can wake one client. */
static int
watch_request(struct dms_file *f, u_long cmd, void *arg)
{
	uint32_t request[2];
	struct dms_pool *p;
	struct dms_watch *w, *empty = NULL;
	int error;

	if ((error = copyin(arg, request, sizeof(request))) != 0)
		return error;
	rw_enter(&lock, RW_WRITER);
	p = find_pool(request[0]);
	if (p == NULL || p->uid != kauth_cred_geteuid(curlwp->l_cred)) {
		error = EINVAL;
		goto out;
	}
	for (unsigned i = 0; i < __arraycount(f->watches); i++) {
		w = &f->watches[i];
		if (w->pool == p) {
			if (cmd == IRIX_DMS_DEL_POLL) {
				w->pool = NULL;
				release_pool(p);
			} else {
				w->bytes = request[1];
			}
			goto out;
		}
		if (w->pool == NULL && empty == NULL)
			empty = w;
	}
	if (cmd == IRIX_DMS_DEL_POLL)
		error = EINVAL;
	else if (empty == NULL)
		error = ENOSPC;
	else {
		empty->pool = p;
		empty->bytes = request[1];
		p->refs++;
	}
out:
	rw_exit(&lock);
	return error;
}

static int
pool_poll(struct dms_pool *p, unsigned threshold)
{
	unsigned bytes = 0;

	for (unsigned i = 0; i < p->params.count; i++)
		if (p->block_refs[i] == 0)
			bytes += p->params.bytes;
	if (bytes != 0 && bytes >= threshold)
		return POLLOUT;
	selrecord(curlwp, &p->sel);
	return 0;
}

static int
dms_poll(file_t *fp, int events)
{
	struct dms_file *f = fp->f_data;
	int ready = 0;

	if (!(events & POLLOUT))
		return 0;
	rw_enter(&lock, RW_READER);
	if (f->pool != NULL)
		ready = pool_poll(f->pool, 1);
	for (unsigned i = 0; i < __arraycount(f->watches); i++) {
		struct dms_watch *w = &f->watches[i];
		if (w->pool != NULL)
			ready |= pool_poll(w->pool, w->bytes);
	}
	rw_exit(&lock);
	return ready;
}

int
irix_dms_ioctl(int fd, unsigned long cmd, uint32_t raw, register_t *rval)
{
	static const uint32_t abi[] = { 21, 44, 40, 64, 56, 8, 8, 136, 16, 160, 8 };
	uint32_t sizes[__arraycount(abi)];
	file_t *fp = fd_getfile(fd);
	struct dms_file *f;
	void *arg = (void *)(uintptr_t)raw;
	int error = 0;

	if (fp == NULL)
		return EBADF;
	if (fp->f_ops != &dms_ops) {
		fd_putfile(fd);
		return ENOTTY;
	}
	f = fp->f_data;
	*rval = 0;
	switch (cmd) {
	case IRIX_DMS_CHECK_ABI:
		error = copyin(arg, sizes, sizeof(sizes));
		if (!error && memcmp(sizes, abi, sizeof(abi)))
			error = EINVAL;
		break;
	case IRIX_DMS_VERSION:
		*rval = 1;
		break;
	case IRIX_DMS_ADD_POLL:
	case IRIX_DMS_DEL_POLL:
		error = watch_request(f, cmd, arg);
		break;
	case IRIX_DMS_POOL_CREATE:
	case IRIX_DMS_POOL_ATTACH:
		error = pool_request(f, cmd == IRIX_DMS_POOL_CREATE, arg);
		break;
	case IRIX_DMS_POOL_MAP:
		error = select_pool(f, arg);
		break;
	case IRIX_DMS_BLOCK_ALLOC:
	case IRIX_DMS_BLOCK_ATTACH:
	case IRIX_DMS_BLOCK_MAP:
	case IRIX_DMS_BLOCK_RELEASE:
		error = block_request(f, cmd, raw);
		break;
	default:
		error = ENOTTY;
	}
	fd_putfile(fd);
	return error;
}

static int
dms_mmap(file_t *fp, off_t *offp, size_t size, int prot, int *flagsp,
    int *advicep, struct uvm_object **uobjp, int *maxprotp)
{
	struct dms_file *f = fp->f_data;
	int error = EINVAL;

	rw_enter(&lock, RW_READER);
	if (f->pool != NULL && f->mapped != DMS_NO_MAP && *offp == 0 &&
	    (*flagsp & MAP_SHARED) && (prot & ~(VM_PROT_READ | VM_PROT_WRITE)) == 0) {
		size_t stride = round_page(f->pool->params.bytes);
		bool whole = f->mapped == DMS_WHOLE_POOL;
		if (size <= (whole ? f->pool->params.count * stride : stride)) {
			*offp = whole ? 0 : f->mapped * stride;
			*uobjp = f->pool->object;
			uao_reference(*uobjp);
			*maxprotp = VM_PROT_READ | VM_PROT_WRITE;
			*advicep = UVM_ADV_NORMAL;
			error = 0;
		}
	}
	rw_exit(&lock);
	return error;
}

static int
dms_close(file_t *fp)
{
	struct dms_file *f = fp->f_data;

	rw_enter(&lock, RW_WRITER);
	if (f->pool)
		drop_pool(f);
	for (unsigned i = 0; i < __arraycount(f->watches); i++)
		if (f->watches[i].pool != NULL)
			release_pool(f->watches[i].pool);
	kmem_free(f, sizeof(*f));
	files--;
	rw_exit(&lock);
	return 0;
}

static int
dms_stat(file_t *fp, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_mode = S_IFCHR | 0600;
	st->st_uid = kauth_cred_geteuid(fp->f_cred);
	st->st_gid = kauth_cred_getegid(fp->f_cred);
	st->st_rdev = makedev(cmajor, 0);
	st->st_nlink = 1;
	return 0;
}

static const struct fileops dms_ops = {
	.fo_name = "xiridms", .fo_read = fbadop_read, .fo_write = fbadop_write,
	.fo_ioctl = fbadop_ioctl, .fo_fcntl = fnullop_fcntl, .fo_poll = dms_poll,
	.fo_stat = dms_stat, .fo_close = dms_close, .fo_mmap = dms_mmap,
	.fo_kqfilter = fnullop_kqfilter, .fo_restart = fnullop_restart,
};

static int
dms_open(dev_t dev, int flags, int fmt, struct lwp *l)
{
	struct dms_file *f;
	file_t *fp;
	int fd, error;

	if (minor(dev) != 0)
		return ENXIO;
	if ((flags & (FREAD | FWRITE)) != (FREAD | FWRITE))
		return EACCES;
	if ((error = fd_allocfile(&fp, &fd)) != 0)
		return error;
	f = kmem_zalloc(sizeof(*f), KM_SLEEP);
	f->mapped = DMS_NO_MAP;
	rw_enter(&lock, RW_WRITER);
	if (stopping) {
		rw_exit(&lock);
		kmem_free(f, sizeof(*f));
		fd_abort(l->l_proc, fp, fd);
		return ENXIO;
	}
	files++;
	rw_exit(&lock);
	return fd_clone(fp, fd, flags, &dms_ops, f);
}

static const struct cdevsw dms_cdevsw = {
	.d_open = dms_open, .d_close = nullclose, .d_read = noread,
	.d_write = nowrite, .d_ioctl = noioctl, .d_stop = nostop, .d_tty = notty,
	.d_poll = nopoll, .d_mmap = nommap, .d_kqfilter = nokqfilter,
	.d_discard = nodiscard, .d_flag = D_OTHER | D_MPSAFE,
};

int
irix_dms_init(void)
{
	devmajor_t b = NODEVMAJOR;
	int error;

	cmajor = NODEVMAJOR;
	rw_init(&lock);
	next_id = 20;
	stopping = true;
	error = devsw_attach("xiridms", NULL, &b, &dms_cdevsw, &cmajor);
	if (error)
		rw_destroy(&lock);
	return error;
}

int
irix_dms_quiesce(void)
{
	int error;

	rw_enter(&lock, RW_WRITER);
	error = files ? EBUSY : 0;
	stopping = !error;
	rw_exit(&lock);
	return error;
}

void
irix_dms_resume(void)
{
	rw_enter(&lock, RW_WRITER);
	stopping = false;
	rw_exit(&lock);
}

void
irix_dms_fini(void)
{
	devsw_detach(NULL, &dms_cdevsw);
	rw_destroy(&lock);
}
