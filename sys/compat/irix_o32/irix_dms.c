/* IRIX digital-media shared frame pools. The control file is a clone. */
#include <sys/param.h>
#include <sys/conf.h>
#include <sys/callout.h>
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
#include <sys/domain.h>
#include <sys/protosw.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/systm.h>

#include <uvm/uvm.h>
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

struct dms_frame {
	struct dms_pool *pool;
	unsigned slot;
};

struct dms_fifo {
	LIST_ENTRY(dms_fifo) link;
	struct dms_frame *frames;
	uint8_t *data;
	uint8_t user[160];
	struct selinfo sel;
	uid_t uid;
	unsigned refs, id, capacity, extra, head, used, charge;
};

struct dms_watch {
	struct dms_fifo *fifo;
	struct dms_pool *pool;
	unsigned bytes;
};

struct dms_file {
	bool supervisor;
	struct dms_watch watches[DMS_SLOTS];
	struct dms_fifo *fifo;
	struct dms_frame received[DMS_SLOTS];
	struct dms_pool *pool;
	unsigned held[DMS_SLOTS];
	int mapped;
};

static const struct fileops dms_ops;
static LIST_HEAD(, dms_pool) pools = LIST_HEAD_INITIALIZER(pools);
static LIST_HEAD(, dms_fifo) fifos = LIST_HEAD_INITIALIZER(fifos);
static unsigned next_fifo;
static krwlock_t lock;
static unsigned files, reserved_bytes, next_id;
static devmajor_t cmajor;
static bool stopping;

/* The IRIX /dev/mmem clock minor exports only a zeroed anonymous page.
 * The kernel owns one wired mapping. File mappings retain their own object
 * references even after libil closes its descriptor. */
static struct uvm_object *clock_object;
static vaddr_t clock_address;
static callout_t clock_tick;
static kmutex_t clock_lock;

static void
clock_update(void *unused)
{
	struct timespec now;

	mutex_enter(&clock_lock);
	nanouptime(&now);
	volatile uint32_t *counter = (void *)(clock_address + IRIX_CLOCK_OFFSET);
	*counter = (uint32_t)now.tv_sec * 1000000U + now.tv_nsec / 1000;
	if (atomic_load_relaxed(&clock_object->uo_refs) > 1)
		callout_schedule(&clock_tick, 1);
	mutex_exit(&clock_lock);
}

static int
clock_mmap(file_t *fp, off_t *offp, size_t size, int prot, int *flagsp,
    int *advicep, struct uvm_object **uobjp, int *maxprotp)
{
	int error = 0;

	if (*offp != 0 || size != (size_t)PAGE_SIZE)
		return EINVAL;
	if (prot != VM_PROT_READ)
		return EACCES;
	rw_enter(&lock, RW_WRITER);
	if (clock_object == NULL) {
		struct uvm_object *obj = uao_create(PAGE_SIZE, 0);
		vaddr_t address = 0;
		error = uvm_map(kernel_map, &address, PAGE_SIZE, obj, 0, 0,
		    UVM_MAPFLAG(UVM_PROT_RW, UVM_PROT_RW, UVM_INH_SHARE,
		    UVM_ADV_RANDOM, 0));
		if (error) {
			uao_detach(obj);
			goto out;
		}
		error = uvm_map_pageable(kernel_map, address, address + PAGE_SIZE,
		    false, 0);
		if (error) {
			uvm_deallocate(kernel_map, address, PAGE_SIZE);
			goto out;
		}
		clock_address = address;
		clock_object = obj;
	}
	uao_reference(clock_object);
	*uobjp = clock_object;
	*maxprotp = VM_PROT_READ;
	*advicep = UVM_ADV_RANDOM;
	/* IRIX libil uses MAP_PRIVATE and closes the fd immediately. All
	 * mappings observe the same counter and can never acquire write access. */
	*flagsp = (*flagsp & ~MAP_PRIVATE) | MAP_SHARED;
	clock_update(NULL);
out:
	rw_exit(&lock);
	return error;
}

static unsigned
blockpages(const struct dms_pool *p)
{
	return howmany(p->params.bytes, PAGE_SIZE);
}

