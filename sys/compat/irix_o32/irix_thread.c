/*-
 * Copyright (c) 2026 Salvatore Bognanni
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS;
 * OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
 * OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF
 * ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/* IRIX n32 pthread kernel workers on uniprocessor MIPS. */
#include <sys/param.h>
#include <sys/condvar.h>
#include <sys/kauth.h>
#include <sys/ktrace.h>
#include <sys/kmem.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/syscallargs.h>
#include <sys/systm.h>
#include <uvm/uvm.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm_map.h>
#include <mips/locore.h>
#include <mips/regnum.h>
#include <compat/irix_o32/irix_signal.h>
#include <compat/irix_o32/irix_sproc.h>

#define NS_FLAGS 0x020000ffU
#define PR_EVENT 0x04000000U
#define PRDA_BYTES 4096
#define PRDA_TID_OFFSET 0xe40
#define IRIX_SCHED_RR 2
#define IRIX_RT_MAX 255

struct irix_worker {
	uint32_t prda[PRDA_BYTES / sizeof(uint32_t)];
	uint32_t id;
	LIST_ENTRY(irix_worker) ids;
	unsigned int wakeups;
	kcondvar_t cv;
};

/* Called at IPL_SCHED. Only this process's user threads touch its window.
 * Switching through an unrelated process or the idle LWP needs no copy. */
static void
irix_thread_switchin(struct lwp *l)
{
	struct irix_process *ip = l->l_proc->p_emuldata;
	struct irix_worker *next = l->l_emuldata;
	void *window = (void *)ip->prda_window;

	if (ip->active_worker == next)
		return;
	if (ip->active_worker != NULL)
		memcpy(ip->active_worker->prda, window, PRDA_BYTES);
	memcpy(window, next->prda, PRDA_BYTES);
	ip->active_worker = next;
}

void
irix_thread_exit(struct lwp *l)
{
	struct irix_worker *t = l->l_emuldata;
	struct proc *p = l->l_proc;
	struct irix_process *ip = p->p_emuldata;

	if (t == NULL)
		return;
	mutex_enter(p->p_lock);
	kpreempt_disable();
	lwp_setswitchin(l, NULL);
	if (ip->active_worker == t)
		ip->active_worker = NULL;
	l->l_emuldata = NULL;
	kpreempt_enable();
	if (t->id != 0)
		LIST_REMOVE(t, ids);
	mutex_exit(p->p_lock);
	cv_destroy(&t->cv);
	kmem_free(t, sizeof(*t));
}

/* Exec and exit have drained peers before dropping the wired alias. */
void
irix_threads_release(struct proc *p)
{
	struct irix_process *ip = p->p_emuldata;

	if (ip->prda_window == 0)
		return;
	irix_thread_exit(curlwp);
	uvm_unmap(kernel_map, ip->prda_window, ip->prda_window + PAGE_SIZE);
	ip->prda_window = 0;
	rw_destroy(&ip->maplock);
}

static int
irix_thread_init(struct lwp *l)
{
	struct proc *p = l->l_proc;
	struct irix_process *ip = p->p_emuldata;
	struct vm_map *map = &p->p_vmspace->vm_map;
	struct vm_map_entry *e;
	struct irix_worker *t;
	vaddr_t kva;
	int error;

	if (ip->prda_window != 0)
		return 0;
	if (!irix_share_single(p) || ip->share != NULL)
		return EOPNOTSUPP;
	vm_map_lock_read(map);
	bool valid = uvm_map_lookup_entry(map, IRIX_PRDA_ADDRESS, &e) &&
	    e->end >= IRIX_PRDA_ADDRESS + PAGE_SIZE &&
	    e->protection == (VM_PROT_READ | VM_PROT_WRITE) &&
	    e->object.uvm_obj == NULL && e->aref.ar_amap != NULL &&
	    e->inheritance == MAP_INHERIT_COPY;
	vm_map_unlock_read(map);
	if (!valid)
		return EFAULT;
	/* An independently referenced, cache-colour matched alias. The
	 * scheduler must never fault in the backing page at IPL_SCHED. */
	error = uvm_map_extract(map, IRIX_PRDA_ADDRESS, PAGE_SIZE, kernel_map,
	    &kva, UVM_EXTRACT_CONTIG);
	if (error != 0)
		return error;
	error = uvm_map_pageable(kernel_map, kva, kva + PAGE_SIZE, false, 0);
	if (error != 0)
		goto unmap;
	t = kmem_zalloc(sizeof(*t), KM_SLEEP);
	cv_init(&t->cv, "irixth");
	/* Nothing can schedule a peer until the first lwp_start. */
	ip->prda_window = kva;
	ip->active_worker = t;
	l->l_emuldata = t;
	error = lwp_setswitchin(l, irix_thread_switchin);
	if (error == 0) {
		ip->heap_floor = round_page((vaddr_t)p->p_vmspace->vm_daddr +
		    ptoa(p->p_vmspace->vm_dsize));
		rw_init(&ip->maplock);
		return 0;
	}
	ip->prda_window = 0;
	ip->active_worker = NULL;
	l->l_emuldata = NULL;
	cv_destroy(&t->cv);
	kmem_free(t, sizeof(*t));
unmap:
	uvm_unmap(kernel_map, kva, kva + PAGE_SIZE);
	return error;
}