static void
block_info(struct dms_pool *p, unsigned slot, struct dms_info *info)
{
	info->id = p->params.id << 16 | slot;
	info->pages = info->allocated = info->span = blockpages(p);
	info->offset = slot * blockpages(p);
	info->bytes = p->params.bytes;
	info->pool = p->params.id;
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

static struct dms_fifo *
find_fifo(uint32_t id)
{
	struct dms_fifo *q;

	LIST_FOREACH(q, &fifos, link)
		if (q->id == id)
			return q;
	return NULL;
}

static unsigned
fifo_stride(const struct dms_fifo *q)
{
	return 128 + q->extra;
}

/* Every queued or received frame owns one block and one pool reference. */
static void
drop_frame(struct dms_frame *frame)
{
	struct dms_pool *p = frame->pool;
	unsigned slot = frame->slot;

	if (p == NULL)
		return;
	KASSERT(p->block_refs[slot] > 0);
	if (--p->block_refs[slot] == 0)
		selnotify(&p->sel, POLLOUT, NOTE_SUBMIT);
	frame->pool = NULL;
	release_pool(p);
}

static void
release_fifo(struct dms_fifo *q)
{
	unsigned size;

	if (--q->refs != 0)
		return;
	LIST_REMOVE(q, link);
	for (unsigned i = 0; i < q->capacity; i++)
		drop_frame(&q->frames[i]);
	size = q->capacity * fifo_stride(q);
	kmem_free(q->data, size);
	kmem_free(q->frames, q->capacity * sizeof(*q->frames));
	reserved_bytes -= q->charge;
	seldestroy(&q->sel);
	kmem_free(q, sizeof(*q));
}

static int
fifo_attach(struct dms_file *f, bool create, void *arg, uid_t uid)
{
	/* dmFifoCreate/Attach exchange an id, capacity, extra record bytes
	 * and seven caller options. The fixed entry header occupies 128 bytes. */
	uint32_t req[10];
	struct dms_fifo *q;
	unsigned size, charge;
	int error;

	if ((error = copyin(arg, req, sizeof(req))) != 0)
		return error;
	rw_enter(&lock, RW_WRITER);
	if (f->pool != NULL || f->fifo != NULL) {
		error = EBUSY;
		goto out;
	}
	if (create) {
		if (req[1] == 0 || req[1] > 128 || req[2] > 1024) {
			error = EINVAL;
			goto out;
		}
		size = req[1] * (128 + req[2]);
		charge = round_page(size + sizeof(*q) +
		    req[1] * sizeof(*q->frames));
		if (charge > DMS_TOTAL - reserved_bytes) {
			error = ENOSPC;
			goto out;
		}
		q = kmem_zalloc(sizeof(*q), KM_SLEEP);
		q->data = kmem_zalloc(size, KM_SLEEP);
		q->frames = kmem_zalloc(req[1] * sizeof(*q->frames), KM_SLEEP);
		q->charge = charge;
		q->capacity = req[1];
		q->extra = req[2];
		q->uid = uid;
		do {
			q->id = 0x01000000U | next_fifo++;
			if (next_fifo > 0xffff)
				next_fifo = 1;
		} while (find_fifo(q->id) != NULL);
		selinit(&q->sel);
		LIST_INSERT_HEAD(&fifos, q, link);
		reserved_bytes += charge;
	} else {
		q = find_fifo(req[0]);
		if (q == NULL || q->uid != uid) {
			error = EINVAL;
			goto out;
		}
	}
	req[0] = q->id;
	req[1] = q->capacity;
	req[2] = q->extra;
	q->refs++;
	error = copyout(req, arg, sizeof(req));
	if (error == 0)
		f->fifo = q;
	else
		release_fifo(q);
out:
	rw_exit(&lock);
	return error;
}

/* dmFifoNfilled counts samples, including records that carry several
 * samples or none. The fourth header word holds the record's count. */
static int
fifo_samples(struct dms_file *f, register_t *rval)
{
	uint64_t total = 0;
	int error = 0;

	rw_enter(&lock, RW_READER);
	struct dms_fifo *q = f->fifo;
	if (q == NULL) {
		error = EINVAL;
	} else {
		const unsigned stride = fifo_stride(q);
		for (unsigned i = 0; i < q->used; i++) {
			uint32_t count;
			unsigned slot = (q->head + i) % q->capacity;
			memcpy(&count, q->data + slot * stride + 12, sizeof(count));
			total += count;
		}
		if (total > INT_MAX)
			error = EOVERFLOW;
		else
			*rval = total;
	}
	rw_exit(&lock);
	return error;
}

static int
fifo_transfer(struct dms_file *f, unsigned long cmd, void *arg)
{
	struct dms_fifo *q;
	struct dms_pool *p;
	struct dms_info info;
	struct dms_frame *frame;
	uint64_t dest[2];
	uint8_t user[160], *entry;
	uint32_t id, slot;
	unsigned index, stride, i;
	int error = 0;

	if (cmd == IRIX_DMS_FIFO_DEQ) {
		if ((error = copyin(arg, dest, sizeof(dest))) != 0)
			return error;
		if (dest[0] > UINT32_MAX || dest[1] > UINT32_MAX)
			return EFAULT;
	}
	if (cmd == IRIX_DMS_FIFO_SETUSER &&
	    (error = copyin(arg, user, sizeof(user))) != 0)
		return error;
	rw_enter(&lock, RW_WRITER);
	q = f->fifo;
	if (q == NULL) {
		error = EINVAL;
		goto out;
	}
	stride = fifo_stride(q);
	switch (cmd) {
	case IRIX_DMS_FIFO_GETUSER:
		error = copyout(q->user, arg, sizeof(q->user));
		break;
	case IRIX_DMS_FIFO_SETUSER:
		memcpy(q->user, user, sizeof(user));
		break;
	case IRIX_DMS_FIFO_ENQ:
		if (q->used == q->capacity) {
			error = EBUSY;
			break;
		}
		index = (q->head + q->used) % q->capacity;
		entry = q->data + index * stride;
		if ((error = copyin(arg, entry, stride)) != 0)
			break;
		memcpy(&id, entry + 16, sizeof(id));
		if (id != 0) {
			p = find_pool(id >> 16);
			slot = id & 0xffff;
			if (p == NULL || p->uid != q->uid ||
			    slot >= p->params.count || p->block_refs[slot] == 0) {
				error = EINVAL;
				break;
			}
			if (p->block_refs[slot] == UINT_MAX) {
				error = EOVERFLOW;
				break;
			}
			p->refs++;
			p->block_refs[slot]++;
			q->frames[index].pool = p;
			q->frames[index].slot = slot;
		}
		memset(entry, 0, sizeof(uint32_t));
		q->used++;
		selnotify(&q->sel, POLLIN | POLLRDNORM, NOTE_SUBMIT);
		break;
	case IRIX_DMS_FIFO_DEQ:
		if (q->used == 0) {
			error = EBUSY;
			break;
		}
		frame = &q->frames[q->head];
		memset(&info, 0, sizeof(info));
		i = 0;
		if (frame->pool != NULL) {
			for (; i < __arraycount(f->received); i++)
				if (f->received[i].pool == NULL)
					break;
			if (i == __arraycount(f->received)) {
				error = EAGAIN;
				break;
			}
			block_info(frame->pool, frame->slot, &info);
		}
		error = copyout(&info, (void *)(uintptr_t)dest[0], sizeof(info));
		if (!error)
			error = copyout(q->data + q->head * stride,
			    (void *)(uintptr_t)dest[1], stride);
		if (error)
			break;
		if (frame->pool != NULL) {
			f->received[i] = *frame;
			frame->pool = NULL;
		}
		q->head = (q->head + 1) % q->capacity;
		q->used--;
		break;
	}
out:
	rw_exit(&lock);
	return error;
}

static int
pool_request(struct dms_file *f, bool create, void *arg, uid_t uid)
{
	struct dms_params req;
	struct dms_pool *p;
	unsigned size;
	int error;

	if ((error = copyin(arg, &req, sizeof(req))) != 0)
		return error;
	rw_enter(&lock, RW_WRITER);
	if (f->pool != NULL || f->fifo != NULL) {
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
		p->uid = uid;
		reserved_bytes += size;
		LIST_INSERT_HEAD(&pools, p, link);
		req = p->params;
	} else {
		p = find_pool(req.id);
		if (p == NULL || p->uid != uid) {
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
	if (f->fifo != NULL && (cmd == IRIX_DMS_BLOCK_MAP ||
	    cmd == IRIX_DMS_BLOCK_RELEASE)) {
		error = EINVAL;
		for (unsigned i = 0; i < __arraycount(f->received); i++) {
			struct dms_frame *frame = &f->received[i];
			if (frame->pool == NULL || frame->slot != (id & 0xffff) ||
			    frame->pool->params.id != (id >> 16))
				continue;
			if (cmd == IRIX_DMS_BLOCK_MAP)
				f->mapped = i;
			else {
				if (f->mapped == (int)i)
					f->mapped = DMS_NO_MAP;
				drop_frame(frame);
			}
			error = 0;
			break;
		}
		goto out;
	}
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
	block_info(p, slot, &info);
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
watch_request(struct dms_file *f, u_long cmd, void *arg, uid_t uid)
{
	uint32_t request[2];
	struct dms_pool *p;
	struct dms_fifo *q;
	struct dms_watch *w, *empty = NULL;
	int error;

	if ((error = copyin(arg, request, sizeof(request))) != 0)
		return error;
	rw_enter(&lock, RW_WRITER);
	p = find_pool(request[0]);
	q = p == NULL ? find_fifo(request[0]) : NULL;
	if ((p == NULL && q == NULL) ||
	    (p != NULL ? p->uid : q->uid) != uid) {
		error = EINVAL;
		goto out;
	}
	for (unsigned i = 0; i < __arraycount(f->watches); i++) {
		w = &f->watches[i];
		if (w->pool == p && w->fifo == q) {
			if (cmd == IRIX_DMS_DEL_POLL) {
				w->pool = NULL;
				w->fifo = NULL;
				if (q != NULL)
					release_fifo(q);
				else
					release_pool(p);
			} else {
				w->bytes = request[1];
			}
			goto out;
		}
		if (w->pool == NULL && w->fifo == NULL && empty == NULL)
			empty = w;
	}
	if (cmd == IRIX_DMS_DEL_POLL)
		error = EINVAL;
	else if (empty == NULL)
		error = ENOSPC;
	else {
		empty->pool = p;
		empty->fifo = q;
		empty->bytes = request[1];
		if (q != NULL)
			q->refs++;
		else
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
fifo_poll(struct dms_fifo *q, int events)
{
	if (q->used != 0)
		return events & (POLLIN | POLLRDNORM);
	selrecord(curlwp, &q->sel);
	return 0;
}

static int
dms_poll(file_t *fp, int events)
{
	struct dms_file *f = fp->f_data;
	int ready = 0;

	rw_enter(&lock, RW_READER);
	if ((events & POLLOUT) && f->pool != NULL)
		ready |= pool_poll(f->pool, 1);
	if ((events & (POLLIN | POLLRDNORM)) && f->fifo != NULL)
		ready |= fifo_poll(f->fifo, events);
	for (unsigned i = 0; i < __arraycount(f->watches); i++) {
		struct dms_watch *w = &f->watches[i];
		if ((events & POLLOUT) && w->pool != NULL)
			ready |= pool_poll(w->pool, w->bytes);
		if ((events & (POLLIN | POLLRDNORM)) && w->fifo != NULL)
			ready |= fifo_poll(w->fifo, events);
	}
	rw_exit(&lock);
	return ready;
}

/* Root opens minor 1 and passes the descriptor to the boot service. Each
 * operation takes its identity from a connected local stream. Neither a
 * numeric uid nor an earlier client's identity is accepted from userspace. */
static int
peer_request(void *arg)
{
	struct {
		uint32_t peerfd, target, command, argument;
	} req;
	struct socket *so;
	struct sockopt opt;
	struct unpcbid peer;
	struct dms_file *f;
	struct dms_pool *p;
	struct dms_fifo *q;
	file_t *fp;
	void *data;
	int error;

	if ((error = copyin(arg, &req, sizeof(req))) != 0)
		return error;
	if ((error = fd_getsock(req.peerfd, &so)) != 0)
		return error;
	if (so->so_type != SOCK_STREAM ||
	    so->so_proto->pr_domain->dom_family != AF_LOCAL) {
		fd_putfile(req.peerfd);
		return EINVAL;
	}
	sockopt_init(&opt, SOL_LOCAL, LOCAL_PEEREID, sizeof(peer));
	error = sogetopt(so, &opt);
	if (!error)
		error = sockopt_get(&opt, &peer, sizeof(peer));
	sockopt_destroy(&opt);
	fd_putfile(req.peerfd);
	if (error)
		return error;
	if (req.command == XIRI_DMS_CHECK_ID) {
		rw_enter(&lock, RW_READER);
		p = find_pool(req.argument);
		q = find_fifo(req.argument);
		error = (p != NULL && p->uid == peer.unp_euid) ||
		    (q != NULL && q->uid == peer.unp_euid) ? 0 : EACCES;
		rw_exit(&lock);
		return error;
	}
	if ((fp = fd_getfile(req.target)) == NULL)
		return EBADF;
	f = fp->f_data;
	if (fp->f_ops != &dms_ops || f->supervisor) {
		error = ENOTTY;
		goto out;
	}
	data = (void *)(uintptr_t)req.argument;
	switch (req.command) {
	case IRIX_DMS_FIFO_CREATE:
	case IRIX_DMS_FIFO_ATTACH:
		error = fifo_attach(f, req.command == IRIX_DMS_FIFO_CREATE,
		    data, peer.unp_euid);
		break;
	case IRIX_DMS_POOL_CREATE:
	case IRIX_DMS_POOL_ATTACH:
		error = pool_request(f, req.command == IRIX_DMS_POOL_CREATE,
		    data, peer.unp_euid);
		break;
	case IRIX_DMS_ADD_POLL:
	case IRIX_DMS_DEL_POLL:
		error = watch_request(f, req.command, data, peer.unp_euid);
		break;
	default:
		error = EINVAL;
	}
out:
	fd_putfile(req.target);
	return error;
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
	if (f->supervisor || cmd == XIRI_DMS_FOR_PEER) {
		error = f->supervisor && cmd == XIRI_DMS_FOR_PEER ?
		    peer_request(arg) : EACCES;
		fd_putfile(fd);
		return error;
	}
	uid_t uid = kauth_cred_geteuid(curlwp->l_cred);
	switch (cmd) {
	case IRIX_DMS_FIFO_CREATE:
	case IRIX_DMS_FIFO_ATTACH:
		error = fifo_attach(f, cmd == IRIX_DMS_FIFO_CREATE, arg, uid);
		break;
	case IRIX_DMS_FIFO_ENQ:
	case IRIX_DMS_FIFO_DEQ:
	case IRIX_DMS_FIFO_GETUSER:
	case IRIX_DMS_FIFO_SETUSER:
		error = fifo_transfer(f, cmd, arg);
		break;
	case IRIX_DMS_FIFO_NFILLED:
		error = fifo_samples(f, rval);
		break;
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
		error = watch_request(f, cmd, arg, uid);
		break;
	case IRIX_DMS_POOL_CREATE:
	case IRIX_DMS_POOL_ATTACH:
		error = pool_request(f, cmd == IRIX_DMS_POOL_CREATE, arg, uid);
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
	struct dms_pool *p;
	int slot, error = EINVAL;

	rw_enter(&lock, RW_READER);
	p = f->pool;
	slot = f->mapped;
	if (f->fifo != NULL && slot >= 0) {
		p = f->received[slot].pool;
		slot = f->received[slot].slot;
	}
	if (p != NULL && slot != DMS_NO_MAP && *offp == 0 &&
	    (*flagsp & MAP_SHARED) && (prot & ~(VM_PROT_READ | VM_PROT_WRITE)) == 0) {
		size_t stride = round_page(p->params.bytes);
		bool whole = slot == DMS_WHOLE_POOL;
		if (size <= (whole ? p->params.count * stride : stride)) {
			*offp = whole ? 0 : slot * stride;
			*uobjp = p->object;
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
	if (f->fifo != NULL)
		release_fifo(f->fifo);
	for (unsigned i = 0; i < __arraycount(f->received); i++)
		drop_frame(&f->received[i]);
	for (unsigned i = 0; i < __arraycount(f->watches); i++) {
		if (f->watches[i].pool != NULL)
			release_pool(f->watches[i].pool);
		if (f->watches[i].fifo != NULL)
			release_fifo(f->watches[i].fifo);
	}
	kmem_free(f, sizeof(*f));
	files--;
	rw_exit(&lock);
	return 0;
}

static int
dms_stat(file_t *fp, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	const bool clock = fp->f_ops != &dms_ops;
	st->st_mode = S_IFCHR | (clock ? 0444 : 0600);
	st->st_uid = kauth_cred_geteuid(fp->f_cred);
	st->st_gid = kauth_cred_getegid(fp->f_cred);
	st->st_rdev = makedev(cmajor, clock ? 2 : 0);
	st->st_nlink = 1;
	return 0;
}

static const struct fileops dms_ops = {
	.fo_name = "xiridms", .fo_read = fbadop_read, .fo_write = fbadop_write,
	.fo_ioctl = fbadop_ioctl, .fo_fcntl = fnullop_fcntl, .fo_poll = dms_poll,
	.fo_stat = dms_stat, .fo_close = dms_close, .fo_mmap = dms_mmap,
	.fo_kqfilter = fnullop_kqfilter, .fo_restart = fnullop_restart,
};

static const struct fileops clock_ops = {
	.fo_name = "xiriclock", .fo_read = fbadop_read, .fo_write = fbadop_write,
	.fo_ioctl = fbadop_ioctl, .fo_fcntl = fnullop_fcntl, .fo_poll = fnullop_poll,
	.fo_stat = dms_stat, .fo_close = dms_close, .fo_mmap = clock_mmap,
	.fo_kqfilter = fnullop_kqfilter, .fo_restart = fnullop_restart,
};

static int
dms_open(dev_t dev, int flags, int fmt, struct lwp *l)
{
	struct dms_file *f;
	file_t *fp;
	int fd, error;

	const bool clock = minor(dev) == 2;

	if (minor(dev) > 2)
		return ENXIO;
	if (minor(dev) == 1 && kauth_authorize_generic(l->l_cred,
	    KAUTH_GENERIC_ISSUSER, NULL) != 0)
		return EACCES;
	if ((flags & (FREAD | FWRITE)) != (clock ? FREAD : (FREAD | FWRITE)))
		return EACCES;
	if ((error = fd_allocfile(&fp, &fd)) != 0)
		return error;
	f = kmem_zalloc(sizeof(*f), KM_SLEEP);
	f->mapped = DMS_NO_MAP;
	f->supervisor = minor(dev) == 1;
	rw_enter(&lock, RW_WRITER);
	if (stopping) {
		rw_exit(&lock);
		kmem_free(f, sizeof(*f));
		fd_abort(l->l_proc, fp, fd);
		return ENXIO;
	}
	files++;
	rw_exit(&lock);
	return fd_clone(fp, fd, flags, clock ? &clock_ops : &dms_ops, f);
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
	next_id = next_fifo = 20;
	stopping = true;
	error = devsw_attach("xiridms", NULL, &b, &dms_cdevsw, &cmajor);
	if (error) {
		rw_destroy(&lock);
	} else {
		mutex_init(&clock_lock, MUTEX_DEFAULT, IPL_SOFTCLOCK);
		callout_init(&clock_tick, CALLOUT_MPSAFE);
		callout_setfunc(&clock_tick, clock_update, NULL);
	}
	return error;
}

int
irix_dms_quiesce(void)
{
	int error;

	rw_enter(&lock, RW_WRITER);
	error = (files || (clock_object &&
	    atomic_load_relaxed(&clock_object->uo_refs) > 1)) ? EBUSY : 0;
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
	callout_halt(&clock_tick, NULL);
	callout_destroy(&clock_tick);
	mutex_destroy(&clock_lock);
	if (clock_object) {
		uvm_deallocate(kernel_map, clock_address, PAGE_SIZE);
		clock_object = NULL;
	}
	rw_destroy(&lock);
}