static void
irix_thread_return(void *arg)
{
	md_child_return(curlwp);
}

int
irix_nsproc(struct lwp *l, const void *args, register_t *retval)
{
	const struct irix_nsproc_args *uap = args;
	struct proc *p = l->l_proc;
	struct irix_process *ip = p->p_emuldata;
	struct { uint32_t entry, arg, flags, sp, len; } desc;
	struct { int32_t priority, policy; } sched;
	struct irix_worker *t, *next, *prev;
	struct lwp *child;
	vaddr_t uarea;
	uint32_t id, pc = SCARG(uap, entry);
	int error;
	pri_t priority = PRI_NONE;
	bool initialized = ip->prda_window == 0;

	if (p->p_md.md_abi != _MIPS_BSD_API_N32 || !ip->threads ||
	    (SCARG(uap, flags) & ~PR_EVENT) != NS_FLAGS)
		return EOPNOTSUPP;
	if (SCARG(uap, desc) > INT32_MAX || SCARG(uap, sched) > INT32_MAX)
		return EFAULT;
	if ((error = copyin((void *)(uintptr_t)SCARG(uap, desc), &desc,
	    sizeof(desc))) != 0)
		return error;
	if (pc == 0 || pc >= INT32_MAX || (pc & 3) != 0 ||
	    desc.sp < 80 || desc.sp > INT32_MAX ||
	    (desc.flags != NS_FLAGS && desc.flags != SCARG(uap, flags)))
		return EINVAL;
	if (desc.len != 0)
		return EOPNOTSUPP;
	if (SCARG(uap, sched) != 0) {
		if (kauth_cred_geteuid(l->l_cred) != 0)
			return EPERM;
		if ((error = copyin((void *)(uintptr_t)SCARG(uap, sched),
		    &sched, sizeof(sched))) != 0)
			return error;
		if (KTRPOINT(p, KTR_USER)) {
			char record[64];
			int n = snprintf(record, sizeof(record),
			    "policy=%d priority=%d", sched.policy, sched.priority);
			ktr_kuser("irix_nsproc", record, n);
		}
		/* Vendor libpthread requests round-robin for system scope. */
		if (sched.policy != IRIX_SCHED_RR)
			return EOPNOTSUPP;
		if (sched.priority < 0 || sched.priority > IRIX_RT_MAX)
			return EINVAL;
		priority = PRI_USER_RT + sched.priority * SCHED_PRI_MAX / IRIX_RT_MAX;
		error = kauth_authorize_process(l->l_cred,
		    KAUTH_PROCESS_SCHEDULER_SETPARAM, p, l, KAUTH_ARG(SCHED_RR),
		    KAUTH_ARG(priority));
		if (error != 0)
			return error;
	}
	if ((error = irix_thread_init(l)) != 0)
		return error;
	t = kmem_zalloc(sizeof(*t), KM_SLEEP);
	cv_init(&t->cv, "irixth");
	uarea = uvm_uarea_alloc();
	if (uarea == 0) {
		error = ENOMEM;
		goto free;
	}
	/* Reserve the lowest free ID before dropping p_lock to create the LWP. */
	mutex_enter(p->p_lock);
	id = 1;
	prev = NULL;
	LIST_FOREACH(next, &ip->workers, ids) {
		if (next->id != id)
			break;
		prev = next;
		id++;
	}
	t->id = id;
	if (prev == NULL)
		LIST_INSERT_HEAD(&ip->workers, t, ids);
	else
		LIST_INSERT_AFTER(prev, t, ids);
	mutex_exit(p->p_lock);
	error = lwp_create(l, p, uarea, LWP_DETACHED, NULL, 0, irix_thread_return,
	    NULL, &child, l->l_class, &l->l_sigmask, &l->l_sigstk);
	if (error != 0) {
		mutex_enter(p->p_lock);
		LIST_REMOVE(t, ids);
		mutex_exit(p->p_lock);
		uvm_uarea_free(uarea);
		goto free;
	}
	/* The caller's view is installed whenever this LWP executes. */
	memcpy(t->prda, (void *)ip->prda_window, PRDA_BYTES);
	t->prda[PRDA_TID_OFFSET / sizeof(uint32_t)] = id;
	struct trapframe *tf = child->l_md.md_utf;
	tf->tf_regs[_R_PC] = pc;
	tf->tf_regs[_R_SP] = (desc.sp & ~15U) - 64;
	tf->tf_regs[_R_RA] = 0;
	tf->tf_regs[_R_A0] = (int32_t)desc.arg;
	tf->tf_regs[_R_A1] = tf->tf_regs[_R_A2] = 0;
	mutex_enter(p->p_lock);
	child->l_emuldata = t;
	if (priority != PRI_NONE) {
		lwp_lock(child);
		child->l_class = SCHED_RR;
		lwp_changepri(child, priority);
		lwp_unlock(child);
	}
	mutex_exit(p->p_lock);
	error = lwp_setswitchin(child, irix_thread_switchin);
	KASSERT(error == 0); /* same kernel as the registered parent */
	lwp_start(child, 0);
	retval[0] = id;
	return 0;
free:
	if (initialized)
		irix_threads_release(p);
	cv_destroy(&t->cv);
	kmem_free(t, sizeof(*t));
	return error;
}

int
irix_thread_ctl(struct lwp *l, uint32_t cmd, uint32_t id, uint32_t signo,
    register_t *retval)
{
	struct proc *p = l->l_proc;
	struct irix_worker *t = l->l_emuldata;
	struct lwp *peer;
	int error = 0;

	if (t == NULL)
		return ENOSYS;
	*retval = 0;
	if (cmd == 1)
		lwp_exit(l);
	if (cmd == 4) {
		/* Hold the target stable across ID lookup and native delivery. */
		if (signo != IRIX_SIGPTINTR && signo >= __arraycount(irix_signal_map))
			return EOPNOTSUPP;
		ksiginfo_t ksi;
		KSI_INIT(&ksi);
		ksi.ksi_signo = signo == IRIX_SIGPTINTR ?
		    IRIX_NATIVE_PTINTR : irix_signal_map[signo];
		ksi.ksi_code = SI_USER;
		ksi.ksi_pid = p->p_pid;
		ksi.ksi_uid = kauth_cred_geteuid(l->l_cred);
		mutex_enter(&proc_lock);
		mutex_enter(p->p_lock);
		error = ESRCH;
		LIST_FOREACH(peer, &p->p_lwps, l_sibling) {
			t = peer->l_emuldata;
			if (t == NULL || t->id != id)
				continue;
			if (lwp_find(p, peer->l_lid) == NULL)
				break;
			/* IRIX drops SIGPTINTR under its default disposition,
			 * including when a sigpoll waiter is already asleep. */
			if (signo == IRIX_SIGPTINTR &&
			    (SIGACTION(p, IRIX_NATIVE_PTINTR).sa_handler == SIG_DFL ||
			     SIGACTION(p, IRIX_NATIVE_PTINTR).sa_handler == SIG_IGN)) {
				error = 0;
				break;
			}
			ksi.ksi_lid = peer->l_lid;
			error = signo == 0 ? 0 : kpsignal2(p, &ksi);
			break;
		}
		mutex_exit(p->p_lock);
		mutex_exit(&proc_lock);
		return error;
	}
	mutex_enter(p->p_lock);
	switch (cmd) {
	case 2: /* PR_THREAD_BLOCK */
		while (t->wakeups == 0 && error == 0)
			error = cv_wait_sig(&t->cv, p->p_lock);
		if (error == 0)
			t->wakeups--;
		break;
	case 3: /* PR_THREAD_UNBLOCK */
		LIST_FOREACH(peer, &p->p_lwps, l_sibling) {
			t = peer->l_emuldata;
			if (t != NULL && t->id == id)
				break;
		}
		if (peer == NULL)
			error = ESRCH;
		else if (t->wakeups == UINT_MAX)
			error = EOVERFLOW;
		else {
			t->wakeups++;
			cv_signal(&t->cv);
		}
		break;
	default:
		error = ENOSYS;
	}
	mutex_exit(p->p_lock);
	return error;
}

#define IRIX_USYNC_INTR_BLOCK	2
#define IRIX_USYNC_UNBLOCK	4
#define IRIX_USYNC_GET_STATE	11
#define IRIX_USYNC_VERSION	1002
#define IRIX_USYNC_MAX_CREDITS	256	/* distinct preposted addresses */

/* Only the prefix used by libc for these operations. The n32 ABI
 * carries the address in a 64-bit field, high word first. */
struct irix_usync_request {
	uint32_t version, pad, addr_hi, addr_lo;
	uint16_t policy, flags;
};

/* A reference to an amap slot is stable when first write materializes or
 * replaces its anon page. File-backed shared entries use the vnode object
 * and byte offset. Neither identity can be reused while a grant is pending. */
struct irix_gate_key {
	struct vm_amap *amap;
	struct uvm_object *file;
	voff_t offset;
};

static int
gate_key_acquire(struct irix_process *ip, vaddr_t addr, struct irix_gate_key *key)
{
	struct vm_map *map = &ip->vm->vm_map;
	struct vm_map_entry *e;
	int error = EOPNOTSUPP;

	if (trunc_page(addr) == IRIX_PRDA_ADDRESS)
		return EOPNOTSUPP;
	for (unsigned i = 0; i < ip->local.count; i++)
		if (addr >= ip->local.range[i].start && addr < ip->local.range[i].end)
			return EOPNOTSUPP;
	vm_map_lock_read(map);
	if (!uvm_map_lookup_entry(map, addr, &e) || UVM_ET_ISSUBMAP(e) ||
	    (e->protection & UVM_PROT_RW) != UVM_PROT_RW) {
		error = EFAULT;
	} else if (e->aref.ar_amap && !UVM_ET_ISNEEDSCOPY(e)) {
		key->amap = e->aref.ar_amap;
		key->offset = ptoa(e->aref.ar_pageoff) + (addr - e->start);
		amap_ref(key->amap, atop(key->offset), 1, 0);
		error = 0;
	} else if (!UVM_ET_ISCOPYONWRITE(e) && UVM_ET_ISOBJ(e) &&
	    e->object.uvm_obj->pgops->pgo_reference &&
	    e->object.uvm_obj->pgops->pgo_detach) {
		key->file = e->object.uvm_obj;
		key->file->pgops->pgo_reference(key->file);
		key->offset = e->offset + (addr - e->start);
		error = 0;
	}
	vm_map_unlock_read(map);
	return error;
}

static void
gate_key_release(struct irix_gate_key *key)
{
	if (key->amap)
		amap_unref(key->amap, atop(key->offset), 1, false);
	else if (key->file)
		key->file->pgops->pgo_detach(key->file);
}

static bool
gate_key_equal(const struct irix_gate_key *a, const struct irix_gate_key *b)
{
	return a->amap == b->amap && a->file == b->file && a->offset == b->offset;
}

struct irix_usync_waiter {
	TAILQ_ENTRY(irix_usync_waiter) link;
	uint32_t address;
	const struct irix_gate_key *object;
	kcondvar_t cv;
	bool granted;
};

struct irix_usync_credit {
	uint32_t address, count;
	struct irix_gate_key object;
};

struct irix_usync_state {
	TAILQ_HEAD(, irix_usync_waiter) waiters;
	unsigned int ncredits;
	struct irix_usync_credit credits[IRIX_USYNC_MAX_CREDITS];
};

/* Exec/exit run after all peer LWPs have returned from their waits.
 * Fork allocates fresh zeroed emulation state for the child. */
void
irix_usync_free(struct irix_usync_state *s)
{
	if (s == NULL)
		return;
	KASSERT(TAILQ_EMPTY(&s->waiters));
	for (unsigned int i = 0; i < s->ncredits; i++)
		gate_key_release(&s->credits[i].object);
	kmem_free(s, sizeof(*s));
}

void
irix_usync_release(struct irix_process *ip)
{
	irix_usync_free(ip->usync);
	ip->usync = NULL;
}

/* The caller holds the process or share-group lock. A state query by
 * ustestsema() observes preposted wakes without allocating a table or
 * consuming a wake. A grant handed directly to a waiter is already spent. */
static struct irix_usync_credit *
irix_usync_credit(struct irix_usync_state *s, uint32_t addr,
    const struct irix_gate_key *object)
{
	if (s != NULL) {
		for (unsigned int i = 0; i < s->ncredits; i++) {
			struct irix_usync_credit *c = &s->credits[i];
			if (object ? gate_key_equal(&c->object, object) :
			    c->address == addr)
				return c;
		}
	}
	return NULL;
}

static int
irix_usync_count(struct irix_usync_state *s, uint32_t addr,
    const struct irix_gate_key *object, register_t *retval)
{
	const struct irix_usync_credit *c = irix_usync_credit(s, addr, object);

	if (c != NULL && c->count > INT_MAX)
		return EOVERFLOW;
	*retval = c == NULL ? 0 : c->count;
	return 0;
}

static int
irix_usync_wait(struct irix_usync_state *s, uint32_t addr,
    const struct irix_gate_key *object, kmutex_t *lock)
{
	struct irix_usync_waiter waiter;
	int error = 0;
	struct irix_usync_credit *c = irix_usync_credit(s, addr, object);

	if (c != NULL) {
		if (--c->count == 0) {
			if (object)
				gate_key_release(&c->object);
			*c = s->credits[--s->ncredits];
		}
		return 0;
	}
	waiter.address = addr;
	waiter.object = object;
	waiter.granted = false;
	cv_init(&waiter.cv, "irixusyn");
	TAILQ_INSERT_TAIL(&s->waiters, &waiter, link);
	while (!waiter.granted && error == 0)
		error = cv_wait_sig(&waiter.cv, lock);
	if (waiter.granted)
		error = 0;	/* wake already handed to this waiter */
	else
		TAILQ_REMOVE(&s->waiters, &waiter, link);
	cv_destroy(&waiter.cv);
	return error;
}

static int
irix_usync_wake(struct irix_usync_state *s, uint32_t addr,
    struct irix_gate_key *object)
{
	struct irix_usync_waiter *w;
	struct irix_usync_credit *credit;

	TAILQ_FOREACH(w, &s->waiters, link) {
		if (object ? !gate_key_equal(w->object, object) :
		    w->address != addr)
			continue;
		TAILQ_REMOVE(&s->waiters, w, link);
		w->granted = true;
		cv_signal(&w->cv);
		return 0;
	}
	credit = irix_usync_credit(s, addr, object);
	if (credit != NULL) {
		if (credit->count == UINT_MAX)
			return EOVERFLOW;
		credit->count++;
		return 0;
	}
	if (s->ncredits == __arraycount(s->credits))
		return EAGAIN;
	credit = &s->credits[s->ncredits++];
	credit->address = addr;
	if (object) {
		/* The prepost owns this reference until it is consumed, even
		 * if the mapping at the original address is replaced. */
		credit->object = *object;
		object->amap = NULL;
		object->file = NULL;
	}
	credit->count = 1;
	return 0;
}

/* Called with the share-group mutex held. Each table uses a single key kind.
 * A waiting process keeps its group's table alive until it returns. */
int
irix_usync_group_op(struct irix_usync_state **table, kmutex_t *lock,
    struct irix_gate_key *object, uint32_t op, bool one_waiter,
    register_t *retval)
{
	KASSERT(mutex_owned(lock));
	if (op == IRIX_USYNC_GET_STATE)
		return irix_usync_count(*table, 0, object, retval);
	if (*table == NULL) {
		*table = kmem_zalloc(sizeof(**table), KM_SLEEP);
		TAILQ_INIT(&(*table)->waiters);
	}
	if (op == IRIX_USYNC_UNBLOCK)
		return irix_usync_wake(*table, 0, object);
	if (one_waiter) {
		struct irix_usync_waiter *w;
		TAILQ_FOREACH(w, &(*table)->waiters, link)
			if (gate_key_equal(w->object, object))
				return EOPNOTSUPP;
	}
	return irix_usync_wait(*table, 0, object, lock);
}

int
irix_usync_cntl(struct lwp *l, const void *args, register_t *retval)
{
	const struct irix_usync_args *uap = args;
	struct proc *p = l->l_proc;
	struct irix_process *ip = p->p_emuldata;
	struct vm_map *map = &p->p_vmspace->vm_map;
	struct vm_map_entry *entry;
	struct irix_usync_request req;
	struct irix_usync_state *spare = NULL;
	const uint32_t op = SCARG(uap, operation);
	const uint32_t ptr = SCARG(uap, request);
	int error;

	if (p->p_md.md_abi != _MIPS_BSD_API_N32 ||
	    (op != IRIX_USYNC_INTR_BLOCK && op != IRIX_USYNC_UNBLOCK &&
	    op != IRIX_USYNC_GET_STATE))
		return ENOSYS;
	if (ptr > INT32_MAX - (sizeof(req) - 1))
		return EFAULT;
	error = copyin((const void *)(uintptr_t)ptr, &req, sizeof(req));
	if (error != 0)
		return error;
	if (KTRPOINT(p, KTR_USER)) {
		char record[100];
		int n = snprintf(record, sizeof(record),
		    "op=%u version=%u addr=%#x:%#x policy=%u flags=%#x",
		    op, req.version, req.addr_hi, req.addr_lo,
		    req.policy, req.flags);
		ktr_kuser("irix_usync", record, n);
	}
	if (p->p_vmspace->vm_refcnt != (ip->share != NULL ? 2 : 1))
		return EOPNOTSUPP;
	/* libpthread leaves policy uninitialized on wake and query. */
	if (req.version != IRIX_USYNC_VERSION || req.flags != 0 ||
	    (op == IRIX_USYNC_INTR_BLOCK && req.policy != 1 &&
	    !(ip->share != NULL && req.policy == 2)))
		return EOPNOTSUPP;
	if (req.addr_hi != 0 || req.addr_lo == 0 || req.addr_lo > INT32_MAX)
		return EFAULT;
	if ((req.addr_lo & 3) != 0)
		return EINVAL;

	*retval = 0;
	/* Shared mappings need a backing-object key across processes. */
	vm_map_lock_read(map);
	if (!uvm_map_lookup_entry(map, req.addr_lo, &entry) ||
	    UVM_ET_ISSUBMAP(entry) || !(entry->protection & VM_PROT_READ))
		error = EFAULT;
	else if (ip->share == NULL && entry->inheritance != MAP_INHERIT_COPY) {
		/* No group can have posted to this process's shared gate. */
		vm_map_unlock_read(map);
		return op == IRIX_USYNC_GET_STATE ? 0 : EOPNOTSUPP;
	}
	vm_map_unlock_read(map);
	if (error != 0)
		return error;

	if (ip->share != NULL) {
		struct irix_gate_key key = { 0 };
		error = gate_key_acquire(ip, req.addr_lo, &key);
		if (error)
			return error;
		error = irix_share_usync(ip, &key, op, req.policy == 2, retval);
		gate_key_release(&key);
		return error;
	}

	mutex_enter(p->p_lock);
	if (op == IRIX_USYNC_GET_STATE) {
		error = irix_usync_count(ip->usync, req.addr_lo, NULL, retval);
		mutex_exit(p->p_lock);
		return error;
	}
	if (ip->usync == NULL) {
		mutex_exit(p->p_lock);
		spare = kmem_zalloc(sizeof(*spare), KM_SLEEP);
		TAILQ_INIT(&spare->waiters);
		mutex_enter(p->p_lock);
		if (ip->usync == NULL) {
			ip->usync = spare;
			spare = NULL;
		}
	}
	if (op == IRIX_USYNC_INTR_BLOCK)
		error = irix_usync_wait(ip->usync, req.addr_lo, NULL, p->p_lock);
	else
		error = irix_usync_wake(ip->usync, req.addr_lo, NULL);
	mutex_exit(p->p_lock);
	if (spare != NULL)
		kmem_free(spare, sizeof(*spare));
	return error;
}
