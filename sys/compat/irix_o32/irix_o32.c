
/*-
 * Copyright (c) 2001 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * This code is derived from software contributed to The NetBSD Foundation
 * by Jason R. Thorpe and by Charles M. Hannum.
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
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Copyright (c) 1988 University of Utah.
 * Copyright (c) 1992, 1993
 *	The Regents of the University of California.  All rights reserved.
 *
 * This code is derived from software contributed to Berkeley by
 * the Systems Programming Group of the University of Utah Computer
 * Science Department and Ralph Campbell.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * from: Utah Hdr: trap.c 1.32 91/04/06
 *
 *	@(#)trap.c	8.5 (Berkeley) 1/11/94
 */

/*
 * Experimental o32/n32 personality, not general IRIX support. Xiri-marked static
 * fixtures and a bounded vendor interpreter path have separate ELF contracts.
 * File and memory mapping support remains deliberately small.
 */
/* exec_elf32_makecmds supplies a 32-bit elf_args object even on LP64. */
#define ELFSIZE 32
#include <sys/cdefs.h>
#include <sys/param.h>
#include <sys/poll.h>
#include <sys/cpu.h>
#include <sys/domain.h>
#include <sys/device.h>
#include <sys/dirent.h>
#include <sys/endian.h>
#include <sys/malloc.h>
#include <sys/exec.h>
#include <sys/exec_elf.h>
#include <sys/fcntl.h>
#include <sys/conf.h>
#include <miscfs/specfs/specdev.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/filio.h>
#include <sys/kauth.h>
#include <sys/kernel.h>
#include <sys/ktrace.h>
#include <sys/kmem.h>
#include <sys/mbuf.h>
#include <sys/mman.h>
#include <sys/namei.h>
#include <sys/module.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/protosw.h>
#include <sys/resourcevar.h>
#include <sys/select.h>
#include <sys/signalvar.h>
#include <sys/socket.h>
#include <sys/socketvar.h>
#include <sys/stat.h>
#include <compat/irix_o32/irix_stat.h>
#include <sys/timevar.h>
#include <sys/ttycom.h>
#include <sys/syscallargs.h>
#include <sys/syscallvar.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/vfs_syscalls.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <uvm/uvm.h>
#include <uvm/uvm_extern.h>
#include <mips/cachectl.h>
#include <mips/locore.h>
#include <mips/regnum.h>
#include <mips/userret.h>
#include <mips/trap.h>
#include <compat/irix_o32/irix_errno.h>
#include <compat/irix_o32/irix_errno_map.h>

#if (!defined(__mips_o32) && !defined(_LP64)) || BYTE_ORDER != BIG_ENDIAN
#error COMPAT_IRIX_O32 requires a big-endian o32 or LP64 kernel
#endif
#ifdef _LP64
#include <compat/netbsd32/netbsd32.h>
#include <compat/netbsd32/netbsd32_exec.h>
#include <compat/netbsd32/netbsd32_syscallargs.h>
#define IRIX_MAXUSER_ADDRESS VM_MAXUSER_ADDRESS32
#else
#define IRIX_MAXUSER_ADDRESS VM_MAXUSER_ADDRESS
#endif

static int compat_irix_o32_modcmd(modcmd_t, void *);
#ifdef _LP64
MODULE(MODULE_CLASS_EXEC, compat_irix_o32, "exec_elf32,compat_netbsd32");
#else
MODULE(MODULE_CLASS_EXEC, compat_irix_o32, "exec_elf32");
#endif

/* Both supported foreign ABIs have signed 32-bit pointers. Never interpret
 * a user register slot as a native pointer or size_t on an LP64 kernel. */
static void *
irix_pointer(uint32_t value)
{

	return (void *)(intptr_t)(int32_t)value;
}

#include <compat/irix_o32/irix_sproc.h>
#include <compat/irix_o32/irix_signal.h>
#include <compat/irix_o32/irix_tty.h>
#include <compat/irix_o32/irix_hdsp.h>
#include <compat/irix_o32/irix_cdrom.h>
#include <compat/irix_o32/irix_vino.h>
#include <compat/irix_o32/irix_evo.h>
#include <compat/irix_o32/irix_dms.h>
#include <compat/irix_o32/irix_usema.h>

static void irix_prda_sigmask(struct lwp *);

void
irix_o32_child_return(void *arg)
{
	struct lwp *l = curlwp;
	const uint32_t pid = l->l_proc->p_pid;

	irix_share_child(l);

	/* The inherited private page preserves library/user data. Updating
	 * only the child PID takes the normal COW path in the child's map. */
	if (copyout(&pid, irix_pointer(IRIX_PRDA_ADDRESS +
	    IRIX_PRDA_SYS_OFFSET), sizeof(pid)) != 0)
		sigexit(l, SIGSEGV);
	struct irix_process *ip = l->l_proc->p_emuldata;
	if (ip->reset_hold) {
		uint32_t flags;
		if (copyin(irix_pointer(IRIX_PRDA_FLAGS), &flags,
		    sizeof(flags)) != 0)
			sigexit(l, SIGSEGV);
		flags &= ~1U;
		if (copyout(&flags, irix_pointer(IRIX_PRDA_FLAGS),
		    sizeof(flags)) != 0)
			sigexit(l, SIGSEGV);
		ip->reset_hold = false;
	}
	child_return(arg);
}

static int
irix_o32_fork(struct lwp *l, const void *args, register_t *rval)
{
	struct vm_map *map = &l->l_proc->p_vmspace->vm_map;
	bool writable;

	if (!irix_share_single(l->l_proc))
		return EOPNOTSUPP;

	/* PRDA is reserved process state. Reject a damaged mapping before
	 * creating a child; the child still handles a later copyout failure. */
	vm_map_lock_read(map);
	writable = uvm_map_checkprot(map,
	    IRIX_PRDA_ADDRESS + IRIX_PRDA_SYS_OFFSET,
	    ((struct irix_process *)l->l_proc->p_emuldata)->threads ?
	    IRIX_PRDA_FLAGS + sizeof(uint32_t) :
	    IRIX_PRDA_ADDRESS + IRIX_PRDA_SYS_OFFSET + sizeof(uint32_t),
	    VM_PROT_WRITE);
	vm_map_unlock_read(map);
	if (!writable)
		return EFAULT;
	return fork1(l, 0, SIGCHLD, NULL, 0, irix_o32_child_return, NULL,
	    rval);
}

struct irix_o32_io_args {
	syscallarg(int32_t) fd;
	syscallarg(uint32_t) buf;
	syscallarg(uint32_t) nbyte;
};

static int
irix_o32_read(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_o32_io_args *uap = args;
	struct sys_read_args native = { 0 };

	SCARG(&native, fd) = SCARG(uap, fd);
	SCARG(&native, buf) = irix_pointer(SCARG(uap, buf));
	SCARG(&native, nbyte) = SCARG(uap, nbyte);
	return sys_read(l, &native, rval);
}

static int
irix_o32_write(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_o32_io_args *uap = args;
	struct sys_write_args native = { 0 };

	SCARG(&native, fd) = SCARG(uap, fd);
	SCARG(&native, buf) = irix_pointer(SCARG(uap, buf));
	SCARG(&native, nbyte) = SCARG(uap, nbyte);
	return sys_write(l, &native, rval);
}

/* Normalized seek arguments: n32 has one 64-bit offset register, while
 * o32 sign-extends its 32-bit offset. Keep the kernel argument slots fixed. */
struct irix_lseek_args {
	syscallarg(int32_t) fd;
	syscallarg(uint32_t) offset_hi;
	syscallarg(uint32_t) offset_lo;
	syscallarg(int32_t) whence;
};

static int
irix_lseek(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_lseek_args *uap = args;
	struct sys_lseek_args native;
	off_t position = 0;
	int error;

	memset(&native, 0, sizeof(native));
	SCARG(&native, fd) = SCARG(uap, fd);
	SCARG(&native, offset) = (int64_t)(((uint64_t)
	    SCARG(uap, offset_hi) << 32) | SCARG(uap, offset_lo));
	SCARG(&native, whence) = SCARG(uap, whence);
	/* IRIX 6.5.22 sends SIGSYS for an unsupported whence selector. */
	if (SCARG(uap, whence) < SEEK_SET || SCARG(uap, whence) > SEEK_END)
		return sys_nosys(l, args, rval);
	error = sys_lseek(l, &native, (register_t *)&position);
	/* The original o32 call reports overflow after advancing the open
	 * description; n32 returns the full offset in v0. */
	if (error == 0 && l->l_proc->p_md.md_abi != _MIPS_BSD_API_N32 &&
	    position > INT32_MAX)
		error = EOVERFLOW;
	if (error == 0)
		*rval = position;
	return error;
}

struct irix_o32_break_args {
	syscallarg(uint32_t) nsize;
};

static bool
irix_private_pthread_vm(struct proc *p)
{
	struct irix_process *ip = p->p_emuldata;

	return ip->prda_window != 0 && ip->share == NULL &&
	    p->p_vmspace->vm_refcnt == 1;
}

struct irix_cacheflush_args {
	syscallarg(uint32_t) address;
	syscallarg(uint32_t) length;
	syscallarg(int32_t) cache;
};

static int
irix_cacheflush(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_cacheflush_args *uap = args;
	vaddr_t start = SCARG(uap, address);
	size_t len = SCARG(uap, length);

	if (start >= IRIX_MAXUSER_ADDRESS || len > IRIX_MAXUSER_ADDRESS - start)
		return EFAULT;
	*rval = 0;
	return mips_user_cacheflush(l->l_proc, start, len, SCARG(uap, cache));
}

static int
irix_o32_break(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_o32_break_args *uap = args;
	struct sys_obreak_args native = { 0 };
	struct proc *p = l->l_proc;
	struct irix_process *ip = p->p_emuldata;
	struct vmspace *vm = p->p_vmspace;
	const vaddr_t end = SCARG(uap, nsize);
	const bool threaded = irix_private_pthread_vm(p);
	int error;

	/* Bound page rounding and prevent vm_dsize underflow on a request
	 * below the data segment. Native obreak enforces RLIMIT_DATA and
	 * refuses to replace an existing mapping while growing the heap. */
	if (end < (vaddr_t)vm->vm_daddr || end > IRIX_MAXUSER_ADDRESS - PAGE_MASK)
		return ENOMEM;
	if (!threaded && !irix_share_single(p)) {
		SCARG(&native, nsize) = irix_pointer(end);
		return irix_share_break(l, &native, rval);
	}
	if (threaded) {
		const vaddr_t next = round_page(end);
		vaddr_t current;
		rlim_t limit;

		/* Older heap pages may contain fixed mappings installed before
		 * pthread initialization. Only release pages acquired since
		 * then, when peer replacement and unmapping are excluded. */
		if (next < ip->heap_floor)
			return EOPNOTSUPP;
		rw_enter(&ip->maplock, RW_WRITER);
		current = round_page((vaddr_t)vm->vm_daddr + ptoa(vm->vm_dsize));
		limit = p->p_rlimit[RLIMIT_AS].rlim_cur;
		if (next > current && (vm->vm_map.size > limit ||
		    next - current > limit - vm->vm_map.size)) {
			rw_exit(&ip->maplock);
			return ENOMEM;
		}
	}
	SCARG(&native, nsize) = irix_pointer(end);
	error = sys_obreak(l, &native, rval);
	if (threaded)
		rw_exit(&ip->maplock);
	if (error == 0)
		*rval = 0;
	return error;
}

static int
irix_o32_nosys(struct lwp *l, const void *args, register_t *rval)
{

	/* Explicit experimental policy: return an error without posting SIGSYS. */
	return ENOSYS;
}

struct irix_o32_syssgi_args {
	syscallarg(int32_t) request;
	syscallarg(uint32_t) arg1;
	syscallarg(uint32_t) arg2;
	syscallarg(uint32_t) arg3;
};

/* Preserve requested placement unless an actual load range is occupied.
 * Relocate the complete layout into one free span, preserving a common
 * displacement modulo every p_align. Only the caller's local copy changes.
 * No mappings are inserted here, and gaps remain unmapped by the vmcmds. */
static int
irix_o32_elfmap_address(struct vm_map *map, Elf32_Phdr ph[2])
{
	struct vm_map_entry *entry;
	vaddr_t found, start, end;
	const vaddr_t limit = 0x40000000;
	const vsize_t span = ph[1].p_vaddr + round_page(ph[1].p_memsz) -
	    ph[0].p_vaddr;
	const vsize_t align = MAX(ph[0].p_align, ph[1].p_align);
	const vaddr_t residue = ph[0].p_vaddr & (align - 1);
	bool collision = false;
	int error = 0;

	vm_map_lock_read(map);
	for (unsigned i = 0; i < 2; i++) {
		if (uvm_map_findspace(map, ph[i].p_vaddr,
		    round_page(ph[i].p_memsz), &found, NULL, 0, 0,
		    UVM_FLAG_FIXED) == NULL)
			collision = true;
	}
	if (!collision)
		goto out;

	/* A bounded bottom-up search, independent of VM_MAP_TOPDOWN. The
	 * historical IRIX personality also used 0x04000000 as its hint.
	 * Jump past occupied entries; do not scan or reserve the whole window. */
	start = 0x04000000 + residue;
	for (;;) {
		if (start > limit - span) {
			error = ENOMEM;
			goto out;
		}
		if (uvm_map_findspace(map, start, span, &found, NULL, 0, 0,
		    UVM_FLAG_FIXED) != NULL)
			break;
		if (!uvm_map_lookup_entry(map, start, &entry))
			entry = entry->next;
		if (entry == &map->header || entry->end > limit) {
			error = ENOMEM;
			goto out;
		}
		end = entry->end;
		KASSERT(end > start);
		/* end <= limit and align <= 1 MiB bound this rounding on o32. */
		start = roundup(end - residue, align) + residue;
	}
	ph[1].p_vaddr = start + (ph[1].p_vaddr - ph[0].p_vaddr);
	ph[0].p_vaddr = start;
out:
	vm_map_unlock_read(map);
	return error;
}

/* Preferred library addresses may use the full 32-bit user address range;
 * freeware libraries commonly request addresses around 0x60000000. The
 * collision fallback above remains bounded below 0x40000000.
 * Two-load ELF mapping. Unlike MAP_FIXED mmap, the exec helpers never replace
 * existing mappings. Journal only mappings we created, including a partial
 * data page before its file read can fail. */
static int
irix_o32_elfmap(struct lwp *l, int fd, uint32_t headers, uint32_t count,
    register_t *rval)
{
	Elf32_Phdr ph[2];
	struct exec_vmcmd cmds[4] = { 0 };
	struct proc *p = l->l_proc;
	struct vm_map *map = &p->p_vmspace->vm_map;
	struct vattr va;
	struct file *fp;
	struct vnode *vp;
	vsize_t total = 0;
	struct irix_process *ip = p->p_emuldata;
	unsigned ncmd = 0, mapped = 0;
	int error;
	bool locked = false;

	CTASSERT(sizeof(ph) == 64);
	if (count != __arraycount(ph))
		return EINVAL;
	if ((error = copyin(irix_pointer(headers), ph, sizeof(ph))) != 0)
		return error;
	if ((fp = fd_getfile(fd)) == NULL)
		return EBADF;
	if ((fp->f_flag & FREAD) == 0) {
		error = EBADF;
		goto out;
	}
	if (fp->f_type != DTYPE_VNODE || fp->f_vnode->v_type != VREG) {
		error = EINVAL;
		goto out;
	}
	vp = fp->f_vnode;
	vn_lock(vp, LK_SHARED | LK_RETRY);
	error = VOP_GETATTR(vp, &va, l->l_cred);
	VOP_UNLOCK(vp);
	if (error != 0)
		goto out;
	/*
	 * Keep file-backed segments within 16 MiB. Performer 3.2 ships
	 * libpf.so.9 with 2 MiB of data and just over 32 MiB of BSS.
	 * Allow the extra space only as demand-zero RW pages. The whole
	 * mapping remains subject to RLIMIT_AS below.
	 */
	const uint32_t filesz_limit = 16 * 1024 * 1024;
	const uint32_t bss_extra = 32 * 1024 * 1024;

	for (unsigned i = 0; i < __arraycount(ph); i++) {
		const Elf32_Phdr *h = &ph[i];
		if (h->p_type != PT_LOAD ||
		    h->p_flags != (i == 0 ? PF_R | PF_X : PF_R | PF_W) ||
		    h->p_memsz == 0 || h->p_memsz > filesz_limit + bss_extra ||
		    h->p_filesz > filesz_limit ||
		    h->p_filesz > h->p_memsz ||
		    (i == 0 && h->p_filesz != h->p_memsz) ||
		    h->p_vaddr < 0x00400000 ||
		    h->p_vaddr > IRIX_MAXUSER_ADDRESS - h->p_memsz ||
		    (h->p_vaddr & (i == 0 ? PAGE_MASK : 4095)) != 0 ||
		    (h->p_offset & (i == 0 ? PAGE_MASK : 4095)) != 0 ||
		    ((h->p_vaddr & PAGE_MASK) != (h->p_offset & PAGE_MASK) &&
		     (i != 1 || h->p_align != 4096 ||
		      (h->p_vaddr & PAGE_MASK) != 0)) ||
		    h->p_align < 4096U ||
		    h->p_align > 1024 * 1024 ||
		    !powerof2(h->p_align) ||
		    h->p_vaddr % h->p_align != h->p_offset % h->p_align ||
		    h->p_offset > INT32_MAX - h->p_filesz ||
		    (uint64_t)h->p_offset + h->p_filesz > va.va_size) {
			error = ENOEXEC;
			goto out;
		}
	}
	if (trunc_page(ph[1].p_vaddr) <
	    round_page(ph[0].p_vaddr + ph[0].p_memsz) ||
	    round_page(ph[1].p_vaddr + ph[1].p_memsz) - ph[0].p_vaddr >
	    32 * 1024 * 1024 + MIN(bss_extra,
	    trunc_page(ph[1].p_memsz - ph[1].p_filesz)) ||
	    ph[0].p_offset != 0 ||
	    (ph[1].p_filesz != 0 && ph[1].p_offset < ph[0].p_filesz)) {
		error = ENOEXEC;
		goto out;
	}
	/* A 4 KiB data boundary may sit halfway through an 8 KiB page.
	 * Normalize only this owned header copy before collision/limit checks.
	 * Nonempty data includes the preceding file bytes; pure BSS gets a
	 * zero-filled prefix. RX and RW virtual pages must remain disjoint.
	 * Their file pages may overlap: native private COW preserves the RX
	 * mapping and backing file when the RW alias is modified. */
	const vsize_t prefix = ph[1].p_vaddr & PAGE_MASK;
	ph[1].p_vaddr -= prefix;
	ph[1].p_offset -= prefix;
	if (ph[1].p_filesz != 0)
		ph[1].p_filesz += prefix;
	ph[1].p_memsz += prefix;
	total = round_page(ph[0].p_memsz) + round_page(ph[1].p_memsz);
	/*
	 * A pthread group owns one vmspace. Serialize placement, the
	 * address-space limit check and rollback against other ELF maps
	 * and non-fixed mmap, heap resizing and private stack protection.
	 * Fixed mmap and munmap still require irix_share_single(), so a peer cannot
	 * replace an extent in our rollback journal.
	 */
	if (irix_private_pthread_vm(p)) {
		rw_enter(&ip->maplock, RW_WRITER);
		locked = true;
	} else if (!irix_share_single(p)) {
		error = EOPNOTSUPP;
		goto out;
	}
	if ((map->flags & VM_MAP_WIREFUTURE) != 0) {
		error = EOPNOTSUPP;
		goto out;
	}
	if ((rlim_t)map->size + total > p->p_rlimit[RLIMIT_AS].rlim_cur) {
		error = ENOMEM;
		goto out;
	}
	if ((error = irix_o32_elfmap_address(map, ph)) != 0)
		goto out;
	vn_lock(vp, LK_SHARED | LK_RETRY);
	if ((vp->v_mount->mnt_flag & MNT_NOEXEC) != 0)
		error = EACCES;
	else if ((error = VOP_ACCESS(vp, VEXEC, l->l_cred)) == 0)
		error = vn_marktext(vp);
	/* Recheck file size after marking text prevents concurrent writers. */
	if (error == 0)
		error = VOP_GETATTR(vp, &va, l->l_cred);
	VOP_UNLOCK(vp);
	if (error != 0)
		goto out;
	for (unsigned i = 0; i < __arraycount(ph); i++) {
		const Elf32_Phdr *h = &ph[i];
		const vm_prot_t prot = i == 0 ? VM_PROT_READ | VM_PROT_EXECUTE :
		    VM_PROT_READ | VM_PROT_WRITE;
		/* A 4 KiB file offset at an 8 KiB virtual boundary cannot use
		 * the vnode pager. Copy that RW segment into owned anonymous
		 * pages; the existing journal handles failed reads and BSS. */
		const vsize_t paged = (h->p_offset & PAGE_MASK) != 0 ? 0 :
		    i == 0 ? round_page(h->p_filesz) : trunc_page(h->p_filesz);
		if ((uint64_t)h->p_offset + h->p_filesz > va.va_size) {
			error = ENOEXEC;
			goto out;
		}
		if (paged != 0)
			cmds[ncmd++] = (struct exec_vmcmd){
			    .ev_proc = vmcmd_map_pagedvn, .ev_addr = h->p_vaddr,
			    .ev_len = paged, .ev_offset = h->p_offset,
			    .ev_vp = vp, .ev_prot = prot };
		if (paged < h->p_filesz)
			cmds[ncmd++] = (struct exec_vmcmd){
			    .ev_proc = vmcmd_map_readvn, .ev_addr = h->p_vaddr + paged,
			    .ev_len = h->p_filesz - paged, .ev_offset = h->p_offset + paged,
			    .ev_vp = vp, .ev_prot = prot };
		if (round_page(h->p_filesz) < round_page(h->p_memsz))
			cmds[ncmd++] = (struct exec_vmcmd){
			    .ev_proc = vmcmd_map_zero,
			    .ev_addr = h->p_vaddr + round_page(h->p_filesz),
			    .ev_len = round_page(h->p_memsz) - round_page(h->p_filesz),
			    .ev_prot = prot };
	}
	KASSERT(ncmd <= __arraycount(cmds));
	for (unsigned i = 0; i < ncmd; i++) {
		struct exec_vmcmd *cmd = &cmds[i];
		if (cmd->ev_proc == vmcmd_map_readvn) {
			/* Only the RW tail uses readvn. Allocate zero-filled memory
			 * first, recording ownership even if the following read fails. */
			struct exec_vmcmd zero = *cmd;
			zero.ev_len = round_page(zero.ev_len);
			error = vmcmd_map_zero(l, &zero);
			if (error != 0)
				goto rollback;
			mapped++;
			error = vmcmd_readvn(l, cmd);
		} else {
			error = (*cmd->ev_proc)(l, cmd);
			if (error == 0)
				mapped++;
		}
		if (error != 0)
			goto rollback;
	}
	*rval = ph[0].p_vaddr;
	goto out;
rollback:
	while (mapped != 0) {
		struct exec_vmcmd *cmd = &cmds[--mapped];
		uvm_unmap(map, cmd->ev_addr, cmd->ev_addr + round_page(cmd->ev_len));
	}
out:
	if (locked)
		rw_exit(&ip->maplock);
	fd_putfile(fd);
	return error;
}

/* SGI_INVENT exposes whole inventory records to the two 32-bit ABIs. */
static int
irix_inventory(const struct irix_o32_syssgi_args *uap, register_t *rval)
{
	struct {
		uint32_t next;
		int32_t class, type, controller, unit, state;
	} records[5] = {
		{ .class = 3, .type = 9,	/* INV_MEMORY, INV_MAIN_MB */
		  .state = howmany((uint64_t)physmem, (1024 * 1024) / PAGE_SIZE) },
		{ .class = 9, .type = 5 }	/* INV_SCSI, INV_CDROM */
	};
	size_t count;
	device_t vino, evo, hal;
	uint32_t rev;
	bool camera;

	CTASSERT(sizeof(records[0]) == 24);
	switch (SCARG(uap, arg1)) {
	case 1:			/* SGI_INV_SIZEOF */
		*rval = sizeof(records[0]);
		return 0;
	case 2:			/* SGI_INV_READ */
		count = 1;
		if (irix_cdrom_inventory(&records[1].controller, &records[1].unit,
		    &records[1].state))
			count++;
		/* INV_VIDEO, INV_VIDEO_VINO. The revision is in bits 0..3;
		 * bit 4 identifies the digital IndyCam accessory. */
		vino = device_find_by_driver_unit_acquire("vino", 0);
		if (vino != NULL) {
			prop_dictionary_t props = device_properties(vino);
			if (prop_dictionary_get_uint32(props, "vino-revision", &rev) &&
			    prop_dictionary_get_bool(props, "indycam-present", &camera)) {
				records[count].class = 12;
				records[count].type = 3;
				records[count].controller = 0;
				records[count].unit = 0;
				records[count].state = (rev & 0x0f) | (camera ? 0x10 : 0);
				count++;
			}
			device_release(vino);
		}
		/* IRIX lists the first Personal Video as unit 1, but the
		 * Video Library calls it board 0. Only report an attached
		 * capture engine, never an empty slot or failed probe. */
		evo = device_find_by_driver_unit_acquire("evo", 0);
		if (evo != NULL) {
			if (prop_dictionary_get_uint32(device_properties(evo),
			    "evo-revision", &rev)) {
				records[count].class = 12; /* INV_VIDEO */
				records[count].type = 12;  /* INV_VIDEO_EVO */
				records[count].unit = 1;
				records[count].state = rev;
				count++;
			}
			device_release(evo);
		}
		hal = device_find_by_driver_unit_acquire("haltwo", 0);
		if (hal != NULL) {
			if (prop_dictionary_get_uint32(device_properties(hal),
			    "hal2-revision", &rev)) {
				records[count].class = 10; /* INV_AUDIO */
				records[count].type = 3;   /* INV_AUDIO_A2 */
				records[count].state = rev;
				count++;
			}
			device_release(hal);
		}
		count = uimin(count, SCARG(uap, arg3) / sizeof(records[0]));
		*rval = count * sizeof(records[0]);
		return *rval ? copyout(records, irix_pointer(SCARG(uap, arg2)),
		    *rval) : 0;
	default:
		return EINVAL;
	}
}

static int
irix_o32_syssgi(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_o32_syssgi_args * const uap = args;

	switch (SCARG(uap, request)) {
	case 5: /* SGI_INVENT */
		return irix_inventory(uap, rval);
	case 13: { /* SGI_QUERY_CYCLECNTR: period in picoseconds and mmap offset */
		const uint32_t period = 1000000;
		int error = copyout(&period, irix_pointer(SCARG(uap, arg1)),
		    sizeof(period));
		*rval = IRIX_CLOCK_OFFSET;
		return error;
	}
	case 165: /* SGI_CYCLECNTR_SIZE, in bits */
		*rval = 32;
		return 0;
	case 130: { /* SGI_GET_UST, used by dmGetUST */
		struct bintime uptime, boot;
		struct timespec ts;
		struct timeval now;
		struct { int32_t sec, usec; } wall;
		uint64_t ust;
		int error;

		binuptime(&uptime);
		bintime2timespec(&uptime, &ts);
		ust = (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
		if (SCARG(uap, arg2) != 0) {
			getbinboottime(&boot);
			bintime_add(&boot, &uptime);
			bintime2timeval(&boot, &now);
			if (now.tv_sec < INT32_MIN || now.tv_sec > INT32_MAX)
				return EOVERFLOW;
			wall.sec = now.tv_sec;
			wall.usec = now.tv_usec;
		}
		error = copyout(&ust, irix_pointer(SCARG(uap, arg1)), sizeof(ust));
		if (!error && SCARG(uap, arg2) != 0)
			error = copyout(&wall, irix_pointer(SCARG(uap, arg2)), sizeof(wall));
		*rval = 0;
		return error;
	}
	case 109: { /* SGI_FDHI: one beyond the highest currently open fd. */
		filedesc_t *fdp = l->l_proc->p_fd;

		mutex_enter(&fdp->fd_lock);
		*rval = fdp->fd_lastfile + 1;
		mutex_exit(&fdp->fd_lock);
		return 0;
	}
	case 20: /* SGI_SETSID: native session ownership and authorization. */
		return sys_setsid(l, NULL, rval);
	case 21: { /* SGI_SETPGID */
		struct sys_setpgid_args ua;
		const int32_t pid = (int32_t)SCARG(uap, arg1);
		const int32_t pgid = (int32_t)SCARG(uap, arg2);

		/* IRIX 6.5.22 accepts MAXPID here, but getpgid excludes it.
		 * Validate the group before looking up the target process. */
		if (pgid < 0 || pgid > 0x7ffffff0)
			return EINVAL;
		if (pid < 0)
			return ESRCH;
		SCARG(&ua, pid) = pid;
		SCARG(&ua, pgid) = pgid;
		return sys_setpgid(l, &ua, rval);
	}
	case 64: { /* SGI_GETPGID */
		struct sys_getpgid_args ua;
		const int32_t pid = (int32_t)SCARG(uap, arg1);

		if (pid < 0 || pid >= 0x7ffffff0)
			return EINVAL;
		SCARG(&ua, pid) = pid;
		return sys_getpgid(l, &ua, rval);
	}
	case 65: { /* SGI_GETSID */
		struct sys_getsid_args ua;

		SCARG(&ua, pid) = (int32_t)SCARG(uap, arg1);
		return sys_getsid(l, &ua, rval);
	}
	case 68: /* SGI_ELFMAP */
		return irix_o32_elfmap(l, (int32_t)SCARG(uap, arg1),
		    SCARG(uap, arg2), SCARG(uap, arg3), rval);
	case 22: /* SGI_SYSCONF */
		switch (SCARG(uap, arg1)) {
		case 3: /* _SC_CLK_TCK: IRIX sginap units, not native hz */
			*rval = 100;
			return 0;
		case 11: /* _SC_PAGESIZE */
			*rval = PAGE_SIZE;
			return 0;
		case 28: /* _SC_MAC: no IRIX mandatory access control */
			*rval = 0;
			return 0;
		case 29: /* _SC_CAP: CAP_SYS_DISABLED, traditional uid permissions */
			*rval = 0;
			return 0;
		default:
			return EINVAL;
		}
	case 85: { /* SGI_PROC_ATTR_GET */
		/* IRIX 6.5.22m proc_attr_get bounds copyinstr to 80 bytes. */
		char name[80];
		/* Effective, permitted, inheritable 64-bit IRIX capability masks.
		 * This personality has no IRIX capabilities. NetBSD credentials
		 * and authorization still govern every native operation. */
		const uint64_t caps[3] = { 0, 0, 0 };
		int error;

		CTASSERT(sizeof(caps) == 24);
		if (SCARG(uap, arg1) == 0 || SCARG(uap, arg2) == 0)
			return EINVAL;
		error = copyinstr(irix_pointer(SCARG(uap, arg1)),
		    name, sizeof(name), NULL);
		if (error != 0)
			return error;
		if (strcmp(name, "SGI_CAP_PROCESS") != 0)
			return ENOATTR;
		error = copyout(caps, irix_pointer(SCARG(uap, arg2)), sizeof(caps));
		if (error != 0)
			return error;
		*rval = 0;
		return 0;
	}
	default:
		/* Other syssgi operations, including setters, remain
		 * unsupported; a successful capability query grants no privilege. */
		return ENOSYS;
	}
}

struct irix_o32_open_args {
	syscallarg(uint32_t) path;
	syscallarg(int32_t) flags;
	syscallarg(uint32_t) mode;
};

/* IRIX uses the historical SVR4 open flag assignments for this subset. */
static int
irix_o32_open(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_o32_open_args * const uap = args;
	struct sys_open_args native = { 0 };
	const uint32_t flags = SCARG(uap, flags);
	const uint32_t supported = 3 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 |
	    0x80 | 0x100 | 0x200 | 0x400 | 0x800 | 0x8000;
	int converted, error;

	if ((flags & ~supported) != 0 || (flags & 3) == 3)
		return EINVAL;
	converted = (flags & 3) == 2 ? O_RDWR : (flags & 3) == 1 ? O_WRONLY : O_RDONLY;
	if (flags & 0x8)
		converted |= O_APPEND;
	/* Canonicalize legacy NDELAY to native NONBLOCK, retaining native
	 * I/O error behavior rather than introducing a second file flag. */
	if (flags & (0x4 | 0x80))
		converted |= O_NONBLOCK;
	if (flags & 0x10)
		converted |= O_SYNC;
	if (flags & 0x20)
		converted |= O_DSYNC;
	if (flags & 0x40)
		converted |= O_RSYNC;
	if (flags & 0x100)
		converted |= O_CREAT;
	if (flags & 0x200)
		converted |= O_TRUNC;
	if (flags & 0x400)
		converted |= O_EXCL;
	if (flags & 0x800)
		converted |= O_NOCTTY;
	if (flags & 0x8000)
		converted |= O_DIRECT;
	SCARG(&native, flags) = converted;
	SCARG(&native, path) = irix_pointer(SCARG(uap, path));
	SCARG(&native, mode) = SCARG(uap, mode);
	error = sys_open(l, &native, rval);
	if (error == 0)
		irix_tty_open(l, *rval, converted);
	return error;
}

struct irix_creat_args {
	syscallarg(uint32_t) path;
	syscallarg(uint32_t) mode;
};

static int
irix_creat(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_creat_args *uap = args;
	struct irix_o32_open_args open = { 0 };

	SCARG(&open, path) = SCARG(uap, path);
	SCARG(&open, flags) = 0x301;	/* O_WRONLY | O_CREAT | O_TRUNC */
	SCARG(&open, mode) = SCARG(uap, mode);
	return irix_o32_open(l, &open, rval);
}

struct irix_two_paths_args {
	syscallarg(uint32_t) from;
	syscallarg(uint32_t) to;
};

static int
irix_link(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_two_paths_args *uap = args;
	int error;

	/* SGI link() links a source symlink itself, including a dangling one. */
	error = do_sys_linkat(l, AT_FDCWD, irix_pointer(SCARG(uap, from)),
	    AT_FDCWD, irix_pointer(SCARG(uap, to)), 0, rval);
	if (error == 0)
		*rval = 0;
	return error;
}

/* Rename uses explicit foreign pointers and native POSIX vnode semantics.
 * Preserve both hard-link names when they already identify the same file;
 * native lookup owns emulation-root selection, permissions and atomicity. */
static int
irix_rename(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_two_paths_args *uap = args;
	char from[MAXPATHLEN], to[MAXPATHLEN];
	size_t fromlen, tolen;
	int error;

	/* Validate both original strings before lookup or modification. IRIX
	 * ignores trailing slashes here, including on ordinary files. */
	error = copyinstr(irix_pointer(SCARG(uap, from)), from,
	    sizeof(from), &fromlen);
	if (error != 0)
		return error;
	error = copyinstr(irix_pointer(SCARG(uap, to)), to,
	    sizeof(to), &tolen);
	if (error != 0)
		return error;
	while (fromlen > 2 && from[fromlen - 2] == '/')
		from[--fromlen - 1] = '\0';
	while (tolen > 2 && to[tolen - 2] == '/')
		to[--tolen - 1] = '\0';
	error = do_sys_rename(from, to, UIO_SYSSPACE, 1);
	if (error == ENOTEMPTY)
		error = EEXIST;
	if (error == 0)
		*rval = 0;
	return error;
}

/* Preserve the target bytes; only the new link's pathname is looked up. */
struct irix_symlink_args {
	syscallarg(uint32_t) target;
	syscallarg(uint32_t) link;
};

static int
irix_symlink(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_symlink_args *uap = args;
	char target[MAXPATHLEN], link[MAXPATHLEN];
	size_t len;
	int error;

	error = copyinstr(irix_pointer(SCARG(uap, target)), target,
	    sizeof(target), NULL);
	if (error != 0)
		return error;
	error = copyinstr(irix_pointer(SCARG(uap, link)), link,
	    sizeof(link), &len);
	if (error != 0)
		return error;
	/* IRIX ignores final slashes on the new link, not in its target. */
	while (len > 2 && link[len - 2] == '/')
		link[--len - 1] = '\0';
	error = do_sys_symlink(target, link, UIO_SYSSPACE);
	if (error == 0)
		*rval = 0;
	return error;
}

struct irix_file_times_args {
	syscallarg(uint32_t) path;
	syscallarg(uint32_t) times;
};

static int
irix_set_file_times(struct lwp *l, uint32_t address,
    const struct timespec *times, register_t *rval)
{
	struct vnode *vp;
	char path[MAXPATHLEN];
	size_t len;
	int error;

	error = copyinstr(irix_pointer(address), path,
	    sizeof(path), &len);
	if (error != 0)
		return error;
	while (len > 2 && path[len - 2] == '/')
		path[--len - 1] = '\0';
	error = namei_simple_kernel(path, NSM_FOLLOW_TRYEMULROOT, &vp);
	if (error != 0)
		return error;
	error = do_sys_utimens(l, vp, NULL, FOLLOW,
	    times, UIO_SYSSPACE);
	vrele(vp);
	if (error == 0)
		*rval = 0;
	return error;
}

/* Legacy utime supplies two time_t seconds, each signed 32-bit in o32/n32. */
static int
irix_utime(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_file_times_args *uap = args;
	int32_t seconds[2];
	struct timespec times[2];
	int error;

	if (SCARG(uap, times) == 0)
		return irix_set_file_times(l, SCARG(uap, path), NULL, rval);
	error = copyin(irix_pointer(SCARG(uap, times)), seconds,
	    sizeof(seconds));
	if (error != 0)
		return error;
	for (size_t i = 0; i < __arraycount(seconds); i++) {
		/* NetBSD vattr reserves -1 seconds for an omitted attribute. */
		if (seconds[i] == -1)
			return EINVAL;
		times[i].tv_sec = seconds[i];
		times[i].tv_nsec = 0;
	}
	return irix_set_file_times(l, SCARG(uap, path), times, rval);
}

static int
irix_utimets(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_file_times_args *uap = args;
	struct irix_stat_time input[2];
	struct timespec times[2];
	int error;

	if (SCARG(uap, times) != 0) {
		error = copyin(irix_pointer(SCARG(uap, times)), input,
		    sizeof(input));
		if (error != 0)
			return error;
		for (unsigned i = 0; i < __arraycount(input); i++) {
			/* Do not interpret foreign negative values as native
			 * UTIME_NOW/UTIME_OMIT. Noncanonical values are rejected. */
			if (input[i].nsec < 0 || input[i].nsec >= 1000000000)
				return EINVAL;
			/* Native vattr reserves -1 seconds as VNOVAL. Do not
			 * report success while silently leaving a time unchanged. */
			if (input[i].sec == -1)
				return EINVAL;
			times[i].tv_sec = input[i].sec;
			times[i].tv_nsec = input[i].nsec;
		}
	}
	return irix_set_file_times(l, SCARG(uap, path),
	    SCARG(uap, times) != 0 ? times : NULL, rval);
}

/* Removal keeps native vnode permissions, sticky-directory policy and
 * emulation-root lookup. IRIX ignores final slashes, even on symlinks. */
struct irix_remove_args {
	syscallarg(uint32_t) path;
};

static int
irix_remove_path(uint32_t address, char *path)
{
	size_t len;
	int error;

	error = copyinstr(irix_pointer(address), path, MAXPATHLEN, &len);
	if (error != 0)
		return error;
	while (len > 2 && path[len - 2] == '/')
		path[--len - 1] = '\0';
	return 0;
}

static void
irix_remove_abort(struct nameidata *nd)
{
	VOP_ABORTOP(nd->ni_dvp, &nd->ni_cnd);
	if (nd->ni_dvp == nd->ni_vp)
		vrele(nd->ni_dvp);
	else
		vput(nd->ni_dvp);
	vput(nd->ni_vp);
}

static int
irix_unlink(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_remove_args *uap = args;
	char path[MAXPATHLEN];
	struct pathbuf *pb;
	struct nameidata nd;
	int error, lookup_error;

	error = irix_remove_path(SCARG(uap, path), path);
	if (error != 0)
		return error;
	/* Delegate removal itself, including native veriexec/fileassoc hooks. */
	error = do_sys_unlink(path, UIO_SYSSPACE);
	if (error == 0)
		*rval = 0;
	if (error != EPERM)
		return error;
	/* IRIX reports a denied sticky-directory lookup as EACCES, but an
	 * attempt to unlink a directory as EPERM. Classify only the failed
	 * operation: this second lookup never removes anything. If a racing
	 * change makes it pass, preserve the original native error. */
	pb = pathbuf_create(path);
	if (pb == NULL)
		return error;
	NDINIT(&nd, DELETE, LOCKPARENT | LOCKLEAF | TRYEMULROOT, pb);
	lookup_error = namei(&nd);
	if (lookup_error == 0)
		irix_remove_abort(&nd);
	pathbuf_destroy(pb);
	return lookup_error == EPERM ? EACCES : error;
}

static int
irix_rmdir(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_remove_args *uap = args;
	char path[MAXPATHLEN];
	struct pathbuf *pb;
	struct nameidata nd;
	struct vnode *vp;
	int error;

	error = irix_remove_path(SCARG(uap, path), path);
	if (error != 0)
		return error;
	/* sys_rmdir only accepts a user string. Use the same locked DELETE
	 * lookup and VOP_RMDIR lifetime rules for our normalized kernel path;
	 * never follow a final symlink or split lookup from removal. */
	pb = pathbuf_create(path);
	if (pb == NULL)
		return ENOMEM;
	NDINIT(&nd, DELETE, LOCKPARENT | LOCKLEAF | TRYEMULROOT, pb);
	error = namei(&nd);
	if (error != 0) {
		if (error == EPERM)
			error = EACCES;
		goto out;
	}
	vp = nd.ni_vp;
	if ((vp->v_vflag & VV_ROOT) != 0 ||
	    (vp->v_type == VDIR && vp->v_mountedhere != NULL))
		error = EBUSY;
	else if (nd.ni_dvp == vp)
		error = EINVAL;
	else if (vp->v_type != VDIR)
		error = ENOTDIR;
	if (error != 0) {
		irix_remove_abort(&nd);
		goto out;
	}
	error = VOP_RMDIR(nd.ni_dvp, vp, &nd.ni_cnd);
	vput(nd.ni_dvp);
	if (error == 0)
		*rval = 0;
	else if (error == ENOTEMPTY)
		error = EEXIST;
out:
	pathbuf_destroy(pb);
	return error;
}

/* Filesystem statistics are obtained with native lookup and credentials.
 * IRIX statvfs uses 32-bit counters on o32 and 64-bit counters on n32;
 * statvfs64 explicitly selects the latter layout on either ABI. */
struct irix_statvfs_tail {
	uint32_t fsid;
	char basetype[16];
	uint32_t flag, namemax;
	char fstr[32];
	uint32_t filler[16];
};
struct irix_statvfs_small {
	uint32_t bsize, frsize, blocks, bfree, bavail, files, ffree, favail;
	struct irix_statvfs_tail tail;
};
struct irix_statvfs_wide {
	uint32_t bsize, frsize;
	uint64_t blocks, bfree, bavail, files, ffree, favail;
	struct irix_statvfs_tail tail;
};
struct irix_statvfs_args {
	syscallarg(uint32_t) path_or_fd;
	syscallarg(uint32_t) buffer;
};

static int
irix_pstatvfs(struct lwp *l, uint32_t address, struct statvfs *sb)
{
	char path[MAXPATHLEN];
	struct vnode *vp;
	size_t len;
	int error;

	/* As with xstat, IRIX accepts a regular file followed by slashes. */
	error = copyinstr(irix_pointer(address), path, sizeof(path), &len);
	if (error != 0)
		return error;
	while (len > 2 && path[len - 2] == '/')
		path[--len - 1] = '\0';
	error = namei_simple_kernel(path, NSM_FOLLOW_TRYEMULROOT, &vp);
	if (error != 0)
		return error;
	error = dostatvfs(vp->v_mount, sb, l, MNT_WAIT, 1);
	vrele(vp);
	return error;
}

static int
irix_statvfs_common(struct lwp *l, const void *args, register_t *rval,
    bool descriptor, bool wide)
{
	const struct irix_statvfs_args *uap = args;
	union {
		struct irix_statvfs_small small;
		struct irix_statvfs_wide wide;
	} out;
	struct irix_statvfs_tail *tail;
	struct statvfs *sb;
	size_t len;
	int error;

	CTASSERT(sizeof(struct irix_statvfs_small) == 156);
	CTASSERT(sizeof(struct irix_statvfs_wide) == 184);
	CTASSERT(offsetof(struct irix_statvfs_small, tail) == 32);
	CTASSERT(offsetof(struct irix_statvfs_wide, tail) == 56);

	sb = STATVFSBUF_GET();
	if (descriptor)
		error = do_sys_fstatvfs(l, (int32_t)SCARG(uap, path_or_fd),
		    MNT_WAIT, sb);
	else
		error = irix_pstatvfs(l, SCARG(uap, path_or_fd), sb);
	if (error != 0)
		goto done;
	wide = wide || l->l_proc->p_md.md_abi == _MIPS_BSD_API_N32;
	if (sb->f_bsize > UINT32_MAX || sb->f_frsize > UINT32_MAX ||
	    sb->f_fsid > UINT32_MAX || sb->f_namemax > UINT32_MAX ||
	    (!wide && (sb->f_blocks > UINT32_MAX || sb->f_bfree > UINT32_MAX ||
	    sb->f_bavail > UINT32_MAX || sb->f_files > UINT32_MAX ||
	    sb->f_ffree > UINT32_MAX || sb->f_favail > UINT32_MAX))) {
		error = EOVERFLOW;
		goto done;
	}
	/* Initialize all foreign padding and reserved bytes before copyout. */
	memset(&out, 0, sizeof(out));
	if (wide) {
		out.wide.bsize = sb->f_bsize;
		out.wide.frsize = sb->f_frsize;
		out.wide.blocks = sb->f_blocks;
		out.wide.bfree = sb->f_bfree;
		out.wide.bavail = sb->f_bavail;
		out.wide.files = sb->f_files;
		out.wide.ffree = sb->f_ffree;
		out.wide.favail = sb->f_favail;
		tail = &out.wide.tail;
		len = sizeof(out.wide);
	} else {
		out.small.bsize = sb->f_bsize;
		out.small.frsize = sb->f_frsize;
		out.small.blocks = sb->f_blocks;
		out.small.bfree = sb->f_bfree;
		out.small.bavail = sb->f_bavail;
		out.small.files = sb->f_files;
		out.small.ffree = sb->f_ffree;
		out.small.favail = sb->f_favail;
		tail = &out.small.tail;
		len = sizeof(out.small);
	}
	tail->fsid = sb->f_fsid;
	strlcpy(tail->basetype, sb->f_fstypename, sizeof(tail->basetype));
	tail->namemax = sb->f_namemax;
	/* NetBSD rejects overlong names instead of truncating them. */
	tail->flag = 0x4;
	if (sb->f_flag & MNT_RDONLY)
		tail->flag |= 0x1;
	if (sb->f_flag & MNT_NOSUID)
		tail->flag |= 0x2;
	if (sb->f_flag & MNT_NODEV)
		tail->flag |= 0x20000000;
	if (sb->f_flag & MNT_LOCAL)
		tail->flag |= 0x80000000;
	error = copyout(&out, irix_pointer(SCARG(uap, buffer)), len);
	if (error == 0)
		*rval = 0;
done:
	STATVFSBUF_PUT(sb);
	return error;
}

static int
irix_statvfs(struct lwp *l, const void *args, register_t *rval)
{
	return irix_statvfs_common(l, args, rval, false, false);
}

static int
irix_fstatvfs(struct lwp *l, const void *args, register_t *rval)
{
	return irix_statvfs_common(l, args, rval, true, false);
}

static int
irix_statvfs64(struct lwp *l, const void *args, register_t *rval)
{
	return irix_statvfs_common(l, args, rval, false, true);
}

static int
irix_fstatvfs64(struct lwp *l, const void *args, register_t *rval)
{
	return irix_statvfs_common(l, args, rval, true, true);
}

/* Directory creation uses native lookup, effective credentials, umask and
 * filesystem ownership policy. Native CREATE lookup selects the emulation
 * parent when present and falls back to the native namespace otherwise. */
struct irix_mkdir_args {
	syscallarg(uint32_t) path;
	syscallarg(uint32_t) mode;
};

static int
irix_mkdir(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_mkdir_args *uap = args;
	char path[MAXPATHLEN];
	size_t len;
	int error;

	/* IRIX returns EEXIST for a regular file followed by slashes.
	 * Check the original length before trimming, as for xstat/access. */
	error = copyinstr(irix_pointer(SCARG(uap, path)), path,
	    sizeof(path), &len);
	if (error != 0)
		return error;
	while (len > 2 && path[len - 2] == '/')
		path[--len - 1] = '\0';
	error = do_sys_mkdir(path, SCARG(uap, mode), UIO_SYSSPACE);
	if (error == 0)
		*rval = 0;
	return error;
}

/* IRIX 6.5.22 uses zero for getpgrp and any nonzero value for the
 * System V setpgrp operation. Repeating it as a group leader is a no-op.
 * Native session creation owns the controlling-terminal and group state. */
struct irix_pgrpsys_args {
	syscallarg(int32_t) set;
};

static int
irix_pgrpsys(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_pgrpsys_args *uap = args;
	int error;

	error = sys_getpgrp(l, NULL, rval);
	if (error != 0 || SCARG(uap, set) == 0 ||
	    *rval == l->l_proc->p_pid)
		return error;
	return sys_setsid(l, NULL, rval);
}

struct irix_chdir_args {
	syscallarg(uint32_t) path;
};

static int
irix_chdir(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_chdir_args *uap = args;
	struct sys_chdir_args native = { 0 };

	SCARG(&native, path) = irix_pointer(SCARG(uap, path));
	return sys_chdir(l, &native, rval);
}

struct irix_chmod_args {
	syscallarg(uint32_t) path;
	syscallarg(uint32_t) mode;
};

static int
irix_chmod(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_chmod_args *uap = args;
	struct sys_chmod_args native = { 0 };

	SCARG(&native, path) = irix_pointer(SCARG(uap, path));
	SCARG(&native, mode) = SCARG(uap, mode);
	return sys_chmod(l, &native, rval);
}

struct irix_chown_args {
	syscallarg(uint32_t) path;
	syscallarg(uint32_t) uid;
	syscallarg(uint32_t) gid;
};

static int
irix_chown(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_chown_args *uap = args;
	struct sys___posix_chown_args native = { 0 };

	SCARG(&native, path) = irix_pointer(SCARG(uap, path));
	SCARG(&native, uid) = SCARG(uap, uid);
	SCARG(&native, gid) = SCARG(uap, gid);
	return sys___posix_chown(l, &native, rval);
}

static int
irix_lchown(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_chown_args *uap = args;
	struct sys___posix_lchown_args native = { 0 };

	SCARG(&native, path) = irix_pointer(SCARG(uap, path));
	SCARG(&native, uid) = SCARG(uap, uid);
	SCARG(&native, gid) = SCARG(uap, gid);
	return sys___posix_lchown(l, &native, rval);
}

struct irix_access_args {
	syscallarg(uint32_t) path;
	syscallarg(int32_t) mode;
};

static int
irix_access(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_access_args *uap = args;
	const int mode = SCARG(uap, mode);
	struct nameidata nd;
	struct pathbuf *pb;
	kauth_cred_t cred;
	char path[MAXPATHLEN];
	size_t len;
	int error, vmode = 0;

	CTASSERT(MAXPATHLEN == 1024);
	if ((mode & ~(R_OK | W_OK | X_OK)) != 0)
		return EINVAL;
	error = copyinstr(irix_pointer(SCARG(uap, path)), path,
	    sizeof(path), &len);
	if (error != 0)
		return error;
	while (len > 2 && path[len - 2] == '/')
		path[--len - 1] = '\0';
	pb = pathbuf_create(path);
	if (pb == NULL)
		return ENOMEM;
	/* As in native access, both pathname search and the leaf check use
	 * real IDs. Keep supplementary groups and the process's own credentials
	 * intact; native vnode authorization remains authoritative. */
	cred = kauth_cred_dup(l->l_cred);
	kauth_cred_seteuid(cred, kauth_cred_getuid(l->l_cred));
	kauth_cred_setegid(cred, kauth_cred_getgid(l->l_cred));
	NDINIT(&nd, LOOKUP, FOLLOW | LOCKLEAF | LOCKSHARED | TRYEMULROOT, pb);
	nd.ni_cnd.cn_cred = cred;
	error = namei(&nd);
	if (error == 0) {
		if (mode & R_OK)
			vmode |= VREAD;
		if (mode & W_OK)
			vmode |= VWRITE;
		if (mode & X_OK)
			vmode |= VEXEC;
		if (vmode != 0) {
			error = VOP_ACCESS(nd.ni_vp, vmode, cred);
			if (error == 0 && (vmode & VWRITE))
				error = vn_writechk(nd.ni_vp);
		}
		vput(nd.ni_vp);
	}
	kauth_cred_free(cred);
	pathbuf_destroy(pb);
	if (error == 0)
		*rval = 0;
	return error;
}

/* IRIX checks the path before the version selector and output buffer. */
struct irix_xstat_args {
	syscallarg(int32_t) version;
	syscallarg(uint32_t) path;
	syscallarg(uint32_t) buf;
};

static uint32_t
irix_stat_device(dev_t dev)
{
	/* SVR4/IRIX device encoding; no native dev_t is copied to userland. */
	return ((major(dev) & 0x3fffU) << 18) | (minor(dev) & 0x3ffffU);
}

/* IRIX libc's getpty recognizes the first 400 master/slave device numbers.
 * Translate only actual native PTY character devices, never filesystem IDs
 * or other character/block devices. Native ownership and mode stay intact. */
static uint32_t
irix_stat_rdev(const struct stat *st)
{
	extern const struct cdevsw ptc_cdevsw, pts_cdevsw;
	const struct cdevsw *sw;

	if (!S_ISCHR(st->st_mode) && !S_ISBLK(st->st_mode))
		return 0;
	if (S_ISCHR(st->st_mode) && minor(st->st_rdev) < 400) {
		sw = cdevsw_lookup(st->st_rdev);
		if (sw == &ptc_cdevsw)
			return (14U << 18) | minor(st->st_rdev);
		if (sw == &pts_cdevsw)
			return (15U << 18) | minor(st->st_rdev);
	}
	return irix_stat_device(st->st_rdev);
}

/* Shared fixed-width serialization; callers establish native metadata first. */
static int
irix_stat_copyout(struct lwp *l, const struct stat *st, int32_t stat_version,
    uint32_t buf, register_t *rval)
{
	union {
		struct irix_stat_small small;
		struct irix_stat_wide wide;
	} out;
	size_t bytes;
	int error;
	bool wide;

	CTASSERT(sizeof(struct irix_stat_small) == 136);
	CTASSERT(sizeof(struct irix_stat_wide) == 152);
	CTASSERT(offsetof(struct irix_stat_small, atim) == 56);
	CTASSERT(offsetof(struct irix_stat_wide, size) == 56);
	CTASSERT(offsetof(struct irix_stat_wide, atim) == 68);
	CTASSERT(offsetof(struct irix_stat_wide, blocks) == 96);
	CTASSERT(offsetof(struct irix_stat_wide, fstype) == 104);
	if (stat_version != 2 && stat_version != 3)
		return EINVAL;
	wide = stat_version == 3 ||
	    l->l_proc->p_md.md_abi == _MIPS_BSD_API_N32;
	memset(&out, 0, sizeof(out));
	/* Both layouts have the same named fields but different widths/offsets.
	 * Filesystem identities/allocation come from the native vnode. IRIX
	 * project IDs are unavailable; fstype explicitly describes that gap. */
#define IRIX_STAT_FIELDS(dst) do { \
	(dst).dev = irix_stat_device(st->st_dev); \
	(dst).ino = st->st_ino; \
	(dst).mode = st->st_mode; \
	(dst).nlink = st->st_nlink; \
	(dst).uid = st->st_uid; \
	(dst).gid = st->st_gid; \
	(dst).rdev = irix_stat_rdev(st); \
	(dst).atim.sec = st->st_atimespec.tv_sec; \
	(dst).atim.nsec = st->st_atimespec.tv_nsec; \
	(dst).mtim.sec = st->st_mtimespec.tv_sec; \
	(dst).mtim.nsec = st->st_mtimespec.tv_nsec; \
	(dst).ctim.sec = st->st_ctimespec.tv_sec; \
	(dst).ctim.nsec = st->st_ctimespec.tv_nsec; \
	(dst).blksize = st->st_blksize; \
	strlcpy((dst).fstype, "unknown", sizeof((dst).fstype)); \
} while (0)
	if (wide) {
		IRIX_STAT_FIELDS(out.wide);
		out.wide.size = st->st_size;
		out.wide.blocks = st->st_blocks;
		bytes = sizeof(out.wide);
	} else {
		IRIX_STAT_FIELDS(out.small);
		/* The measured o32 version-2 interface saturates large file sizes. */
		out.small.size = MIN(st->st_size, INT32_MAX);
		out.small.blocks = st->st_blocks;
		bytes = sizeof(out.small);
	}
#undef IRIX_STAT_FIELDS
	/* Unaligned buffers are accepted, and a page fault can leave the
	 * accessible prefix copied. Do not preflight or roll back copyout. */
	error = copyout(&out, irix_pointer(buf), bytes);
	if (error == 0)
		*rval = 0;
	return error;
}

static int
irix_path_stat(struct lwp *l, const void *args, register_t *rval,
    bool follow)
{
	const struct irix_xstat_args *uap = args;
	struct stat st;
	struct nameidata nd;
	struct pathbuf *pb;
	char path[MAXPATHLEN];
	size_t len;
	int error;

	CTASSERT(MAXPATHLEN == 1024);
	error = copyinstr(irix_pointer(SCARG(uap, path)), path,
	    sizeof(path), &len);
	if (error != 0)
		return error;
	/* Unlike native stat, measured IRIX accepts trailing slashes on files.
	 * Apply the length limit before removing them, and preserve root '/'. */
	while (len > 2 && path[len - 2] == '/')
		path[--len - 1] = '\0';
	pb = pathbuf_create(path);
	if (pb == NULL)
		return ENOMEM;
	NDINIT(&nd, LOOKUP, (follow ? FOLLOW : NOFOLLOW) | LOCKLEAF |
	    TRYEMULROOT, pb);
	error = namei(&nd);
	if (error == 0) {
		error = vn_stat(nd.ni_vp, &st);
		vput(nd.ni_vp);
	}
	pathbuf_destroy(pb);
	if (error != 0)
		return error;
	return irix_stat_copyout(l, &st, SCARG(uap, version),
	    SCARG(uap, buf), rval);
}

static int
irix_xstat(struct lwp *l, const void *args, register_t *rval)
{
	return irix_path_stat(l, args, rval, true);
}

static int
irix_lxstat(struct lwp *l, const void *args, register_t *rval)
{
	/* The final component is the link itself, even with trailing slashes. */
	return irix_path_stat(l, args, rval, false);
}

struct irix_readlink_args {
	syscallarg(uint32_t) path;
	syscallarg(uint32_t) buf;
	syscallarg(int32_t) count;
};

static int
irix_readlink(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_readlink_args *uap = args;
	struct pathbuf *pb;
	struct nameidata nd;
	struct vnode *vp;
	struct iovec iov;
	struct uio uio;
	char path[MAXPATHLEN], *target;
	size_t len, count, allocated;
	int error;

	/* Preserve IRIX's pathname ordering and trailing-slash treatment. */
	error = copyinstr(irix_pointer(SCARG(uap, path)), path,
	    sizeof(path), &len);
	if (error != 0)
		return error;
	while (len > 2 && path[len - 2] == '/')
		path[--len - 1] = '\0';
	pb = pathbuf_create(path);
	if (pb == NULL)
		return ENOMEM;
	NDINIT(&nd, LOOKUP, NOFOLLOW | LOCKLEAF | LOCKSHARED | TRYEMULROOT, pb);
	error = namei(&nd);
	pathbuf_destroy(pb);
	if (error != 0)
		return error;
	vp = nd.ni_vp;
	if (vp->v_type != VLNK) {
		error = EINVAL;
		goto out;
	}
	if ((vp->v_mount->mnt_flag & MNT_SYMPERM) != 0 &&
	    (error = VOP_ACCESS(vp, VREAD, l->l_cred)) != 0)
		goto out;
	/* The observed signed negative count behaves like zero capacity. */
	count = SCARG(uap, count) > 0 ? SCARG(uap, count) : 0;
	if (count == 0) {
		*rval = 0;
		goto out;
	}
	count = MIN(count, MAXPATHLEN);
	allocated = count;
	target = kmem_alloc(allocated, KM_SLEEP);
	iov.iov_base = target;
	iov.iov_len = count;
	memset(&uio, 0, sizeof(uio));
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_rw = UIO_READ;
	UIO_SETUP_SYSSPACE(&uio);
	uio.uio_resid = count;
	/* Some native fast-symlink implementations discard uiomove errors.
	 * Read into kernel memory, then own the fault-reporting user copy. */
	error = VOP_READLINK(vp, &uio, l->l_cred);
	if (error == 0) {
		count -= uio.uio_resid;
		error = copyout(target, irix_pointer(SCARG(uap, buf)), count);
		if (error == 0)
			*rval = count;
	}
	kmem_free(target, allocated);
out:
	vput(vp);
	return error;
}

struct irix_fxstat_args {
	syscallarg(int32_t) version;
	syscallarg(int32_t) fd;
	syscallarg(uint32_t) buf;
};

static int
irix_fxstat(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_fxstat_args *uap = args;
	struct stat st;
	int error;

	/* Native descriptor ownership and file operations remain authoritative. */
	error = do_sys_fstat(SCARG(uap, fd), &st);
	if (error != 0)
		return error;
	return irix_stat_copyout(l, &st, SCARG(uap, version),
	    SCARG(uap, buf), rval);
}

/* The measured raw IRIX time trap has no arguments. The libc wrapper,
 * not the kernel, handles the optional time_t destination. */
static int
irix_time(struct lwp *l, const void *args, register_t *rval)
{
	struct timeval now;

	microtime(&now);
	*rval = (int32_t)now.tv_sec;
	return 0;
}

struct irix_gettimeofday_args {
	syscallarg(uint32_t) tv;
};

static int
irix_gettimeofday(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_gettimeofday_args *uap = args;
	struct timeval now;
	struct { int32_t sec, usec; } tv;
	int error;

	CTASSERT(sizeof(tv) == 8);
	microtime(&now);
	tv.sec = (int32_t)now.tv_sec;
	tv.usec = (int32_t)now.tv_usec;
	/* One destination only, including EFAULT for NULL. Native copyout
	 * permits unaligned buffers and preserves measured partial writes
	 * when a destination crosses into an inaccessible page. */
	error = copyout(&tv, irix_pointer(SCARG(uap, tv)), sizeof(tv));
	if (error == 0)
		*rval = 0;
	return error;
}

/* IRIX o32 and n32 both use four signed 32-bit interval-timer fields. */
struct irix_itimerval {
	int32_t interval_sec, interval_usec;
	int32_t value_sec, value_usec;
};
CTASSERT(sizeof(struct irix_itimerval) == 16);

struct irix_getitimer_args {
	syscallarg(int32_t) which;
	syscallarg(uint32_t) value;
};

struct irix_setitimer_args {
	syscallarg(int32_t) which;
	syscallarg(uint32_t) value;
	syscallarg(uint32_t) oldvalue;
};

static int
irix_timer_copyout(struct proc *p, int which, uint32_t addr)
{
	struct itimerval timer;
	struct irix_itimerval wire;
	int error;

	if (which < ITIMER_REAL || which > ITIMER_PROF)
		return EINVAL;
	error = dogetitimer(p, which, &timer);
	if (error != 0)
		return error;
	wire.interval_sec = timer.it_interval.tv_sec;
	wire.interval_usec = timer.it_interval.tv_usec;
	wire.value_sec = timer.it_value.tv_sec;
	wire.value_usec = timer.it_value.tv_usec;
	return copyout(&wire, irix_pointer(addr), sizeof(wire));
}

static int
irix_getitimer(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_getitimer_args *uap = args;

	*rval = 0;
	return irix_timer_copyout(l->l_proc, SCARG(uap, which),
	    SCARG(uap, value));
}

static int
irix_setitimer(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_setitimer_args *uap = args;
	const int which = SCARG(uap, which);
	struct irix_itimerval wire;
	struct itimerval timer;
	int error;

	if (which < ITIMER_REAL || which > ITIMER_PROF)
		return EINVAL;
	error = copyin(irix_pointer(SCARG(uap, value)), &wire, sizeof(wire));
	if (error != 0)
		return error;
	timer.it_interval.tv_sec = wire.interval_sec;
	timer.it_interval.tv_usec = wire.interval_usec;
	timer.it_value.tv_sec = wire.value_sec;
	timer.it_value.tv_usec = wire.value_usec;
	if (SCARG(uap, oldvalue) != 0) {
		/* IRIX validates the new time before writing the old value. */
		if (itimerfix(&timer.it_value) || itimerfix(&timer.it_interval))
			return EINVAL;
		error = irix_timer_copyout(l->l_proc, which, SCARG(uap, oldvalue));
		if (error != 0)
			return error;
	}
	*rval = 0;
	return dosetitimer(l->l_proc, which, &timer);
}

/* Both supported IRIX ABIs use 32-bit fd-mask words and timeval fields. */
struct irix_select_args {
	syscallarg(int32_t) nd;
	syscallarg(uint32_t) in;
	syscallarg(uint32_t) out;
	syscallarg(uint32_t) ex;
	syscallarg(uint32_t) tv;
};

#define IRIX_SELECT_MAXFD 1024

static int
irix_select(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_select_args *uap = args;
	struct { int32_t sec, usec; } tv;
	struct timespec timeout, *ts = NULL;
	__fd_mask bits[6 * howmany(IRIX_SELECT_MAXFD, 32)] = { 0 };
	const uint32_t pointers[3] = {
	    SCARG(uap, in), SCARG(uap, out), SCARG(uap, ex)
	};
	int nd = SCARG(uap, nd), error, count = 0;
	size_t words, bytes;

	CTASSERT(sizeof(tv) == 8);
	CTASSERT(sizeof(__fd_mask) == 4 && NFDBITS == 32);
	/* IRIX reads and validates the timeval before touching any fd set;
	 * it never writes the timeout back, including on a timeout return. */
	if (SCARG(uap, tv) != 0) {
		error = copyin(irix_pointer(SCARG(uap, tv)), &tv, sizeof(tv));
		if (error != 0)
			return error;
		if (tv.sec < 0 || tv.usec < 0 || tv.usec >= 1000000)
			return EINVAL;
		timeout.tv_sec = tv.sec;
		timeout.tv_nsec = tv.usec * 1000;
		ts = &timeout;
	}
	/* Negative nfds examines no descriptors on the measured IRIX release.
	 * Cap this experimental subset before any size arithmetic. Unlike IRIX's
	 * allocation-dependent truncation, all selected invalid fds in the
	 * requested range are reported as EBADF by the native scan. */
	if (nd < 0)
		nd = 0;
	if (nd > IRIX_SELECT_MAXFD)
		return EINVAL;
	words = howmany(nd, 32);
	bytes = words * sizeof(bits[0]);
	for (size_t i = 0; i < 3; i++) {
		if (pointers[i] == 0 || bytes == 0)
			continue;
		if ((pointers[i] & 3) != 0)
			return EFAULT;
		error = copyin(irix_pointer(pointers[i]), bits + i * words,
		    bytes);
		if (error != 0)
			return error;
	}
	error = selcommon_kern(rval, nd, bits, ts);
	if (error != 0)
		return error;
	/* IRIX counts distinct ready descriptors, not ready bits across sets.
	 * Count before copyout so aliased output sets cannot lose readiness. */
	for (size_t i = 0; i < words; i++) {
		uint32_t mask = UINT32_MAX;
		if (i == words - 1 && (nd & 31) != 0)
			mask = (1U << (nd & 31)) - 1;
		uint32_t ready = (bits[3 * words + i] |
		    bits[4 * words + i] | bits[5 * words + i]) & mask;
		while (ready != 0) {
			ready &= ready - 1;
			count++;
		}
		/* Bits outside nfds in the final word are preserved by IRIX. */
		for (size_t j = 0; j < 3; j++)
			bits[(j + 3) * words + i] |= bits[j * words + i] & ~mask;
	}
	/* A failed set copyout does not prevent later sets from being updated. */
	error = 0;
	for (size_t i = 0; i < 3; i++) {
		if (pointers[i] == 0 || bytes == 0)
			continue;
		int copy_error = copyout(bits + (i + 3) * words,
		    irix_pointer(pointers[i]), bytes);
		if (error == 0)
			error = copy_error;
	}
	if (error != 0)
		return error;
	*rval = count;
	return 0;
}

struct irix_o32_mmap_args {
	syscallarg(uint32_t) addr;
	syscallarg(uint32_t) len;
	syscallarg(int32_t) prot;
	syscallarg(int32_t) flags;
	syscallarg(int32_t) fd;
	syscallarg(int32_t) pos;
};

static int
irix_o32_mmap(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_o32_mmap_args * const uap = args;
	struct sys_mmap_args native = { 0 };
	const int flags = SCARG(uap, flags);
	const int type = flags & 0x3;
	int held_fd = -1, error;
	struct irix_process *ip = l->l_proc->p_emuldata;
	struct irix_localset next;
	bool local_plan = false, filegrow = false;

	/* IRIX SHARED=0x1, PRIVATE=0x2, FIXED=0x10, AUTOGROW=0x40,
	 * LOCAL=0x80, AUTORESRV=0x100. No other foreign flags reach
	 * the native call: in particular 0x1000 is NOT MAP_ANON. */
	if (SCARG(uap, addr) >= IRIX_MAXUSER_ADDRESS ||
	    SCARG(uap, len) == 0 ||
	    (SCARG(uap, prot) & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0 ||
	    (flags & ~0x1d3) != 0 || (type != 0x1 && type != 0x2) ||
	    SCARG(uap, pos) < 0 ||
	    (SCARG(uap, pos) & PAGE_MASK) != 0)
		return EINVAL;
	if ((flags & 0x10) != 0) {
		const uint64_t size = ((uint64_t)SCARG(uap, len) +
		    PAGE_MASK) & ~(uint64_t)PAGE_MASK;
		if ((SCARG(uap, addr) & PAGE_MASK) != 0)
			return EINVAL;
		if (size > IRIX_MAXUSER_ADDRESS - SCARG(uap, addr))
			return ENOMEM;
	}
	if ((flags & 0x80) && !irix_share_single(l->l_proc))
		return EOPNOTSUPP;
	if (flags & 0x10) {
		if (!irix_share_single(l->l_proc))
			return EOPNOTSUPP;
		error = irix_local_plan(&ip->local, SCARG(uap, addr),
		    SCARG(uap, addr) + round_page((vsize_t)SCARG(uap, len)),
		    (flags & 0x80) != 0, &next);
		if (error)
			return error;
		local_plan = true;
	} else if ((flags & 0x80) && ip->local.count == IRIX_LOCAL_MAX)
		return ENOMEM;
	if ((flags & 0x40) != 0) {
		file_t *fp;
		const int fd = SCARG(uap, fd);

		/* /dev/zero has no file extent to grow. Native mmap converts
		 * this device to anonymous memory, retaining the sharing type.
		 * Shared regular files are extended on a supported access to a
		 * page beyond EOF, including a signal-mask result copy. */
		if ((fp = fd_getfile(fd)) == NULL)
			return EBADF;
		if (fp->f_type == DTYPE_VNODE && fp->f_vnode->v_type == VREG &&
		    type == 0x1) {
			filegrow = true;
		} else if (fp->f_type != DTYPE_VNODE ||
		    fp->f_vnode->v_type != VCHR ||
		    fp->f_vnode->v_rdev != zerodev) {
			fd_putfile(fd);
			return EINVAL;
		}
		/* Retain this descriptor reference through sys_mmap so a
		 * concurrent close cannot replace it with another file after
		 * the AUTOGROW check. Native mmap still owns authorization. */
		held_fd = fd;
	}
	/* AUTORESRV requests delayed swap reservation. UVM's anonymous
	 * mappings already use demand allocation/COW without reserving swap
	 * for the full extent here. No native flag is needed (MAP_NORESERVE
	 * is unimplemented). Native resource limits and fault-time memory
	 * pressure policy still apply; this does not emulate IRIX's swap
	 * accounting or its exhaustion guarantees.
	 * Native mmap owns descriptor/protection checks, page rounding and
	 * fixed replacement. Non-fixed hints retain their fallback behavior. */
	SCARG(&native, addr) = irix_pointer(SCARG(uap, addr));
	SCARG(&native, len) = SCARG(uap, len);
	SCARG(&native, prot) = SCARG(uap, prot);
	SCARG(&native, flags) = (type == 0x1 ? MAP_SHARED : MAP_PRIVATE) |
	    ((flags & 0x10) != 0 ? MAP_FIXED : 0);
	SCARG(&native, fd) = SCARG(uap, fd);
	SCARG(&native, pos) = SCARG(uap, pos); /* signed 32-bit to native off_t */
	if (ip->prda_window != 0)
		rw_enter(&ip->maplock, RW_WRITER);
	error = irix_share_mmap(l, &native, rval, filegrow);
	if (ip->prda_window != 0)
		rw_exit(&ip->maplock);
	if (error == 0) {
		if (!local_plan && (flags & 0x80)) {
			int e = irix_local_plan(&ip->local, *rval,
			    *rval + round_page((vsize_t)SCARG(uap, len)), true, &next);
			KASSERT(e == 0);
			local_plan = true;
		}
		if (local_plan)
			ip->local = next;
	}
	if (held_fd >= 0)
		fd_putfile(held_fd);
	return error;
}

struct irix_o32_munmap_args {
	syscallarg(uint32_t) addr;
	syscallarg(int32_t) len;
};

static int
irix_o32_munmap(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_o32_munmap_args * const uap = args;
	struct sys_munmap_args native = { 0 };
	struct irix_process *ip = l->l_proc->p_emuldata;
	struct irix_localset next;
	int error;

	if ((int32_t)SCARG(uap, len) <= 0 ||
	    ((vaddr_t)SCARG(uap, addr) & PAGE_MASK) != 0)
		return EINVAL;
	SCARG(&native, addr) = irix_pointer(SCARG(uap, addr));
	SCARG(&native, len) = SCARG(uap, len);
	if ((uint64_t)SCARG(uap, addr) + round_page((uint64_t)SCARG(uap, len)) > IRIX_MAXUSER_ADDRESS)
		return EINVAL;
	if (!irix_share_single(l->l_proc))
		return irix_share_unmap(l, SCARG(uap, addr),
		    SCARG(uap, addr) + round_page((vsize_t)SCARG(uap, len)));
	error = irix_local_plan(&ip->local, SCARG(uap, addr),
	    SCARG(uap, addr) + round_page((vsize_t)SCARG(uap, len)), false, &next);
	if (error)
		return error;
	error = sys_munmap(l, &native, rval);
	if (error == 0)
		ip->local = next;
	return error;
}

struct irix_o32_mprotect_args {
	syscallarg(uint32_t) addr;
	syscallarg(int32_t) len;
	syscallarg(int32_t) prot;
};

/* Called with the pthread maplock held. Native mprotect skips holes;
 * verify the entire range before changing any of its protections. */
static int
irix_thread_guard_range(struct vm_map *map, vaddr_t start, vaddr_t end)
{
	struct vm_map_entry *entry;
	int error = 0;

	if (start < IRIX_PRDA_ADDRESS + PAGE_SIZE && end > IRIX_PRDA_ADDRESS)
		return EOPNOTSUPP;

	vm_map_lock_read(map);
	while (start < end) {
		if (!uvm_map_lookup_entry(map, start, &entry)) {
			error = ENOMEM;
			break;
		}
		if (UVM_ET_ISSUBMAP(entry) || entry->object.uvm_obj != NULL ||
		    entry->inheritance != MAP_INHERIT_COPY) {
			error = EOPNOTSUPP;
			break;
		}
		start = entry->end;
	}
	vm_map_unlock_read(map);
	return error;
}

static int
irix_o32_mprotect(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_o32_mprotect_args * const uap = args;
	struct sys_mprotect_args native = { 0 };
	struct proc *p = l->l_proc;
	struct irix_process *ip = p->p_emuldata;
	const bool threaded = irix_private_pthread_vm(p);
	const vaddr_t start = SCARG(uap, addr);
	const int32_t len = SCARG(uap, len), prot = SCARG(uap, prot);
	int error;

	if (!threaded && !irix_share_single(p))
		return EOPNOTSUPP;
	if (len <= 0 || (start & PAGE_MASK) != 0 ||
	    (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0)
		return EINVAL;
	SCARG(&native, addr) = irix_pointer(start);
	SCARG(&native, len) = len;
	SCARG(&native, prot) = prot;
	if (!threaded)
		return sys_mprotect(l, &native, rval);

	if (start >= IRIX_MAXUSER_ADDRESS ||
	    round_page((vsize_t)len) > IRIX_MAXUSER_ADDRESS - start)
		return EINVAL;
	if (prot & PROT_EXEC)
		return EOPNOTSUPP;
	rw_enter(&ip->maplock, RW_WRITER);
	error = irix_thread_guard_range(&p->p_vmspace->vm_map, start,
	    start + round_page((vsize_t)len));
	if (error == 0)
		error = sys_mprotect(l, &native, rval);
	rw_exit(&ip->maplock);
	return error;
}

struct irix_msync_args {
	syscallarg(uint32_t) addr;
	syscallarg(uint32_t) len;
	syscallarg(int32_t) flags;
};

static int
irix_msync(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_msync_args *uap = args;
	struct sys___msync13_args native = { 0 };

	CTASSERT(MS_ASYNC == 1 && MS_INVALIDATE == 2 && MS_SYNC == 4);
	SCARG(&native, addr) = irix_pointer(SCARG(uap, addr));
	SCARG(&native, len) = SCARG(uap, len);
	SCARG(&native, flags) = SCARG(uap, flags);
	return sys___msync13(l, &native, rval);
}

struct irix_o32_sysmp_args {
	syscallarg(int32_t) command;
	syscallarg(uint32_t) arg1;
	syscallarg(uint32_t) arg2;
	syscallarg(uint32_t) arg3;
	syscallarg(uint32_t) arg4;
};

enum {
	IRIX_MP_NPROCS = 1, IRIX_MP_NAPROCS = 2,
	IRIX_MP_SASZ = 9, IRIX_MP_SAGET = 10, IRIX_MP_PGSIZE = 14,
	IRIX_MP_SCHED = 13, IRIX_MP_SAGET1 = 15,
	IRIX_MPSA_SINFO = 1, IRIX_MPSA_RMINFO = 8
};

/* The same 32-bit word layouts are used by o32 and n32. */
struct irix_sysinfo {
	uint32_t cpu[6];		/* idle, user, kernel, wait, sxbrk, intr */
	uint32_t wait[5];
	uint32_t other[59];
};

struct irix_rminfo {
	uint32_t freemem, availsmem, availrmem, bufmem, physmem;
	uint32_t dchunkpages, pmapmem, strmem, chunkpages, dpages;
	uint32_t emptymem, ravailrmem;
};
CTASSERT(sizeof(struct irix_sysinfo) == 280);
CTASSERT(sizeof(struct irix_rminfo) == 48);

static void
irix_sysmp_cpu(struct irix_sysinfo *si, int cpuid)
{
	CPU_INFO_ITERATOR cii;
	struct cpu_info *ci;
	uint64_t ticks[CPUSTATES] = { 0 };
	const unsigned int rate = stathz ? stathz : hz;

	for (CPU_INFO_FOREACH(cii, ci)) {
		if (cpuid >= 0 && cpu_index(ci) != (unsigned int)cpuid)
			continue;
		for (int i = 0; i < CPUSTATES; i++)
			ticks[i] += ci->ci_schedstate.spc_cp_time[i];
	}
	/* IRIX exports cumulative ticks at 100 Hz and wraps at 32 bits. */
	si->cpu[0] = ticks[CP_IDLE] * 100 / rate;
	si->cpu[1] = (ticks[CP_USER] + ticks[CP_NICE]) * 100 / rate;
	si->cpu[2] = ticks[CP_SYS] * 100 / rate;
	si->cpu[5] = ticks[CP_INTR] * 100 / rate;
}

static void
irix_sysmp_memory(struct irix_rminfo *rm)
{
	/* NetBSD reports these counters in native pages, as does MP_PGSIZE. */
	const int freepages = uvm_availmem(true);
	const int64_t dirty = cpu_count_get(CPU_COUNT_FILEDIRTY);
	const int64_t files = cpu_count_get(CPU_COUNT_FILECLEAN) + dirty +
	    cpu_count_get(CPU_COUNT_FILEUNKNOWN);

	rm->physmem = physmem;
	rm->freemem = rm->emptymem = MIN((uint32_t)freepages, rm->physmem);
	rm->availrmem = MIN(rm->physmem, (uint32_t)MAX(freepages,
	    uvmexp.npages - uvmexp.wired));
	rm->ravailrmem = rm->availrmem;
	rm->availsmem = MIN((uint64_t)UINT32_MAX, (uint64_t)rm->availrmem +
	    MAX(0, uvmexp.swpages - uvmexp.swpginuse));
	rm->chunkpages = MIN(MAX(INT64_C(0), files),
	    rm->availrmem - rm->freemem);
	rm->dchunkpages = MIN(MAX(INT64_C(0), dirty), rm->chunkpages);
}

/* SGI CD Player requests the lowest nondegrading real-time priority.
 * Use the native scheduler, including its credential check. Only change
 * the calling worker and never overwrite an unrelated real-time policy. */
static int
irix_ndpri(struct lwp *l, uint32_t pid, uint32_t priority, bool query,
    register_t *rval)
{
	struct sched_param param;
	int policy, error;

	if (pid != 0 || (!query && priority != 39 && priority != 0))
		return EOPNOTSUPP;
	error = do_sched_getparam(0, l->l_lid, &policy, &param);
	if (error)
		return error;
	if (policy != SCHED_OTHER &&
	    (policy != SCHED_RR || param.sched_priority != 0))
		return EOPNOTSUPP;
	*rval = policy == SCHED_RR ? 39 : 0;
	if (query || priority == *rval)
		return 0;
	param.sched_priority = priority ? 0 : PRI_NONE;
	return do_sched_setparam(0, l->l_lid,
	    priority ? SCHED_RR : SCHED_OTHER, &param);
}

static int
irix_o32_sysmp(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_o32_sysmp_args * const uap = args;
	const int command = SCARG(uap, command), selector = SCARG(uap, arg1);
	union {
		struct irix_sysinfo si;
		struct irix_rminfo rm;
	} record = { 0 };
	size_t size;
	int cpuid = -1;

	switch (command) {
	case IRIX_MP_SCHED:
		if (selector != 1 && selector != 21) /* NDPRI, GETNDPRI */
			return EOPNOTSUPP;
		return irix_ndpri(l, SCARG(uap, arg2), SCARG(uap, arg3),
		    selector == 21, rval);
	case IRIX_MP_NPROCS:
		*rval = ncpu;
		return 0;
	case IRIX_MP_NAPROCS:
		*rval = ncpuonline;
		return 0;
	case IRIX_MP_PGSIZE:
		*rval = PAGE_SIZE;
		return 0;
	case IRIX_MP_SASZ:
	case IRIX_MP_SAGET:
	case IRIX_MP_SAGET1:
		break;
	default:
		return ENOSYS;
	}
	switch (selector) {
	case IRIX_MPSA_SINFO:
		size = sizeof(record.si);
		break;
	case IRIX_MPSA_RMINFO:
		size = sizeof(record.rm);
		break;
	default:
		return EINVAL;
	}
	if (command == IRIX_MP_SASZ) {
		*rval = size;
		return 0;
	}
	if (command == IRIX_MP_SAGET1) {
		cpuid = (int32_t)SCARG(uap, arg4);
		if (selector != IRIX_MPSA_SINFO || cpuid < 0 ||
		    cpuid >= ncpu || cpu_lookup(cpuid) == NULL)
			return EINVAL;
	}
	if ((int32_t)SCARG(uap, arg3) < 0)
		return EFAULT;
	if (selector == IRIX_MPSA_SINFO)
		irix_sysmp_cpu(&record.si, cpuid);
	else
		irix_sysmp_memory(&record.rm);
	*rval = 0;
	size = MIN(size, SCARG(uap, arg3));
	return size ? copyout(&record, irix_pointer(SCARG(uap, arg2)), size) : 0;
}

/* Stream TCP and pathname Unix sockets. Translate every foreign constant:
 * IRIX SOCK_STREAM is 2, native SOCK_STREAM is 1. */
#define IRIX_SOL_SOCKET		0xffff
#define IRIX_SO_SNDBUF		0x1001
#define IRIX_SO_RCVBUF		0x1002
#define IRIX_SO_ERROR		0x1007
#define IRIX_LOCAL_SPACE	(128 * 1024)

struct irix_socket_args {
	syscallarg(int32_t) domain;
	syscallarg(int32_t) type;
	syscallarg(int32_t) protocol;
};

static int
irix_socket(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_socket_args *uap = args;
	struct sys___socket30_args native = { 0 };

	if (SCARG(uap, domain) != 1 && SCARG(uap, domain) != 2)
		return EAFNOSUPPORT;
	if (SCARG(uap, type) != 2)
		return SCARG(uap, type) == 1 ? ESOCKTNOSUPPORT : EPROTONOSUPPORT;
	if (SCARG(uap, domain) == 1) {
		const int space = IRIX_LOCAL_SPACE;
		struct socket *so;
		file_t *fp;
		int error, fd;

		if (SCARG(uap, protocol) != 0)
			return EPROTONOSUPPORT;

		/*
		 * Both IRIX releases start local streams with 128 KiB in
		 * each direction. Set the defaults before publishing the
		 * descriptor. Leave the native reservation in place if a
		 * socket or process limit prevents increasing it.
		 */
		error = fsocreate(AF_LOCAL, &so, SOCK_STREAM, 0, &fd, &fp,
		    NULL);
		if (error)
			return error;
		(void)so_setsockopt(l, so, SOL_SOCKET, SO_SNDBUF, &space,
		    sizeof(space));
		(void)so_setsockopt(l, so, SOL_SOCKET, SO_RCVBUF, &space,
		    sizeof(space));
		fd_affix(l->l_proc, fp, fd);
		*rval = fd;
		return 0;
	}
	if (SCARG(uap, protocol) != 0 && SCARG(uap, protocol) != 6)
		return EPROTOTYPE;
	SCARG(&native, domain) = AF_INET;
	SCARG(&native, protocol) = IPPROTO_TCP;
	SCARG(&native, type) = SOCK_STREAM;
	return sys___socket30(l, &native, rval);
}

/* IRIX returns two 32-bit descriptors through a user pointer, including
 * n32. Let the native implementation unwind both allocations on copyout
 * failure; never expose a partially installed descriptor pair. */
struct irix_socketpair_args {
	syscallarg(int32_t) domain;
	syscallarg(int32_t) type;
	syscallarg(int32_t) protocol;
	syscallarg(uint32_t) pair;
};

static int
irix_socketpair(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_socketpair_args *uap = args;
	struct sys_socketpair_args native = { 0 };
	int error;

	if (SCARG(uap, domain) != 1)
		return EAFNOSUPPORT;
	if (SCARG(uap, type) != 2)
		return SCARG(uap, type) == 1 ? ESOCKTNOSUPPORT : EPROTONOSUPPORT;
	if (SCARG(uap, protocol) != 0)
		return EPROTONOSUPPORT;
	SCARG(&native, domain) = AF_LOCAL;
	SCARG(&native, type) = SOCK_STREAM;
	SCARG(&native, rsv) = irix_pointer(SCARG(uap, pair));
	error = sys_socketpair(l, &native, rval);
	if (error == 0)
		*rval = 0;
	return error;
}

struct irix_connect_args {
	syscallarg(int32_t) fd;
	syscallarg(uint32_t) addr;
	syscallarg(int32_t) len;
};

/* The foreign sockaddr starts with a 16-bit family, without sa_len.
 * Accept bounded pathname addresses; abstract sockets are not an IRIX ABI. */
static int
irix_sockaddr(uint32_t pointer, int32_t length, struct sockaddr_big *address)
{
	struct { uint16_t family; char path[108]; } foreign = { 0 };
	struct sockaddr_un *un = (void *)address;
	struct sockaddr_in *in = (void *)address;
	size_t pathlen;
	int error;

	if (length < 2 || (size_t)length > sizeof(foreign))
		return EINVAL;
	error = copyin(irix_pointer(pointer), &foreign, length);
	if (error != 0)
		return error;
	memset(address, 0, sizeof(*address));
	if (foreign.family == 2) {
		if (length != sizeof(*in))
			return EINVAL;
		memcpy(in, &foreign, sizeof(*in));
		in->sin_len = sizeof(*in);
		in->sin_family = AF_INET;
		return 0;
	}
	if (foreign.family != 1)
		return EAFNOSUPPORT;
	pathlen = strnlen(foreign.path, (size_t)length - 2);
	if (pathlen == 0)
		return ENOENT;
	/* NetBSD's pathname field is four bytes shorter. Never silently
	 * truncate an IRIX pathname into a different native endpoint. */
	if (pathlen >= sizeof(un->sun_path))
		return ENAMETOOLONG;
	un->sun_len = offsetof(struct sockaddr_un, sun_path) + pathlen + 1;
	un->sun_family = AF_LOCAL;
	memcpy(un->sun_path, foreign.path, pathlen);
	return 0;
}

static int
irix_connect(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_connect_args *uap = args;
	struct sockaddr_big native;
	struct socket *so;
	int error;

	error = irix_sockaddr(SCARG(uap, addr), SCARG(uap, len), &native);
	if (error == 0) {
		error = fd_getsock(SCARG(uap, fd), &so);
		if (error == 0) {
			if (so->so_proto->pr_domain->dom_family != native.sb_family)
				error = EAFNOSUPPORT;
			fd_putfile(SCARG(uap, fd));
		}
	}
	if (error == 0)
		error = do_sys_connect(l, SCARG(uap, fd), (void *)&native);
	if (error == 0)
		*rval = 0;
	return error;
}

static int
irix_bind(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_connect_args *uap = args;
	struct sockaddr_big native;
	int error;

	error = irix_sockaddr(SCARG(uap, addr), SCARG(uap, len), &native);
	if (error == 0)
		error = do_sys_bind(l, SCARG(uap, fd), (void *)&native);
	if (error == 0)
		*rval = 0;
	return error;
}

struct irix_listen_args {
	syscallarg(int32_t) fd;
	syscallarg(int32_t) backlog;
};

static int
irix_listen(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_listen_args *uap = args;
	struct sys_listen_args native = { 0 };
	int error;

	SCARG(&native, s) = SCARG(uap, fd);
	SCARG(&native, backlog) = SCARG(uap, backlog);
	error = sys_listen(l, &native, rval);
	if (error == 0)
		*rval = 0;
	return error;
}

/* Copy the foreign family/path bytes and report full length even when the
 * caller's output is truncated. IRIX reports an unnamed endpoint as zero
 * bytes to getsockname, but a 16-byte empty sockaddr to accept. */
static int
irix_unix_name(const struct sockaddr_big *address, uint32_t pointer,
    uint32_t lenptr, int32_t capacity, bool accept)
{
	const struct sockaddr_un *un = (const void *)address;
	struct { uint16_t family; char path[108]; } foreign = { 1, { 0 } };
	int32_t length;
	int error;

	if (capacity < 0)
		return EFAULT;
	if (un->sun_len < offsetof(struct sockaddr_un, sun_path) ||
	    un->sun_len > sizeof(*un))
		return EINVAL;
	length = un->sun_len - offsetof(struct sockaddr_un, sun_path);
	if (length != 0) {
		memcpy(foreign.path, un->sun_path, length);
		length += 2;
	} else {
		length = accept ? 16 : 0;
	}
	error = copyout(&foreign, irix_pointer(pointer), MIN(capacity, length));
	if (error == 0)
		error = copyout(&length, irix_pointer(lenptr), sizeof(length));
	return error;
}

/* IPv4 output uses a 16-bit foreign family, not the native length/family
 * bytes. Never copy native padding or use the caller's capacity as a native
 * address allocation size. */
struct irix_socketname_args {
	syscallarg(int32_t) fd;
	syscallarg(uint32_t) addr;
	syscallarg(uint32_t) len;
};

static int
irix_socketname(const void *args, register_t *rval, bool peer)
{
	const struct irix_socketname_args *uap = args;
	struct sockaddr_big address = { 0 };
	const struct sockaddr_in *native = (const void *)&address;
	struct {
		uint16_t family, port;
		uint32_t address;
		uint8_t zero[8];
	} foreign = { 0 };
	int32_t length;
	int error;

	CTASSERT(sizeof(foreign) == 16);
	/* An inherited native descriptor need not be an IPv4 socket. Reserve
	 * enough space for the native callback before checking its family. */
	address.sb_len = UCHAR_MAX;
	if (peer) {
		struct socket *so;

		/* IRIX checks the fd, then reads the length, then checks the
		 * connection. Keep one native fd reference across these steps;
		 * do not hold the socket lock while faulting user memory. */
		error = fd_getsock(SCARG(uap, fd), &so);
		if (error != 0)
			return error;
		error = copyin(irix_pointer(SCARG(uap, len)), &length,
		    sizeof(length));
		if (error == 0) {
			solock(so);
			if (so->so_state & SS_ISCONNECTED)
				error = (*so->so_proto->pr_usrreqs->pr_peeraddr)(
				    so, (struct sockaddr *)&address);
			else if (so->so_state & SS_ISDISCONNECTED)
				/* Includes TCP teardown after connection refusal. */
				error = EINVAL;
			else
				error = ENOTCONN;
			sounlock(so);
		}
		fd_putfile(SCARG(uap, fd));
	} else {
		error = do_sys_getsockname(SCARG(uap, fd),
		    (struct sockaddr *)&address);
	}
	if (error != 0)
		return error;
	if (address.sb_family == AF_LOCAL) {
		if (!peer) {
			error = copyin(irix_pointer(SCARG(uap, len)), &length,
			    sizeof(length));
			if (error != 0)
				return error;
		}
		error = irix_unix_name(&address, SCARG(uap, addr),
		    SCARG(uap, len), length, false);
		if (error == 0)
			*rval = 0;
		return error;
	}
	if (address.sb_family != AF_INET)
		return EAFNOSUPPORT;
	if (address.sb_len != sizeof(*native))
		return EINVAL;
	if (!peer) {
		error = copyin(irix_pointer(SCARG(uap, len)), &length,
		    sizeof(length));
		if (error != 0)
			return error;
	}
	/* IRIX reports EFAULT for a negative output capacity. Reject it
	 * before it can become a native unsigned copy size. */
	if (length < 0)
		return EFAULT;
	if ((size_t)length > sizeof(foreign))
		length = sizeof(foreign);
	foreign.family = 2;
	foreign.port = native->sin_port;
	foreign.address = native->sin_addr.s_addr;
	error = copyout(&foreign, irix_pointer(SCARG(uap, addr)), length);
	if (error == 0) {
		/* Report the full address size even for a truncated/empty copy.
		 * IRIX writes the address before attempting this length output. */
		length = sizeof(foreign);
		error = copyout(&length, irix_pointer(SCARG(uap, len)), sizeof(length));
	}
	if (error == 0)
		*rval = 0;
	return error;
}

static int
irix_getsockname(struct lwp *l, const void *args, register_t *rval)
{

	return irix_socketname(args, rval, false);
}

static int
irix_getpeername(struct lwp *l, const void *args, register_t *rval)
{

	return irix_socketname(args, rval, true);
}

static int
irix_accept(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_socketname_args *uap = args;
	struct sockaddr_big address = { .sb_len = UCHAR_MAX };
	struct socket *so;
	int32_t length = 0;
	int error;

	error = fd_getsock(SCARG(uap, fd), &so);
	if (error != 0)
		return error;
	if (so->so_proto->pr_domain->dom_family != AF_LOCAL)
		error = EAFNOSUPPORT;
	fd_putfile(SCARG(uap, fd));
	if (error != 0)
		return error;
	if (SCARG(uap, addr) != 0) {
		error = copyin(irix_pointer(SCARG(uap, len)), &length,
		    sizeof(length));
		if (error != 0)
			return error;
		if (length < 0)
			return EFAULT;
	}
	error = do_sys_accept(l, SCARG(uap, fd), (void *)&address, rval,
	    NULL, 0, 0);
	if (error != 0 || SCARG(uap, addr) == 0)
		return error;
	error = address.sb_family == AF_LOCAL ?
	    irix_unix_name(&address, SCARG(uap, addr), SCARG(uap, len),
	    length, true) : EAFNOSUPPORT;
	if (error != 0 && fd_getfile((int)*rval) != NULL)
		(void)fd_close((int)*rval);
	return error;
}

/* SO_ERROR returns an errno as data, in the same numbering as a syscall. */
static int
irix_error_number(int error)
{
	if (error == 0)
		return 0;
	if ((unsigned)error < __arraycount(irix_o32_errno) &&
	    irix_o32_errno[error] != 0)
		return irix_o32_errno[error];
	return IRIX_EIO;
}

/* Connected socket I/O. IRIX MSG_PEEK is bit 1. */
struct irix_socket_io_args {
	syscallarg(int32_t) fd;
	syscallarg(uint32_t) buffer;
	syscallarg(int32_t) length;
	syscallarg(int32_t) flags;
};

static int
irix_send(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_socket_io_args *uap = args;
	struct sys_sendto_args native = { 0 };

	if (SCARG(uap, length) < 0)
		return EINVAL;
	if (SCARG(uap, flags) != 0)
		return EOPNOTSUPP;
	SCARG(&native, s) = SCARG(uap, fd);
	SCARG(&native, buf) = irix_pointer(SCARG(uap, buffer));
	SCARG(&native, len) = SCARG(uap, length);
	return sys_sendto(l, &native, rval);
}

static int
irix_recv(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_socket_io_args *uap = args;
	struct sys_recvfrom_args native = { 0 };

	if (SCARG(uap, length) < 0)
		return EINVAL;
	if (SCARG(uap, flags) & ~2)
		return EOPNOTSUPP;
	SCARG(&native, s) = SCARG(uap, fd);
	SCARG(&native, buf) = irix_pointer(SCARG(uap, buffer));
	SCARG(&native, len) = SCARG(uap, length);
	SCARG(&native, flags) = SCARG(uap, flags) ? MSG_PEEK : 0;
	return sys_recvfrom(l, &native, rval);
}

struct irix_getsockopt_args {
	syscallarg(int32_t) fd;
	syscallarg(int32_t) level;
	syscallarg(int32_t) name;
	syscallarg(uint32_t) value;
	syscallarg(uint32_t) len;
};

static int
irix_getsockopt(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_getsockopt_args *uap = args;
	struct sockopt opt;
	struct socket *so;
	int32_t length = 0, result;
	int error, name, value;

	if (SCARG(uap, level) != IRIX_SOL_SOCKET)
		return ENOPROTOOPT;
	switch (SCARG(uap, name)) {
	case IRIX_SO_ERROR:
		name = SO_ERROR;
		break;
	case IRIX_SO_SNDBUF:
		name = SO_SNDBUF;
		break;
	case IRIX_SO_RCVBUF:
		name = SO_RCVBUF;
		break;
	default:
		return ENOPROTOOPT;
	}
	if (SCARG(uap, value) != 0) {
		error = copyin(irix_pointer(SCARG(uap, len)), &length,
		    sizeof(length));
		if (error != 0)
			return error;
		if (length < 0)
			return EINVAL;
	}
	error = fd_getsock(SCARG(uap, fd), &so);
	if (error != 0)
		return error;
	sockopt_init(&opt, SOL_SOCKET, name, sizeof(value));
	error = sogetopt(so, &opt);
	if (error == 0)
		error = sockopt_getint(&opt, &value);
	sockopt_destroy(&opt);
	fd_putfile(SCARG(uap, fd));
	*rval = 0;
	if (error != 0 || SCARG(uap, value) == 0)
		return error;
	result = name == SO_ERROR ? irix_error_number(value) : value;
	length = MIN((size_t)length, sizeof(result));
	error = copyout(&result, irix_pointer(SCARG(uap, value)), length);
	if (error == 0)
		error = copyout(&length, irix_pointer(SCARG(uap, len)), sizeof(length));
	return error;
}

struct irix_setsockopt_args {
	syscallarg(int32_t) fd;
	syscallarg(int32_t) level;
	syscallarg(int32_t) name;
	syscallarg(uint32_t) value;
	syscallarg(int32_t) len;
};

static int
irix_setsockopt(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_setsockopt_args *uap = args;
	struct sys_setsockopt_args native = { 0 };
	int error;

	if (SCARG(uap, len) != sizeof(int32_t))
		return EINVAL;
	if (SCARG(uap, level) == 6 && SCARG(uap, name) == 1) {
		SCARG(&native, level) = IPPROTO_TCP;
		SCARG(&native, name) = TCP_NODELAY;
	} else if (SCARG(uap, level) == IRIX_SOL_SOCKET) {
		SCARG(&native, level) = SOL_SOCKET;
		switch (SCARG(uap, name)) {
		case 8:
			SCARG(&native, name) = SO_KEEPALIVE;
			break;
		case IRIX_SO_SNDBUF:
			SCARG(&native, name) = SO_SNDBUF;
			break;
		case IRIX_SO_RCVBUF:
			SCARG(&native, name) = SO_RCVBUF;
			break;
		default:
			return EINVAL;
		}
	} else {
		return EINVAL;
	}
	/* These options contain one big-endian signed 32-bit int.
	 * The native routine copies it once, while holding the fd reference. */
	SCARG(&native, s) = SCARG(uap, fd);
	SCARG(&native, val) = irix_pointer(SCARG(uap, value));
	SCARG(&native, valsize) = sizeof(int32_t);
	error = sys_setsockopt(l, &native, rval);
	if (error == 0)
		*rval = 0;
	return error;
}

struct irix_nanosleep_args {
	syscallarg(uint32_t) request;
	syscallarg(uint32_t) remaining;
};

static int
irix_nanosleep(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_nanosleep_args *uap = args;
	int32_t wire[2];
	struct timespec duration, deadline, now, left;
	int64_t ticks;
	int error;

	/* Both ABIs use two signed 32-bit words. IRIX validates nanoseconds,
	 * treats negative seconds as an already elapsed interval, and caps
	 * positive requests at INT32_MAX units of its 100 Hz clock. */
	error = copyin(irix_pointer(SCARG(uap, request)), wire, sizeof(wire));
	if (error != 0)
		return error;
	if (wire[1] < 0 || wire[1] >= 1000000000)
		return EINVAL;
	*rval = 0;
	if (wire[0] < 0)
		return 0;
	ticks = MIN((int64_t)wire[0] * 100 +
	    (wire[1] + 9999999) / 10000000, INT32_MAX);
	if (ticks == 0)
		return 0;
	duration.tv_sec = ticks / 100;
	duration.tv_nsec = (ticks % 100) * 10000000;
	getnanouptime(&now);
	timespecadd(&now, &duration, &deadline);
	for (;;) {
		timespecsub(&deadline, &now, &left);
		if (left.tv_sec < 0 || !timespecisset(&left))
			return 0;
		/* Unlike native nanosleep, the foreign call honors SA_RESTART.
		 * Preserve kpause's EINTR/ERESTART distinction for the dispatcher. */
		error = kpause("irixnap", true, MAX(1, tstohz(&left)), NULL);
		getnanouptime(&now);
		if (error == EINTR || error == ERESTART)
			break;
		if (error != 0 && error != EWOULDBLOCK)
			return error;
	}
	if (SCARG(uap, remaining) != 0) {
		timespecsub(&deadline, &now, &left);
		int64_t remaining = left.tv_sec < 0 ? 0 :
		    (int64_t)left.tv_sec * 100 +
		    (left.tv_nsec + 9999999) / 10000000;
		remaining = MIN(remaining, ticks);
		wire[0] = remaining / 100;
		wire[1] = (remaining % 100) * 10000000;
		/* Successful completion leaves rmtp untouched. Interrupted copyout
		 * may write a mapped prefix, and its fault takes precedence over
		 * interruption/restart. Keep the copied request independent of rmtp. */
		for (size_t i = 0; i < sizeof(wire); i++) {
			uint32_t address = SCARG(uap, remaining);
			if (address >= 0x80000000U || i >= 0x80000000U - address)
				return EFAULT;
			int fault = copyout((const uint8_t *)wire + i,
			    irix_pointer(address + i), 1);
			if (fault != 0)
				return fault;
		}
	}
	return error;
}

struct irix_sginap_args {
	syscallarg(int32_t) ticks;
};

static int
irix_sginap(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_sginap_args *uap = args;
	const int32_t ticks = SCARG(uap, ticks);
	struct timespec request, remaining = { 0 };
	int error;

	if (ticks < 0)
		return EINVAL;
	*rval = 0;
	if (ticks == 0)
		return sys_sched_yield(l, NULL, rval);
	/* IRIX CLK_TCK is 100, independently of the native kernel's hz.
	 * Divide before multiplying so every positive int32_t is safe. */
	request.tv_sec = ticks / 100;
	request.tv_nsec = (ticks % 100) * 10000000;
	error = nanosleep1(l, CLOCK_MONOTONIC, 0, &request, &remaining);
	if (error == EINTR) {
		int64_t left = (int64_t)remaining.tv_sec * 100 +
		    (remaining.tv_nsec + 9999999) / 10000000;
		*rval = MIN(left, ticks);
		return 0;
	}
	return error;
}

/* IRIX directory records contain no native d_type/d_namlen fields. n32
 * selects the 64-bit record even through getdents/ngetdents. Directory
 * cookies remain filesystem values; commit only entries returned to userland. */
struct irix_getdents_args {
	syscallarg(int32_t) fd;
	syscallarg(uint32_t) buf;
	syscallarg(uint32_t) count;
	syscallarg(uint32_t) eof;
};

static int
irix_readdir(struct lwp *l, const void *args, register_t *rval,
    bool wide, bool report_eof)
{
	const struct irix_getdents_args *uap = args;
	struct file *fp;
	struct vnode *vp;
	struct vm_map *map = &l->l_proc->p_vmspace->vm_map;
	const uint32_t count = SCARG(uap, count);
	const vaddr_t addr = SCARG(uap, buf);
	off_t off, next, *cookies = NULL;
	char *buf;
	unsigned char record[280];
	size_t used = 0, pos, length, nameoff, reclen, fields;
	int error, eof = 0, ncookies;
	bool mapped, writable;

	if ((error = fd_getvnode(SCARG(uap, fd), &fp)) != 0)
		return error;
	if ((fp->f_flag & FREAD) == 0) {
		error = EBADF;
		goto put;
	}
	vp = fp->f_vnode;
	if (vp->v_type != VDIR) {
		error = ENOTDIR;
		goto put;
	}
	if ((int32_t)count <= 0) {
		error = EINVAL;
		goto put;
	}
	if (addr >= 0x80000000U || count > 0x80000000U - addr) {
		error = EFAULT;
		goto put;
	}
	/* IRIX checks the requested output span, including unused capacity.
	 * A later concurrent unmap is still handled by copyout. */
	vm_map_lock_read(map);
	mapped = uvm_map_checkprot(map, addr, addr + count, VM_PROT_NONE);
	writable = uvm_map_checkprot(map, addr, addr + count, VM_PROT_WRITE);
	vm_map_unlock_read(map);
	if (!mapped || !writable) {
		error = mapped ? EACCES : EFAULT;
		goto put;
	}
	wide |= l->l_proc->p_md.md_abi == _MIPS_BSD_API_N32;
	nameoff = wide ? 18 : 10;
	buf = kmem_alloc(MAXBSIZE, KM_SLEEP);
	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	mutex_enter(&fp->f_lock);
	off = fp->f_offset;
	mutex_exit(&fp->f_lock);
	for (;;) {
		struct iovec iov = { .iov_base = buf, .iov_len = MAXBSIZE };
		struct uio uio = { .uio_iov = &iov, .uio_iovcnt = 1,
		    .uio_offset = off, .uio_resid = MAXBSIZE, .uio_rw = UIO_READ };
		UIO_SETUP_SYSSPACE(&uio);
		ncookies = 0;
		error = VOP_READDIR(vp, &uio, fp->f_cred, &eof,
		    &cookies, &ncookies);
		if (error != 0)
			goto unlock;
		length = MAXBSIZE - uio.uio_resid;
		if (length == 0) {
			eof = 1;
			break;
		}
		int index = 0;
		for (pos = 0; pos < length; index++) {
			const struct dirent *de = (const void *)(buf + pos);
			if (length - pos < offsetof(struct dirent, d_name) ||
			    de->d_reclen == 0 || de->d_reclen > length - pos ||
			    de->d_namlen > NAME_MAX ||
			    offsetof(struct dirent, d_name) + de->d_namlen + 1 >
			    de->d_reclen || (cookies && index >= ncookies)) {
				error = EIO;
				goto unlock;
			}
			next = cookies ? cookies[index] : off + de->d_reclen;
			if (de->d_fileno == 0) {
				off = next;
				pos += de->d_reclen;
				continue;
			}
			fields = nameoff + de->d_namlen + 1;
			reclen = roundup(fields, wide ? 8 : 4);
			if (reclen > count - used) {
				eof = 0;
				goto commit;
			}
			if (!wide && (de->d_fileno > UINT32_MAX ||
			    next < 0 || (uint64_t)next > UINT32_MAX)) {
				error = EOVERFLOW;
				goto unlock;
			}
			memset(record, 0, sizeof(record));
			if (wide) {
				be64enc(record, de->d_fileno);
				be64enc(record + 8, next);
			} else {
				be32enc(record, de->d_fileno);
				be32enc(record + 4, next);
			}
			be16enc(record + nameoff - 2, reclen);
			memcpy(record + nameoff, de->d_name, de->d_namlen);
			/* Padding is unspecified. Leave it untouched, as observed
			 * for aligned buffers on IRIX; never expose kernel bytes. */
			error = copyout(record, irix_pointer(addr + used), fields);
			if (error != 0)
				goto unlock;
			used += reclen;
			off = next;
			pos += de->d_reclen;
		}
		if (cookies) {
			free(cookies, M_TEMP);
			cookies = NULL;
		}
		if (eof)
			break;
	}
commit:
	mutex_enter(&fp->f_lock);
	fp->f_offset = off;
	mutex_exit(&fp->f_lock);
	*rval = used;
	/* ngetdents requires this pointer, even at EOF. As on IRIX, an EOF
	 * copyout fault does not roll back the directory cursor or records. */
	if (report_eof)
		error = copyout(&eof, irix_pointer(SCARG(uap, eof)), sizeof(eof));
unlock:
	VOP_UNLOCK(vp);
	if (cookies)
		free(cookies, M_TEMP);
	kmem_free(buf, MAXBSIZE);
put:
	fd_putfile(SCARG(uap, fd));
	return error;
}

static int
irix_getdents(struct lwp *l, const void *args, register_t *rval)
{
	return irix_readdir(l, args, rval, false, false);
}

static int
irix_getdents64(struct lwp *l, const void *args, register_t *rval)
{
	return irix_readdir(l, args, rval, true, false);
}

static int
irix_ngetdents(struct lwp *l, const void *args, register_t *rval)
{
	return irix_readdir(l, args, rval, false, true);
}

static int
irix_ngetdents64(struct lwp *l, const void *args, register_t *rval)
{
	return irix_readdir(l, args, rval, true, true);
}

struct irix_poll_args {
	syscallarg(uint32_t) fds;
	syscallarg(uint32_t) nfds;
	syscallarg(int32_t) timeout;
};

static int
irix_poll(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_poll_args *uap = args;
	struct sys_poll_args native = { 0 };

	/* Both foreign ABIs use the native fixed-width pollfd layout and
	 * event assignments. Native poll owns descriptor and readiness checks. */
	CTASSERT(sizeof(struct pollfd) == 8);
	CTASSERT(offsetof(struct pollfd, events) == 4);
	CTASSERT(offsetof(struct pollfd, revents) == 6);
	CTASSERT(POLLIN == 1 && POLLPRI == 2 && POLLOUT == 4);
	CTASSERT(POLLERR == 8 && POLLHUP == 16 && POLLNVAL == 32);
	CTASSERT(POLLRDNORM == 64 && POLLRDBAND == 128 && POLLWRBAND == 256);
	SCARG(&native, fds) = irix_pointer(SCARG(uap, fds));
	SCARG(&native, nfds) = SCARG(uap, nfds);
	SCARG(&native, timeout) = SCARG(uap, timeout) < 0 ? INFTIM :
	    SCARG(uap, timeout);
	return sys_poll(l, &native, rval);
}

/* Hostname output uses a private snapshot outside the sysctl tree lock. */
struct irix_gethostname_args {
	syscallarg(uint32_t) name;
	syscallarg(uint32_t) len;
};

static int
irix_gethostname(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_gethostname_args *uap = args;
	char name[MAXHOSTNAMELEN];
	const char zero = 0;
	int mib[2] = { CTL_KERN, KERN_HOSTNAME };
	size_t length = sizeof(name);
	int error;

	error = old_sysctl(mib, __arraycount(mib), name, &length, NULL, 0, NULL);
	if (error != 0)
		return error;
	length = MIN(length, SCARG(uap, len));
	if (length != 0) {
		error = copyout(name, irix_pointer(SCARG(uap, name)), length);
		if (error != 0)
			return error;
	}
	/* IRIX forcibly terminates even a truncated result. Its zero-capacity
	 * case writes one byte before the supplied address; retain that measured
	 * ABI behavior through checked copyout, with unsigned 32-bit arithmetic. */
	error = copyout(&zero, irix_pointer(SCARG(uap, name) +
	    (uint32_t)length - 1), 1);
	if (error != 0)
		return error;
	*rval = 0;
	return 0;
}

/* Translate file-status flags without exposing native-only assignments. */
static int
irix_fileflags(int value, bool socket)
{
	/* IRIX reports 0x200 for sockets even after F_SETFL. It is a
	 * descriptive legacy bit here, not a request to truncate a file. */
	int converted = (value & O_ACCMODE) | (socket ? 0x200 : 0);
	if (value & O_APPEND)
		converted |= 0x8;
	if (value & O_NONBLOCK)
		converted |= 0x80;
	if (value & O_SYNC)
		converted |= 0x10;
	if (value & O_DSYNC)
		converted |= 0x20;
	if (value & O_RSYNC)
		converted |= 0x40;
	if (value & O_ASYNC)
		converted |= 0x1000;
	if (value & O_DIRECT)
		converted |= 0x8000;
	return converted;
}

/* Explicit measured selectors only; foreign ioctl bitfields are not native. */
struct irix_ioctl_args {
	syscallarg(int32_t) fd;
	syscallarg(uint32_t) command;
	syscallarg(uint32_t) data;
};

/* getpty's I_STR/UNLKPT and ptsname's master-check requests. NetBSD PTYs have no slave-lock state;
 * native unlockpt is a no-op. Here we also validate the descriptor. This
 * operation neither grants ownership nor changes permissions. */
static int
irix_pty_unlock(const struct irix_ioctl_args *uap, register_t *rval)
{
	extern const struct cdevsw ptc_cdevsw;
	struct {
		int32_t command, timeout, length;
		uint32_t data;
	} request;
	file_t *fp;
	int error;

	CTASSERT(sizeof(request) == 16);
	fp = fd_getfile(SCARG(uap, fd));
	if (fp == NULL)
		return EBADF;
	if (fp->f_type != DTYPE_VNODE || fp->f_vnode->v_type != VCHR ||
	    cdevsw_lookup(fp->f_vnode->v_rdev) != &ptc_cdevsw) {
		error = ENOTTY;
		goto out;
	}
	error = copyin(irix_pointer(SCARG(uap, data)), &request, sizeof(request));
	if (error != 0)
		goto out;
	if ((request.command != 0x5002 && request.command != 0x5064) ||
	    request.timeout != 0 ||
	    request.length != 0 || request.data != 0) {
		error = ENOSYS;
		goto out;
	}
	*rval = 0;
out:
	fd_putfile(SCARG(uap, fd));
	return error;
}

/* IRIX 6.5.22m uses four unsigned 16-bit fields for both ABIs. Limit
 * this adapter to native PTY masters/slaves; the tty layer owns dimensions,
 * locking and foreground-process-group SIGWINCH delivery. */
static int
irix_pty_winsize(struct lwp *l, const struct irix_ioctl_args *uap,
    register_t *rval)
{
	extern const struct cdevsw ptc_cdevsw, pts_cdevsw;
	const bool set = SCARG(uap, command) == 0x80087467U;
	const uint32_t address = SCARG(uap, data);
	struct winsize size = { 0 };
	struct vm_map *map = &l->l_proc->p_vmspace->vm_map;
	const struct cdevsw *device;
	file_t *fp;
	int error;
	bool writable;

	CTASSERT(sizeof(size) == 8);
	CTASSERT(offsetof(struct winsize, ws_ypixel) == 6);
	fp = fd_getfile(SCARG(uap, fd));
	if (fp == NULL)
		return EBADF;
	if ((fp->f_flag & (FREAD | FWRITE)) == 0) {
		error = EBADF;
		goto out;
	}
	if (fp->f_type != DTYPE_VNODE || fp->f_vnode->v_type != VCHR) {
		error = fp->f_type == DTYPE_VNODE &&
		    (fp->f_vnode->v_type == VREG || fp->f_vnode->v_type == VDIR) ?
		    ENOTTY : EINVAL;
		goto out;
	}
	device = cdevsw_lookup(fp->f_vnode->v_rdev);
	if (device != &ptc_cdevsw && device != &pts_cdevsw) {
		error = EINVAL;
		goto out;
	}
	if (address >= 0x80000000U || sizeof(size) > 0x80000000U - address) {
		error = EFAULT;
		goto out;
	}
	if (set) {
		error = copyin(irix_pointer(address), &size, sizeof(size));
		if (error != 0)
			goto out;
	} else {
		/* The reference leaves the accessible prefix unchanged when the
		 * eight-byte output crosses an inaccessible page. Preflight the
		 * span; copyout still checks faults after a concurrent VM change. */
		vm_map_lock_read(map);
		writable = uvm_map_checkprot(map, address, address + sizeof(size),
		    VM_PROT_WRITE);
		vm_map_unlock_read(map);
		if (!writable) {
			error = EFAULT;
			goto out;
		}
	}
	error = (*fp->f_ops->fo_ioctl)(fp, set ? TIOCSWINSZ : TIOCGWINSZ, &size);
	if (error == EPASSTHROUGH)
		error = ENOTTY;
	if (error == 0 && !set)
		error = copyout(&size, irix_pointer(address), sizeof(size));
out:
	fd_putfile(SCARG(uap, fd));
	if (error == 0)
		*rval = 0;
	return error;
}

static int
irix_ioctl(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_ioctl_args *uap = args;
	file_t *fp;
	struct socket *so;
	int error, available = 0;
	int32_t foreign_count;

	CTASSERT(sizeof(available) == sizeof(foreign_count));
	switch (SCARG(uap, command)) {
	case XIRI_DMS_FOR_PEER:
	case IRIX_DMS_FIFO_CREATE:
	case IRIX_DMS_FIFO_ATTACH:
	case IRIX_DMS_FIFO_ENQ:
	case IRIX_DMS_FIFO_DEQ:
	case IRIX_DMS_FIFO_GETUSER:
	case IRIX_DMS_FIFO_NFILLED:
	case IRIX_DMS_FIFO_SETUSER:
	case IRIX_DMS_ADD_POLL:
	case IRIX_DMS_DEL_POLL:
	case IRIX_DMS_CHECK_ABI:
	case IRIX_DMS_VERSION:
	case IRIX_DMS_POOL_CREATE:
	case IRIX_DMS_POOL_MAP:
	case IRIX_DMS_POOL_ATTACH:
	case IRIX_DMS_BLOCK_ALLOC:
	case IRIX_DMS_BLOCK_ATTACH:
	case IRIX_DMS_BLOCK_MAP:
	case IRIX_DMS_BLOCK_RELEASE:
		return irix_dms_ioctl(SCARG(uap, fd), SCARG(uap, command),
		    SCARG(uap, data), rval);
	case IRIX_EVO_INIT:
	case XIRI_EVO_WATCH:
	case XIRI_EVO_READY:
	case XIRI_EVO_FORMAT:
		return irix_evo_ioctl(SCARG(uap, fd), SCARG(uap, command),
		    irix_pointer(SCARG(uap, data)), rval);
	case IRIX_VINO_SETUP:
	case IRIX_VINO_DESTROY:
	case IRIX_VID_GETBOARDINFO:
	case IRIX_VINO_GETCONTROL:
	case IRIX_VINO_SETCONTROL:
	case XIRI_VINO_WATCH_CAPTURE:
	case IRIX_VINO_SETEVENTMASK:
	case IRIX_VINO_GETEVENTS:
	case IRIX_VINO_GETSTATUS:
		return irix_vino_ioctl(SCARG(uap, fd), SCARG(uap, command),
		    irix_pointer(SCARG(uap, data)), rval);
	case IRIX_UIOCABLOCKQ:
	case IRIX_UIOCAUNBLOCKQ:
	case IRIX_UIOCIDADDR:
	case IRIX_UIOCGETCOUNT:
		return irix_usema_ioctl(SCARG(uap, fd), SCARG(uap, command),
		    irix_pointer(SCARG(uap, data)), rval);
	}
	if (SCARG(uap, command) == IRIX_DS_ENTER)
		return irix_cdrom_enter(SCARG(uap, fd), irix_pointer(SCARG(uap, data)));
	if (SCARG(uap, command) == 101 || SCARG(uap, command) == 110 ||
	    SCARG(uap, command) == 112 || SCARG(uap, command) == 113 ||
	    SCARG(uap, command) == 116 || SCARG(uap, command) == 118)
		return irix_hdsp_event_ioctl(SCARG(uap, fd), SCARG(uap, command),
		    irix_pointer(SCARG(uap, data)), rval);
	if (SCARG(uap, command) == 3 || SCARG(uap, command) == 8 ||
	    SCARG(uap, command) == 10 || SCARG(uap, command) == 11 ||
	    SCARG(uap, command) == 19 || SCARG(uap, command) == 29)
		return irix_hdsp_pcm_ioctl(SCARG(uap, fd), SCARG(uap, command),
		    irix_pointer(SCARG(uap, data)), rval);
	if (SCARG(uap, command) == 2 || SCARG(uap, command) == 5 ||
	    (SCARG(uap, command) >= 24 && SCARG(uap, command) <= 28))
		return irix_hdsp_ioctl(SCARG(uap, fd), SCARG(uap, command),
		    irix_pointer(SCARG(uap, data)), rval);
	if (SCARG(uap, command) == 0x5308) /* IRIX_I_STR */
		return irix_pty_unlock(uap, rval);
	if (SCARG(uap, command) == 0x40087468U ||
	    SCARG(uap, command) == 0x80087467U)
		return irix_pty_winsize(l, uap, rval);
	/* Keep all translations explicit. Never
	 * interpret foreign direction/length bits as a native ioctl command. */
	if (SCARG(uap, command) != 0x4004730aU && /* IRIX_SIOCNREAD */
	    SCARG(uap, command) != 0x4004667fU)   /* IRIX_FIONREAD */
		return irix_tty_ioctl(l, SCARG(uap, fd), SCARG(uap, command),
		    SCARG(uap, data), rval);
	fp = fd_getfile(SCARG(uap, fd));
	if (fp == NULL)
		return EBADF;
	if ((fp->f_flag & (FREAD | FWRITE)) == 0) {
		error = EBADF;
		goto out;
	}
	if (fp->f_type != DTYPE_SOCKET) {
		/* Native FIONREAD accepts regular files; IRIX SIOCNREAD does not.
		 * Do not send socket commands to arbitrary native devices. */
		error = fp->f_type == DTYPE_VNODE &&
		    (fp->f_vnode->v_type == VREG || fp->f_vnode->v_type == VDIR) ?
		    ENOTTY : EINVAL;
		goto out;
	}
	so = fp->f_socket;
	if (so->so_type != SOCK_STREAM ||
	    (so->so_proto->pr_domain->dom_family != AF_LOCAL &&
	    (so->so_proto->pr_domain->dom_family != AF_INET ||
	    so->so_proto->pr_protocol != IPPROTO_TCP))) {
		error = EAFNOSUPPORT;
		goto out;
	}
	/* Hold the socket lock across the byte-count and EOF snapshot. Native
	 * soo_ioctl(FIONREAD) does not acquire it or touch the user pointer. */
	solock(so);
	error = (*fp->f_ops->fo_ioctl)(fp, FIONREAD, &available);
	if (error == 0 && available == 0 &&
	    (so->so_state & SS_CANTRCVMORE) != 0)
		error = ECONNRESET;
	sounlock(so);
	if (error == EPASSTHROUGH)
		error = ENOTTY;
	if (error == 0) {
		foreign_count = available;
		error = copyout(&foreign_count, irix_pointer(SCARG(uap, data)),
		    sizeof(foreign_count));
	}
out:
	fd_putfile(SCARG(uap, fd));
	if (error == 0)
		*rval = 0;
	return error;
}

/* IRIX 6.5.22 has a 36-byte o32 flock and a 48-byte n32 flock.
 * Keep explicit halves: the kernel may itself use either supported ABI. */
struct irix_flock32 {
	int16_t type, whence;
	int32_t start, len, sysid, pid, pad[4];
};
struct irix_flock64 {
	int16_t type, whence;
	uint32_t align, start_hi, start_lo, len_hi, len_lo;
	int32_t sysid, pid, pad[4];
};

static int
irix_fcntl_flock(struct lwp *l, int fd, int command, uint32_t arg,
    register_t *rval)
{
	union {
		struct irix_flock32 small;
		struct irix_flock64 wide;
	} foreign;
	struct flock fl = { 0 };
	struct stat st;
	proc_t *p = l->l_proc;
	file_t *fp;
	off_t base = 0;
	const bool wide = p->p_md.md_abi == _MIPS_BSD_API_N32;
	const bool resize = command == 10 || command == 11;
	const bool query = command == 14;
	const size_t bytes = wide ? sizeof(foreign.wide) : sizeof(foreign.small);
	int error, operation, flags = F_POSIX;

	CTASSERT(sizeof(struct irix_flock32) == 36);
	CTASSERT(sizeof(struct irix_flock64) == 48);
	CTASSERT(offsetof(struct irix_flock64, start_hi) == 8);
	CTASSERT(offsetof(struct irix_flock64, pid) == 28);
	if ((fp = fd_getfile(fd)) == NULL)
		return EBADF;
	if (resize && !(fp->f_flag & FWRITE)) {
		error = EBADF;
		goto out;
	}
	if (resize && (fp->f_type != DTYPE_VNODE ||
	    fp->f_vnode->v_type != VREG || fp->f_ops->fo_truncate == NULL)) {
		error = EINVAL;
		goto out;
	}
	if (!resize && (fp->f_type != DTYPE_VNODE ||
	    fp->f_ops->fo_advlock == NULL)) {
		error = ENOSYS;
		goto out;
	}
	error = copyin(irix_pointer(arg), &foreign, bytes);
	if (error != 0)
		goto out;
	fl.l_whence = foreign.small.whence;
	if (wide) {
		fl.l_start = (int64_t)((uint64_t)foreign.wide.start_hi << 32 |
		    foreign.wide.start_lo);
		fl.l_len = (int64_t)((uint64_t)foreign.wide.len_hi << 32 |
		    foreign.wide.len_lo);
	} else {
		fl.l_start = foreign.small.start;
		fl.l_len = foreign.small.len;
	}
	if (!resize) {
		switch (foreign.small.type) {
		case 1: fl.l_type = F_RDLCK; break;
		case 2: fl.l_type = F_WRLCK; break;
		case 3: fl.l_type = F_UNLCK; break;
		default:
			error = EINVAL;
			goto out;
		}
		/* The BSD selectors retain IRIX's permission-independent locking.
		 * Ownership, byte ranges and close/exit release are process based. */
		if (!query && (command == 6 || command == 7) &&
		    ((fl.l_type == F_RDLCK && !(fp->f_flag & FREAD)) ||
		    (fl.l_type == F_WRLCK && !(fp->f_flag & FWRITE)))) {
			error = EBADF;
			goto out;
		}
	}
	switch (fl.l_whence) {
	case SEEK_SET:
		break;
	case SEEK_CUR:
		vn_lock(fp->f_vnode, LK_SHARED | LK_RETRY);
		base = fp->f_offset;
		VOP_UNLOCK(fp->f_vnode);
		break;
	case SEEK_END:
		error = (*fp->f_ops->fo_stat)(fp, &st);
		if (error != 0)
			goto out;
		base = st.st_size;
		break;
	default:
		error = EINVAL;
		goto out;
	}
	/* Normalize before the native vnode helper, avoiding its unchecked
	 * SEEK_CUR addition and translating IRIX's range errors explicitly. */
	if (base < 0 || fl.l_start > __type_max(off_t) - base) {
		error = EOVERFLOW;
		goto out;
	}
	fl.l_start += base;
	fl.l_whence = SEEK_SET;
	/* IRIX fcntl(2) defines both space commands as setting the EOF at
	 * l_start relative to l_whence. The kernel ignores type and length. */
	if (resize) {
		error = fl.l_start < 0 ? EINVAL :
		    (*fp->f_ops->fo_truncate)(fp, fl.l_start);
		if (error == 0)
			*rval = 0;
		goto out;
	}
	/* IRIX distinguishes a range wholly before offset zero from one
	 * whose negative start reaches zero. Use unsigned magnitude for
	 * INT64_MIN rather than negating it in signed arithmetic. */
	if (fl.l_start < 0) {
		const uint64_t magnitude = -(uint64_t)fl.l_start;
		error = fl.l_len > 0 && (uint64_t)fl.l_len >= magnitude ?
		    EINVAL : EOVERFLOW;
		goto out;
	}
	if ((fl.l_len < 0 && fl.l_len < -fl.l_start) ||
	    (fl.l_len > 0 && fl.l_len > __type_max(off_t) - fl.l_start)) {
		error = EOVERFLOW;
		goto out;
	}
	if (fl.l_len < 0) {
		error = EINVAL;
		goto out;
	}
	if (query) {
		operation = F_GETLK;
	} else if (fl.l_type == F_UNLCK) {
		operation = F_UNLCK;
	} else {
		operation = F_SETLK;
		if (command == 7 || command == 13)
			flags |= F_WAIT;
		mutex_enter(p->p_lock);
		p->p_flag |= PK_ADVLOCK;
		mutex_exit(p->p_lock);
	}
	error = (*fp->f_ops->fo_advlock)(fp, p, operation, &fl, flags);
	if (error == EAGAIN)
		error = EACCES;
	if (error != 0)
		goto out;
	if (query) {
		foreign.small.type = fl.l_type == F_UNLCK ? 3 :
		    fl.l_type == F_RDLCK ? 1 : 2;
		/* A no-conflict query changes only l_type. Preserve padding and
		 * the caller's original relative range, as the vendor kernel does. */
		if (fl.l_type != F_UNLCK) {
			foreign.small.whence = fl.l_whence;
			if (wide) {
				foreign.wide.start_hi = (uint64_t)fl.l_start >> 32;
				foreign.wide.start_lo = fl.l_start;
				foreign.wide.len_hi = (uint64_t)fl.l_len >> 32;
				foreign.wide.len_lo = fl.l_len;
				foreign.wide.sysid = 0;
				foreign.wide.pid = fl.l_pid;
			} else {
				if (fl.l_start > INT32_MAX || fl.l_len > INT32_MAX) {
					error = EOVERFLOW;
					goto out;
				}
				foreign.small.start = fl.l_start;
				foreign.small.len = fl.l_len;
				foreign.small.sysid = 0;
				foreign.small.pid = fl.l_pid;
			}
		}
		error = copyout(&foreign, irix_pointer(arg), bytes);
	}
	if (error == 0)
		*rval = 0;
out:
	fd_putfile(fd);
	return error;
}

struct irix_fcntl_args {
	syscallarg(int32_t) fd;
	syscallarg(int32_t) cmd;
	syscallarg(uint32_t) arg;
};

static int
irix_fcntl(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_fcntl_args *uap = args;
	struct sys_fcntl_args native = { 0 };
	const uint32_t arg = SCARG(uap, arg);
	int error, value, converted;
	file_t *fp;
	bool socket = false;

	SCARG(&native, fd) = SCARG(uap, fd);
	switch (SCARG(uap, cmd)) {
	case 0: /* F_DUPFD: signed lower bound, not a destination to replace. */
		SCARG(&native, cmd) = F_DUPFD;
		SCARG(&native, arg) = (void *)(intptr_t)(int32_t)arg;
		/* Native allocation holds the source reference, checks limits and
		 * clears close-on-exec/fork. Preserve the newly allocated fd in
		 * rval; the flag-setting cases below instead return zero. */
		return sys_fcntl(l, &native, rval);
	case 1: /* F_GETFD */
		SCARG(&native, cmd) = F_GETFD;
		break;
	case 2: /* F_SETFD: do not alter NetBSD's independent close-on-fork bit. */
		if (fd_getfile(SCARG(uap, fd)) == NULL)
			return EBADF;
		if (arg & ~1U) {
			fd_putfile(SCARG(uap, fd));
			return EINVAL;
		}
		fd_set_exclose(l, SCARG(uap, fd), (arg & 1) != 0);
		fd_putfile(SCARG(uap, fd));
		*rval = 0;
		return 0;
	case 3: /* F_GETFL: keep type and flags under one native fd reference. */
		fp = fd_getfile(SCARG(uap, fd));
		if (fp == NULL)
			return EBADF;
		value = OFLAGS(fp->f_flag);
		socket = fp->f_type == DTYPE_SOCKET;
		fd_putfile(SCARG(uap, fd));
		*rval = irix_fileflags(value, socket);
		return 0;
	case 6: /* F_SETLK */
	case 7: /* F_SETLKW */
	case 10: /* F_ALLOCSP */
	case 11: /* F_FREESP */
	case 12: /* F_SETBSDLK */
	case 13: /* F_SETBSDLKW */
	case 14: /* F_GETLK */
		return irix_fcntl_flock(l, SCARG(uap, fd), SCARG(uap, cmd),
		    arg, rval);
	case 4: /* F_SETFL: append and canonicalized nonblocking subset. */
		if (arg & ~(3U | 0x4U | 0x8U | 0x80U | 0x200U | 0x8000U))
			return EINVAL;
		converted = 0;
		if (arg & 0x8)
			converted |= O_APPEND;
		if (arg & (0x4 | 0x80))
			converted |= O_NONBLOCK;
		if (arg & 0x8000) {
			fp = fd_getfile(SCARG(uap, fd));
			if (fp == NULL)
				return EBADF;
			bool regular = fp->f_type == DTYPE_VNODE &&
			    fp->f_vnode->v_type == VREG;
			fd_putfile(SCARG(uap, fd));
			if (!regular)
				return EINVAL;
			converted |= O_DIRECT;
		}
		SCARG(&native, cmd) = F_SETFL;
		SCARG(&native, arg) = (void *)(intptr_t)converted;
		break;
	case 30: { /* F_DIOINFO: constraints used by genfs_directio on FFS. */
		const struct {
			int32_t mem, miniosz, maxiosz;
		} limits = {
			DEV_BSIZE, DEV_BSIZE,
			/* genfs_directio splits a single request into MAXPHYS-sized
			 * transfers. Offer the 4 MiB request size used by IRIX XFS. */
			4 * 1024 * 1024
		};
		fp = fd_getfile(SCARG(uap, fd));
		if (fp == NULL)
			return EBADF;
		if (fp->f_type != DTYPE_VNODE || fp->f_vnode->v_type != VREG ||
		    strcmp(fp->f_vnode->v_mount->mnt_op->vfs_name, "ffs") != 0)
			error = EINVAL;
		else
			error = copyout(&limits, irix_pointer(arg), sizeof(limits));
		fd_putfile(SCARG(uap, fd));
		*rval = 0;
		return error;
	}
	default:
		/* Never forward a foreign selector into the native command space. */
		if (fd_getfile(SCARG(uap, fd)) == NULL)
			return EBADF;
		fd_putfile(SCARG(uap, fd));
		return EINVAL;
	}
	error = sys_fcntl(l, &native, rval);
	if (error != 0)
		return error;
	if (SCARG(uap, cmd) == 1) {
		*rval &= FD_CLOEXEC;
	} else {
		*rval = 0;
	}
	return 0;
}

struct irix_recvmsg_args {
	syscallarg(int32_t) fd;
	syscallarg(uint32_t) msg;
	syscallarg(int32_t) flags;
};

static int
irix_recvmsg(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_recvmsg_args *uap = args;
	struct {
		uint32_t name;
		int32_t namelen;
		uint32_t iov;
		int32_t iovlen;
		uint32_t rights;
		int32_t rightslen;
	} foreign;
	struct { uint32_t base, len; } vector[16];
	struct iovec iov[__arraycount(vector)];
	struct msghdr native = { 0 };
	struct mbuf *from = NULL, *data = NULL, *control = NULL, *m;
	bool receive_right = false;
	struct socket *so;
	uint32_t total = 0, zero = 0;
	int error, flags = 0;

	CTASSERT(sizeof(foreign) == 24);
	CTASSERT(sizeof(vector[0]) == 8);
	/* Unlike sendmsg, IRIX reads the header before validating the fd. */
	error = copyin(irix_pointer(SCARG(uap, msg)), &foreign, sizeof(foreign));
	if (error != 0)
		return error;
	if (foreign.iovlen <= 0 || (unsigned)foreign.iovlen > __arraycount(vector))
		return EMSGSIZE;
	error = copyin(irix_pointer(foreign.iov), vector,
	    foreign.iovlen * sizeof(vector[0]));
	if (error != 0)
		return error;
	error = fd_getsock(SCARG(uap, fd), &so);
	if (error != 0)
		return error;
	if (so->so_type != SOCK_STREAM ||
	    (so->so_proto->pr_domain->dom_family != AF_LOCAL &&
	    (so->so_proto->pr_domain->dom_family != AF_INET ||
	    so->so_proto->pr_protocol != IPPROTO_TCP))) {
		error = EAFNOSUPPORT;
		goto out;
	}
	if (so->so_proto->pr_domain->dom_family == AF_LOCAL) {
		if (foreign.name != 0 || foreign.namelen != 0) {
			error = EOPNOTSUPP;
			goto out;
		}
		receive_right = foreign.rights != 0 || foreign.rightslen != 0;
		/* The legacy GNOME protocol transfers one descriptor at a
		 * time. Do not reproduce truncated integer handles, leaked
		 * descriptors or MSG_PEEK's unexternalized IRIX rights. */
		if (receive_right && (foreign.rights == 0 ||
		    foreign.rightslen < 4 || foreign.rightslen > 64 ||
		    SCARG(uap, flags) != 0)) {
			error = EOPNOTSUPP;
			goto out;
		}
	}
	/* Only legacy stream receives and peeking are qualified. */
	if ((uint32_t)SCARG(uap, flags) & ~2U) {
		error = EOPNOTSUPP;
		goto out;
	}
	if (SCARG(uap, flags) & 2)
		flags = MSG_PEEK;
	for (int i = 0; i < foreign.iovlen; i++) {
		if (vector[i].len > INT32_MAX - total) {
			error = EINVAL;
			goto out;
		}
		total += vector[i].len;
		iov[i].iov_base = irix_pointer(vector[i].base);
		iov[i].iov_len = vector[i].len;
	}
	*rval = 0;
	if (flags & MSG_PEEK) {
		native.msg_iov = iov;
		native.msg_iovlen = foreign.iovlen;
		native.msg_flags = MSG_PEEK;
		error = do_sys_recvmsg_so(l, SCARG(uap, fd), so, &native,
		    &from, NULL, rval);
	} else {
		struct uio receive = { .uio_resid = total };
		struct uio copied = {
			.uio_iov = iov, .uio_iovcnt = foreign.iovlen,
			.uio_resid = total, .uio_rw = UIO_READ,
			.uio_vmspace = l->l_proc->p_vmspace,
		};

		/* IRIX consumes received data before copying it to user buffers.
		 * Native user-uio receives retain a faulting stream mbuf instead.
		 * Request native-owned mbufs, then scatter-copy and release them;
		 * this needs no allocation proportional to the foreign length. */
		error = (*so->so_receive)(so, &from, &receive, &data,
		    receive_right ? &control : NULL, &flags);
		if (receive.uio_resid != total &&
		    (error == ERESTART || error == EINTR || error == EWOULDBLOCK))
			error = 0;
		if (error == 0) {
#ifdef DIAGNOSTIC
			size_t received = 0;

			/* A stream receive can return a trimmed packet header,
			 * or no mbuf at EOF. m_length() trusts that header's
			 * original packet length and does not accept NULL. */
			for (m = data; m != NULL; m = m->m_next)
				received += m->m_len;
			KASSERT(received == total - receive.uio_resid);
#endif
			for (m = data; m != NULL && error == 0; m = m->m_next)
				error = uiomove(mtod(m, void *), m->m_len, &copied);
			*rval = total - copied.uio_resid;
		}
	}
	/* A later user-buffer fault returns the successfully copied prefix. */
	if (error == EFAULT && *rval != 0)
		error = 0;
	if (error != 0)
		goto out;
	/* TCP supplies neither a sender address nor access rights. IRIX only
	 * updates a length when its corresponding pointer is non-null, leaving
	 * unused fields and the rest of the foreign header untouched. Measured
	 * IRIX ignores faults when writing either output length, including
	 * read-only headers whose receive buffers were successfully filled. */
	if (foreign.name != 0)
		(void)copyout(&zero, irix_pointer(SCARG(uap, msg) + 4U), sizeof(zero));
	if (receive_right && control != NULL) {
		struct cmsghdr *cm = mtod(control, struct cmsghdr *);
		const int32_t length = sizeof(int32_t);

		/* Native socket code has externalized these descriptors. Any
		 * failure below must close all of them, including a native
		 * peer's larger or multiple control messages. */
		if (control->m_next != NULL || control->m_len < (int)CMSG_LEN(length) ||
		    cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS ||
		    cm->cmsg_len != CMSG_LEN(length)) {
			error = EOPNOTSUPP;
			goto out;
		}
		error = copyout(CMSG_DATA(cm), irix_pointer(foreign.rights), length);
		if (error == 0)
			error = copyout(&length, irix_pointer(SCARG(uap, msg) + 20U),
			    sizeof(length));
		if (error != 0)
			goto out;
		free_control_mbuf(l, control, NULL);
		control = NULL;
	} else if (foreign.rights != 0) {
		(void)copyout(&zero, irix_pointer(SCARG(uap, msg) + 20U), sizeof(zero));
	}
out:
	free_control_mbuf(l, control, control);
	m_freem(from);
	m_freem(data);
	fd_putfile(SCARG(uap, fd));
	return error;
}

struct irix_sendmsg_args {
	syscallarg(int32_t) fd;
	syscallarg(uint32_t) msg;
	syscallarg(int32_t) flags;
};

static int
irix_sendmsg(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_sendmsg_args *uap = args;
	struct {
		uint32_t name;
		int32_t namelen;
		uint32_t iov;
		int32_t iovlen;
		uint32_t rights;
		int32_t rightslen;
	} foreign;
	struct {
		uint32_t base, len;
	} vector[16];
	struct iovec iov[__arraycount(vector)];
	struct msghdr native = { 0 };
	struct socket *so;
	file_t *fp;
	bool send_right;
	uint32_t total = 0;
	int error;

	CTASSERT(sizeof(foreign) == 24);
	CTASSERT(sizeof(vector[0]) == 8);
	/* IRIX validates the socket descriptor before reading the message. */
	error = fd_getsock1(SCARG(uap, fd), &so, &fp);
	if (error != 0)
		return error;
	error = copyin(irix_pointer(SCARG(uap, msg)), &foreign, sizeof(foreign));
	if (error != 0)
		goto out;
	if (so->so_type != SOCK_STREAM ||
	    (so->so_proto->pr_domain->dom_family != AF_LOCAL &&
	    (so->so_proto->pr_domain->dom_family != AF_INET ||
	    so->so_proto->pr_protocol != IPPROTO_TCP))) {
		error = EAFNOSUPPORT;
		goto out;
	}
	/* Destination addresses, extended/XPG message layouts and foreign
	 * flags need separate contracts. No foreign flag can select native
	 * kernel-only ownership behavior. */
	send_right = foreign.rights != 0 || foreign.rightslen != 0;
	if (SCARG(uap, flags) != 0 || foreign.name != 0 || foreign.namelen != 0 ||
	    (send_right && (so->so_proto->pr_domain->dom_family != AF_LOCAL ||
	    foreign.rights == 0 || foreign.rightslen != 4))) {
		error = foreign.rights != 0 && foreign.rightslen == 0 &&
		    so->so_proto->pr_domain->dom_family == AF_LOCAL ? EINVAL : EOPNOTSUPP;
		goto out;
	}
	if (foreign.iovlen <= 0 || (unsigned)foreign.iovlen > __arraycount(vector)) {
		error = EMSGSIZE;
		goto out;
	}
	if (foreign.iovlen != 0) {
		error = copyin(irix_pointer(foreign.iov), vector,
		    foreign.iovlen * sizeof(vector[0]));
		if (error != 0)
			goto out;
	}
	for (int i = 0; i < foreign.iovlen; i++) {
		/* The foreign return and residual are signed 32-bit even on LP64. */
		if (vector[i].len > INT32_MAX - total) {
			error = EINVAL;
			goto out;
		}
		total += vector[i].len;
		iov[i].iov_base = irix_pointer(vector[i].base);
		iov[i].iov_len = vector[i].len;
	}
	native.msg_iov = iov;
	native.msg_iovlen = foreign.iovlen;
	if (send_right) {
		struct mbuf *control;
		struct cmsghdr *cm;
		int32_t descriptor;

		if (total == 0) {
			error = EOPNOTSUPP;
			goto out;
		}
		error = copyin(irix_pointer(foreign.rights), &descriptor,
		    sizeof(descriptor));
		if (error != 0)
			goto out;
		control = m_get(M_WAIT, MT_CONTROL);
		control->m_len = CMSG_SPACE(sizeof(descriptor));
		cm = mtod(control, struct cmsghdr *);
		memset(cm, 0, control->m_len);
		cm->cmsg_len = CMSG_LEN(sizeof(descriptor));
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		memcpy(CMSG_DATA(cm), &descriptor, sizeof(descriptor));
		native.msg_control = control;
		native.msg_controllen = control->m_len;
		/* do_sys_sendmsg_so owns the mbuf on every return path. */
		native.msg_flags = MSG_CONTROLMBUF;
	}
	*rval = 0;
	error = do_sys_sendmsg_so(l, SCARG(uap, fd), so, fp, &native, 0, rval);
out:
	fd_putfile(SCARG(uap, fd));
	return error;
}

struct irix_shutdown_args {
	syscallarg(int32_t) fd;
	syscallarg(int32_t) how;
};

static int
irix_shutdown(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_shutdown_args *uap = args;
	struct socket *so;
	int error;

	error = fd_getsock(SCARG(uap, fd), &so);
	if (error != 0)
		return error;
	solock(so);
	/* The connection check precedes direction validation on IRIX. */
	if ((so->so_state & SS_ISCONNECTED) == 0) {
		error = ENOTCONN;
	} else if (SCARG(uap, how) == SHUT_WR &&
	    (so->so_state & SS_CANTSENDMORE) != 0) {
		/* Repeating a write shutdown must retain the readable half;
		 * do not ask TCP to advance its close state a second time. */
		error = 0;
	} else {
		error = soshutdown(so, SCARG(uap, how));
		/* Full shutdown immediately disconnects the foreign endpoint;
		 * native TCP still owns its PCB and completes protocol teardown. */
		if (error == 0 && SCARG(uap, how) == SHUT_RDWR)
			soisdisconnected(so);
	}
	sounlock(so);
	fd_putfile(SCARG(uap, fd));
	if (error == 0)
		*rval = 0;
	return error;
}

/* Traditional IRIX/SVR4 signal numbers. Realtime/checkpoint signals remain
 * outside this subset. Preserve native-only mask bits on replacement. */
const uint8_t irix_signal_map[32] = {
	0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGEMT,
	SIGFPE, SIGKILL, SIGBUS, SIGSEGV, SIGSYS, SIGPIPE, SIGALRM, SIGTERM,
	SIGUSR1, SIGUSR2, SIGCHLD, SIGPWR, SIGWINCH, SIGURG, SIGIO, SIGSTOP,
	SIGTSTP, SIGCONT, SIGTTIN, SIGTTOU, SIGVTALRM, SIGPROF, SIGXCPU, SIGXFSZ,
};

static void
irix_prda_sigmask(struct lwp *l)
{
	struct proc *p = l->l_proc;
	struct irix_process *ip = p->p_emuldata;
	uint32_t hold[2];
	sigset_t mask;

	if (ip == NULL || !ip->threads)
		return;
	/* Like the existing PRDA fork policy, a damaged reserved mapping is
	 * not repaired behind UVM's protection checks. No user address is
	 * retained or dereferenced directly by the kernel. */
	if (copyin(irix_pointer(IRIX_PRDA_HOLD), hold, sizeof(hold)) != 0)
		sigexit(l, SIGSEGV);
	mutex_enter(p->p_lock);
	mask = l->l_sigmask;
	irix_mask_import(hold[1], hold[0], &mask);
	(void)sigprocmask1(l, SIG_SETMASK, &mask, NULL);
	mutex_exit(p->p_lock);
}

int
irix_prda_maskout(struct lwp *l)
{
	struct proc *p = l->l_proc;
	struct irix_process *ip = p->p_emuldata;
	uint32_t hold[2] = { 0, 0 };

	if (!ip->threads)
		return 0;
	mutex_enter(p->p_lock);
	irix_mask_export(&l->l_sigmask, &hold[1], &hold[0]);
	mutex_exit(p->p_lock);
	return copyout(hold, irix_pointer(IRIX_PRDA_HOLD), sizeof(hold));
}

struct irix_prctl_args {
	syscallarg(uint32_t) option;
	syscallarg(uint32_t) argument;
	syscallarg(uint32_t) target;
	syscallarg(uint32_t) signo;
};

static int
irix_prctl(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_prctl_args *uap = args;
	struct proc *p = l->l_proc;
	struct irix_process *ip = p->p_emuldata;
	uint32_t flags, hold[2] = { 0, 0 };
	int error;

	if (SCARG(uap, option) == 21)
		return irix_thread_ctl(l, SCARG(uap, argument), SCARG(uap, target),
		    SCARG(uap, signo), rval);
	if (SCARG(uap, option) != 20) /* PR_INIT_THREADS */
		return irix_share_prctl(l, SCARG(uap, option), SCARG(uap, argument), rval);
	if (ip->threads) {
		*rval = 0;
		return 0;
	}
	if (!irix_share_single(p))
		return EOPNOTSUPP;
	if ((error = copyin(irix_pointer(IRIX_PRDA_FLAGS), &flags,
	    sizeof(flags))) != 0)
		return error;
	mutex_enter(p->p_lock);
	irix_mask_export(&l->l_sigmask, &hold[1], &hold[0]);
	mutex_exit(p->p_lock);
	/* Both ABIs on the reference use a big-endian 64-bit kernel hold:
	 * the traditional signals occupy the second explicit 32-bit word.
	 * Publish the valid bit last and preserve unrelated PRDA contents. */
	if ((error = copyout(hold, irix_pointer(IRIX_PRDA_HOLD),
	    sizeof(hold))) != 0)
		return error;
	flags |= 1U;
	if ((error = copyout(&flags, irix_pointer(IRIX_PRDA_FLAGS),
	    sizeof(flags))) != 0)
		return error;
	ip->threads = true;
	*rval = 0;
	return 0;
}

static void
irix_proc_exec(struct proc *p, struct exec_package *epp)
{
	struct irix_process *ip = p->p_emuldata;

	if (ip == NULL)
		p->p_emuldata = kmem_zalloc(sizeof(*ip), KM_SLEEP);
	else {
		irix_usema_leave(p);
		irix_usync_release(ip);
		irix_threads_release(p);
		irix_share_leave(p);
		memset(ip, 0, sizeof(*ip));
	}
}

static void
irix_proc_fork(struct proc *child, struct lwp *parent, int flags)
{
	const struct irix_process *old = parent->l_proc->p_emuldata;
	struct irix_process *ip = kmem_zalloc(sizeof(*ip), KM_SLEEP);

	ip->reset_hold = old->threads;
	memcpy(ip->signal, old->signal, sizeof(ip->signal));
	child->p_emuldata = ip;
	irix_share_fork(child, parent);
}

static void
irix_proc_exit(struct proc *p)
{
	struct irix_process *ip = p->p_emuldata;

	irix_usema_leave(p);
	irix_usync_release(ip);
	irix_threads_release(p);
	irix_share_leave(p);
	p->p_emuldata = NULL;
	kmem_free(ip, sizeof(*ip));
}

/*
 * Called after an EOF fault, with no map or filesystem lock held. Take
 * a reference while the entry is stable, then drop the map lock before
 * growing the vnode. uvm_fault rechecks the mapping before retry.
 */
static bool
irix_grow_page(struct lwp *l, vaddr_t va, vm_prot_t access)
{
	struct proc *p = l->l_proc;
	struct vm_map *map = &p->p_vmspace->vm_map;
	struct vm_map_entry *entry;
	struct vnode *vp;
	uint64_t offset;
	struct vattr attr;
	int error;

	vm_map_lock_read(map);
	if (!uvm_map_lookup_entry(map, va, &entry) ||
	    (entry->etype & UVM_ET_FILEGROW) == 0 ||
	    (entry->protection & access) == 0) {
		vm_map_unlock_read(map);
		return false;
	}
	vp = (struct vnode *)entry->object.uvm_obj;
	offset = entry->offset + (va - entry->start);
	vref(vp);
	vm_map_unlock_read(map);

	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	error = VOP_GETATTR(vp, &attr, l->l_cred);
	if (error == 0 && offset >= attr.va_size) {
		/* vn_mmap already checked the offset plus mapping length. */
		uint64_t end = offset + PAGE_SIZE;
		if (end > p->p_rlimit[RLIMIT_FSIZE].rlim_cur)
			error = EFBIG;
		else if ((attr.va_flags & (IMMUTABLE|APPEND|SF_SNAPSHOT)) != 0)
			error = EPERM;
		else if ((error = vn_writechk(vp)) == 0) {
			vattr_null(&attr);
			attr.va_size = end;
			error = VOP_SETATTR(vp, &attr, l->l_cred);
		}
	}
	vput(vp);

	/* Resolve the actual access. An unrelated pager error must still
	 * deliver a signal even if another fault already grew this file. */
	return error == 0 && uvm_fault(map, va, access) == 0;
}

static bool
irix_grow_fault(struct lwp *l, const ksiginfo_t *ksi)
{
	vm_prot_t access;

	if (ksi->ksi_signo != SIGBUS || ksi->ksi_code != BUS_ADRERR)
		return false;
	switch (ksi->ksi_trap) {
	case T_TLB_LD_MISS:
		access = VM_PROT_READ;
		break;
	case T_TLB_MOD:
	case T_TLB_ST_MISS:
		access = VM_PROT_WRITE;
		break;
	default:
		return false;
	}

	return irix_grow_page(l, trunc_page((vaddr_t)ksi->ksi_addr), access);
}

/* A kernel copy to user space takes the MIPS onfault path instead of
 * delivering SIGBUS. Retry each affected page only on the EOF error,
 * at a call site that can safely enter the filesystem. */
static int
irix_copyout_grow(struct lwp *l, const void *src, void *dst, size_t len)
{
	const char *from = src;
	vaddr_t to = (vaddr_t)dst;

	while (len != 0) {
		size_t n = MIN(len, PAGE_SIZE - (to & PAGE_MASK));
		int error = copyout(from, (void *)to, n);

		if (error == EINVAL && irix_grow_page(l, trunc_page(to),
		    VM_PROT_WRITE))
			error = copyout(from, (void *)to, n);
		if (error != 0)
			return error;
		from += n;
		to += n;
		len -= n;
	}
	return 0;
}

static void
irix_trapsignal(struct lwp *l, ksiginfo_t *ksi)
{

	if (irix_grow_fault(l, ksi))
		return;
	irix_prda_sigmask(l);
	trapsignal(l, ksi);
}

struct irix_sigprocmask_args {
	syscallarg(int32_t) how;
	syscallarg(uint32_t) set;
	syscallarg(uint32_t) oldset;
};

static int
irix_sigprocmask(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_sigprocmask_args *uap = args;
	struct proc *p = l->l_proc;
	uint32_t in[4], out[4] = { 0 };
	sigset_t requested, old;
	int error, how = 0;

	if (SCARG(uap, set) != 0) {
		/* IRIX reports a bad input address before an invalid operation. */
		error = copyin(irix_pointer(SCARG(uap, set)), in, sizeof(in));
		if (error != 0)
			return error;
		switch (SCARG(uap, how)) {
		case 1: how = SIG_BLOCK; break;
		case 2: how = SIG_UNBLOCK; break;
		case 3: case 256: how = SIG_SETMASK; break;
		default: return EINVAL;
		}
	}
	mutex_enter(p->p_lock);
	sigemptyset(&requested);
	if (how == SIG_SETMASK)
		requested = l->l_sigmask;
	if (SCARG(uap, set) != 0)
		irix_mask_import(in[0], in[1], &requested);
	error = sigprocmask1(l, how, SCARG(uap, set) != 0 ? &requested : NULL,
	    &old);
	mutex_exit(p->p_lock);
	if (error != 0)
		return error;
	if (SCARG(uap, set) != 0 &&
	    (error = irix_prda_maskout(l)) != 0)
		return error;
	if (SCARG(uap, oldset) != 0) {
		irix_mask_export(&old, &out[0], &out[1]);
		error = irix_copyout_grow(l, out, irix_pointer(SCARG(uap, oldset)),
		    sizeof(out));
		if (error != 0)
			return error;
	}
	*rval = 0;
	return 0;
}

/* Both foreign ABIs store argv/envp elements as signed 32-bit pointers.
 * Let native exec own pathname lookup, permissions, argument limits and the
 * final personality/ABI transition, including EJUSTRETURN on success. */
struct irix_execve_args {
	syscallarg(uint32_t) path;
	syscallarg(uint32_t) argv;
	syscallarg(uint32_t) envp;
};

static int
irix_exec_fetch(char * const *array, size_t index, char **value)
{
	const uint32_t *array32 = (const void *)array;
	uint32_t entry;
	int error;

	/* Original IRIX fetches aligned pointer words, unlike byte copyin. */
	if (((uintptr_t)array32 & 3) != 0)
		return EFAULT;
	error = copyin(array32 + index, &entry, sizeof(entry));

	if (error != 0)
		return error;
	*value = irix_pointer(entry);
	return 0;
}

static int
irix_execve(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_execve_args *uap = args;

	return execve1(l, true, irix_pointer(SCARG(uap, path)), -1,
	    irix_pointer(SCARG(uap, argv)), irix_pointer(SCARG(uap, envp)),
	    irix_exec_fetch);
}

/* Only the descriptor-limit query is admitted; native limits remain policy. */
struct irix_ulimit_args {
	syscallarg(int32_t) command;
	syscallarg(int32_t) value;
};

static int
irix_ulimit(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_ulimit_args *uap = args;
	struct proc *p = l->l_proc;
	rlim_t limit;

	if (SCARG(uap, command) != 4)
		return EINVAL;
	mutex_enter(p->p_lock);
	limit = p->p_rlimit[RLIMIT_NOFILE].rlim_cur;
	mutex_exit(p->p_lock);
	*rval = MIN(limit, INT32_MAX);
	return 0;
}

/* IRIX n32 keeps 32-bit pointers but uses 64-bit rlim_t even for the
 * ordinary getrlimit entry. o32 selects that layout with getrlimit64. */
struct irix_getrlimit_args {
	syscallarg(int32_t) resource;
	syscallarg(uint32_t) limits;
};

static int
irix_getrlimit_common(struct lwp *l, const void *args, register_t *rval,
    bool wide)
{
	const struct irix_getrlimit_args *uap = args;
	static const int native_resources[] = {
		RLIMIT_CPU, RLIMIT_FSIZE, RLIMIT_DATA, RLIMIT_STACK,
		RLIMIT_CORE, RLIMIT_NOFILE, RLIMIT_AS, RLIMIT_RSS,
		RLIMIT_NTHR
	};
	struct proc *p = l->l_proc;
	const int resource = SCARG(uap, resource);
	struct rlimit limit;
	int error;

	/* Validate the selector before touching user storage, including the
	 * invalid-selector/NULL combination measured on original IRIX. */
	if ((unsigned)resource >= __arraycount(native_resources))
		return EINVAL;
	mutex_enter(p->p_lock);
	limit = p->p_rlimit[native_resources[resource]];
	mutex_exit(p->p_lock);

	wide = wide || p->p_md.md_abi == _MIPS_BSD_API_N32;
	if (wide) {
		const uint64_t values[2] = {
			MIN(limit.rlim_cur, INT64_MAX),
			MIN(limit.rlim_max, INT64_MAX)
		};
		error = copyout(values, irix_pointer(SCARG(uap, limits)),
		    sizeof(values));
	} else {
		/* Original o32 distinguishes infinity from a finite limit
		 * too large for the 32-bit field (UINT32_MAX). */
		const uint32_t values[2] = {
			limit.rlim_cur == RLIM_INFINITY ? INT32_MAX :
			    MIN(limit.rlim_cur, UINT32_MAX),
			limit.rlim_max == RLIM_INFINITY ? INT32_MAX :
			    MIN(limit.rlim_max, UINT32_MAX)
		};
		error = copyout(values, irix_pointer(SCARG(uap, limits)),
		    sizeof(values));
	}
	if (error == 0)
		*rval = 0;
	return error;
}

static int
irix_getrlimit(struct lwp *l, const void *args, register_t *rval)
{

	return irix_getrlimit_common(l, args, rval, false);
}

static int
irix_getrlimit64(struct lwp *l, const void *args, register_t *rval)
{

	return irix_getrlimit_common(l, args, rval, true);
}

struct irix_waitsys_args {
	syscallarg(int32_t) type;
	syscallarg(int32_t) pid;
	syscallarg(uint32_t) info;
	syscallarg(uint32_t) options;
	syscallarg(uint32_t) rusage;
};

static int
irix_waitsys(struct lwp *l, const void *args, register_t *rval)
{
	const struct irix_waitsys_args *uap = args;
	uint32_t info[32] = { 0 };
	const uint32_t flags = SCARG(uap, options);
	int pid = 0, status = 0, options = 0, error;
	siginfo_t native;
	idtype_t type;

	/* Native wait owns selection, state transitions and consumption. */
	if (!(flags & 0xf) || (flags & ~(0xfU | 0x40U | 0x80U)))
		return EINVAL;
	if (SCARG(uap, pid) < 0)
		return EINVAL;
	switch (SCARG(uap, type)) {
	case 0: type = P_PID; break;
	case 2: type = P_PGID; break;
	case 7: type = P_ALL; break;
	default: return EINVAL;
	}
	if (SCARG(uap, rusage) != 0)
		return ENOSYS;
	if (SCARG(uap, info) == 0)
		return EINVAL;
	/* Reject unmapped ranges before consuming a child. Read-only storage
	 * passes this check: IRIX consumes the child before its copyout fails.
	 * A concurrent map change can still make the final copyout fail. */
	struct vm_map *map = &l->l_proc->p_vmspace->vm_map;
	vaddr_t start = SCARG(uap, info);
	if (start >= 0x80000000U || sizeof(info) > 0x80000000U - start)
		return EFAULT;
	vm_map_lock_read(map);
	bool mapped = uvm_map_checkprot(map, start, start + sizeof(info),
	    VM_PROT_NONE);
	vm_map_unlock_read(map);
	if (!mapped)
		return EFAULT;
	if (type == P_PID && SCARG(uap, pid) == 0)
		return ECHILD;
	if (flags & 1)
		options |= WEXITED;
	if (flags & 4)
		options |= WSTOPPED;
	if (flags & 8)
		options |= WCONTINUED;
	if (flags & 0x40)
		options |= WNOHANG;
	if (flags & 0x80)
		options |= WNOWAIT;
	if (flags & 2)
		options |= WTRAPPED;
	error = do_sys_waitid(type, SCARG(uap, pid), &pid, &status,
	    options, NULL, &native);
	if (error != 0)
		return error;
	info[5] = UINT32_MAX; /* IRIX's no-event status. */
	if (pid != 0) {
		info[0] = 18; /* IRIX SIGCHLD */
		info[3] = pid;
		if (WIFEXITED(status)) {
			info[1] = 1; /* CLD_EXITED */
			info[5] = WEXITSTATUS(status);
		} else if (WIFSTOPPED(status)) {
			info[1] = native.si_code == CLD_TRAPPED ? 4 : 5;
			for (unsigned i = 1; i < __arraycount(irix_signal_map); i++)
				if (irix_signal_map[i] == WSTOPSIG(status))
					info[5] = i;
		} else if (WIFCONTINUED(status)) {
			info[1] = 6; /* CLD_CONTINUED */
			info[5] = 25; /* IRIX SIGCONT */
		} else {
			info[1] = WCOREDUMP(status) ? 3 : 2;
			for (unsigned i = 1; i < __arraycount(irix_signal_map); i++)
				if (irix_signal_map[i] == WTERMSIG(status))
					info[5] = i;
		}
	}
	/* CPU accounting and resource usage are outside this exit-info subset.
	 * Native wait owns consumption; a later copyout fault does not undo it. */
	error = copyout(info, irix_pointer(SCARG(uap, info)), sizeof(info));
	if (error == 0) {
		*rval = 0;
		if (pid != 0 && !(flags & 0x80) &&
		    (WIFEXITED(status) || WIFSIGNALED(status)))
			rval[1] = (int16_t)status;
	}
	return error;
}

static struct sysent irix_o32_sysent[] = {
	[115] = { .sy_narg = 2, .sy_argsize = sizeof(struct irix_symlink_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_symlink },
	[30] = { .sy_narg = 2, .sy_argsize = sizeof(struct irix_file_times_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_utime },
	[235] = { .sy_narg = 2, .sy_argsize = sizeof(struct irix_file_times_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_utimets },
	[77] = { .sy_narg = 2, .sy_argsize = sizeof(struct irix_nanosleep_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_nanosleep },
	[19] = { .sy_narg = 4, .sy_argsize = sizeof(struct irix_lseek_args),
	    .sy_call = irix_lseek },
	[81] = { .sy_narg = 3, .sy_argsize = 3 * sizeof(register_t),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_getdents },
	[205] = { .sy_narg = 3, .sy_argsize = 3 * sizeof(register_t),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_getdents64 },
	[207] = { .sy_narg = 4, .sy_argsize = 4 * sizeof(register_t),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_ngetdents },
	[208] = { .sy_narg = 4, .sy_argsize = 4 * sizeof(register_t),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_ngetdents64 },
	[37] = { .sy_narg = 2, .sy_argsize = sizeof(struct irix_kill_args),
	    .sy_call = irix_kill },
	[87] = { .sy_narg = 3, .sy_argsize = sizeof(struct irix_poll_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_poll },
	[88] = { .sy_narg = 3, .sy_argsize = sizeof(struct irix_sigreturn_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_sigreturn },
	[162] = { .sy_narg = 4, .sy_argsize = sizeof(struct irix_sigaction_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_sigaction },
	/* IRIX o32 and n32 iovec both use a 32-bit pointer and length. */
#ifdef _LP64
	[181] = { .sy_narg = 3, .sy_argsize = sizeof(struct netbsd32_readv_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = (sy_call_t *)netbsd32_readv },
	[182] = { .sy_narg = 3, .sy_argsize = sizeof(struct netbsd32_writev_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = (sy_call_t *)netbsd32_writev },
#else
	[181] = { .sy_narg = 3, .sy_argsize = sizeof(struct sys_readv_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = (sy_call_t *)sys_readv },
	[182] = { .sy_narg = 3, .sy_argsize = sizeof(struct sys_writev_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = (sy_call_t *)sys_writev },
#endif
	[0] = { .sy_call = irix_o32_nosys },
	[1] = {
		.sy_narg = 1,
		.sy_argsize = sizeof(struct sys_exit_args),
		.sy_call = (sy_call_t *)sys_exit,
	},
	[2] = { .sy_call = irix_o32_fork },
	[3] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_o32_io_args),
		.sy_flags = SYCALL_ARG_PTR | SYCALL_RET_WIDE,
		.sy_call = irix_o32_read,
	},
	[4] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_o32_io_args),
		.sy_flags = SYCALL_ARG_PTR | SYCALL_RET_WIDE,
		.sy_call = irix_o32_write,
	},
	[5] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_o32_open_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_o32_open,
	},
	[8] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_creat_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_creat,
	},
	[6] = {
		.sy_narg = 1,
		.sy_argsize = sizeof(struct sys_close_args),
		.sy_call = (sy_call_t *)sys_close,
	},
	[9] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_two_paths_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_link,
	},
	[10] = {
		.sy_narg = 1,
		.sy_argsize = sizeof(struct irix_remove_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_unlink,
	},
	[12] = {
		.sy_narg = 1,
		.sy_argsize = sizeof(struct irix_chdir_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_chdir,
	},
	[13] = { .sy_call = irix_time },
	[17] = {
		.sy_narg = 1,
		.sy_argsize = sizeof(struct irix_o32_break_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_o32_break,
	},
	[15] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_chmod_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_chmod,
	},
	[16] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_chown_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_chown,
	},
	[20] = { .sy_call = (sy_call_t *)sys_getpid_with_ppid },
	[24] = { .sy_call = (sy_call_t *)sys_getuid_with_euid },
	[33] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_access_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_access,
	},
	[39] = { .sy_narg = 1, .sy_argsize = sizeof(struct irix_pgrpsys_args),
	    .sy_call = irix_pgrpsys },
	[40] = {
		.sy_narg = 4,
		.sy_argsize = sizeof(struct irix_o32_syssgi_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_o32_syssgi,
	},
	[41] = {
		.sy_narg = 1,
		.sy_argsize = sizeof(struct sys_dup_args),
		.sy_call = (sy_call_t *)sys_dup,
	},
	/* IRIX pipe has no kernel arguments and returns both fds in v0/v1.
	 * Native allocation owns limits, rollback and descriptor lifetime. */
	[42] = { .sy_call = sys_pipe },
	[60] = {
		.sy_narg = 1,
		.sy_argsize = sizeof(struct sys_umask_args),
		.sy_call = (sy_call_t *)sys_umask,
	},
	[59] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_execve_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_execve,
	},
	[63] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_ulimit_args),
		.sy_call = irix_ulimit,
	},
	[47] = { .sy_call = (sy_call_t *)sys_getgid_with_egid },
	[54] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_ioctl_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_ioctl,
	},
	[56] = {
		.sy_narg = 5,
		.sy_argsize = sizeof(struct irix_o32_sysmp_args),
		.sy_call = irix_o32_sysmp,
	},
	[62] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_fcntl_args),
		.sy_call = irix_fcntl,
	},
	[75] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_getrlimit_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_getrlimit64,
	},
	[79] = {
		.sy_narg = 1,
		.sy_argsize = sizeof(struct irix_remove_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_rmdir,
	},
	[80] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_mkdir_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_mkdir,
	},
	[82] = {
		.sy_narg = 1,
		.sy_argsize = sizeof(struct irix_sginap_args),
		.sy_call = irix_sginap,
	},
	[89] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_socketname_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_accept,
	},
	[90] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_connect_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_bind,
	},
	[91] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_connect_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_connect,
	},
	[93] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_socketname_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_getpeername,
	},
	[94] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_socketname_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_getsockname,
	},
	[95] = {
		.sy_narg = 5,
		.sy_argsize = sizeof(struct irix_getsockopt_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_getsockopt,
	},
	[96] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_listen_args),
		.sy_call = irix_listen,
	},
	[97] = {
		.sy_narg = 4,
		.sy_argsize = sizeof(struct irix_socket_io_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_recv,
	},
	[99] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_recvmsg_args),
		.sy_flags = SYCALL_ARG_PTR | SYCALL_RET_WIDE,
		.sy_call = irix_recvmsg,
	},
	[100] = {
		.sy_narg = 5,
		.sy_argsize = sizeof(struct irix_select_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_select,
	},
	[101] = {
		.sy_narg = 4,
		.sy_argsize = sizeof(struct irix_socket_io_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_send,
	},
	[102] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_sendmsg_args),
		.sy_flags = SYCALL_ARG_PTR | SYCALL_RET_WIDE,
		.sy_call = irix_sendmsg,
	},
	[105] = {
		.sy_narg = 5,
		.sy_argsize = sizeof(struct irix_setsockopt_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_setsockopt,
	},
	[106] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_shutdown_args),
		.sy_call = irix_shutdown,
	},
	[107] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_socket_args),
		.sy_call = irix_socket,
	},
	[108] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_gethostname_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_gethostname,
	},
	[114] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_two_paths_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_rename,
	},
	[116] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_readlink_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_readlink,
	},
	[148] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_getrlimit_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_getrlimit,
	},
	[155] = {
		.sy_narg = 4,
		.sy_argsize = sizeof(struct irix_socketpair_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_socketpair,
	},
	[146] = {
		.sy_narg = 1,
		.sy_argsize = sizeof(struct sys_fsync_args),
		.sy_call = (sy_call_t *)sys_fsync,
	},
	[158] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_xstat_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_xstat,
	},
	[159] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_xstat_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_lxstat,
	},
	[160] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_fxstat_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_fxstat,
	},
	[166] = { .sy_narg = 3, .sy_argsize = sizeof(struct irix_sigpoll_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_sigpoll },
	[164] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_sigprocmask_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_sigprocmask,
	},
	[174] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_statvfs_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_statvfs,
	},
	[175] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_statvfs_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_fstatvfs,
	},
	[178] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_chown_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_lchown,
	},
	[201] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_statvfs_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_statvfs64,
	},
	[202] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_statvfs_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_fstatvfs64,
	},
	[170] = {
		.sy_narg = 5,
		.sy_argsize = sizeof(struct irix_waitsys_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_waitsys,
	},
	[125] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_getitimer_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_getitimer,
	},
	[126] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_setitimer_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_setitimer,
	},
	[128] = {
		.sy_narg = 1,
		.sy_argsize = sizeof(struct irix_gettimeofday_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_gettimeofday,
	},
	[129] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_sproc_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_sproc,
	},
	[131] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_procblk_args),
		.sy_call = irix_procblk,
	},
	[132] = {
		.sy_narg = 5,
		.sy_argsize = sizeof(struct irix_sprocsp_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_sprocsp,
	},
	[223] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_usync_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_usync_cntl,
	},
	[204] = {
		.sy_narg = 4,
		.sy_argsize = sizeof(struct irix_nsproc_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_nsproc,
	},
	[130] = {
		.sy_narg = 4,
		.sy_argsize = sizeof(struct irix_prctl_args),
		.sy_call = irix_prctl,
	},
	[134] = {
		.sy_narg = 6,
		.sy_argsize = sizeof(struct irix_o32_mmap_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_o32_mmap,
	},
	[135] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct irix_o32_munmap_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_o32_munmap,
	},
	[136] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_o32_mprotect_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_o32_mprotect,
	},
	[150] = { .sy_narg = 3, .sy_argsize = sizeof(struct irix_cacheflush_args),
	    .sy_flags = SYCALL_ARG_PTR, .sy_call = irix_cacheflush },
	[153] = {
		.sy_narg = 2,
		.sy_argsize = sizeof(struct sys_fchmod_args),
		.sy_call = irix_usema_fchmod,
	},
	[137] = {
		.sy_narg = 3,
		.sy_argsize = sizeof(struct irix_msync_args),
		.sy_flags = SYCALL_ARG_PTR,
		.sy_call = irix_msync,
	},
};

static const uint32_t irix_o32_nomodbits[howmany(__arraycount(irix_o32_sysent), 32)] = { 0 };
static const char * const irix_o32_syscallnames[__arraycount(irix_o32_sysent)] = {
	[8] = "creat", [9] = "link", [60] = "umask", [146] = "fsync",
	[81] = "getdents",
	[205] = "getdents64", [223] = "usync_cntl",
	[207] = "ngetdents",
	[208] = "ngetdents64",
	[10] = "unlink", [79] = "rmdir", [115] = "symlink", [30] = "utime", [235] = "utimets",
	[174] = "statvfs", [175] = "fstatvfs",
	[201] = "statvfs64", [202] = "fstatvfs64",
	[0] = "unsupported", [1] = "exit", [3] = "read", [4] = "write", [181] = "readv", [182] = "writev",
	[37] = "kill", [88] = "sigreturn", [162] = "sigaction",
	[5] = "open", [6] = "close", [12] = "chdir", [17] = "break", [24] = "getuid",
	[39] = "pgrpsys", [40] = "syssgi",
	[33] = "access", [41] = "dup", [42] = "pipe", [59] = "execve", [63] = "ulimit",
	[19] = "lseek", [13] = "time", [15] = "chmod", [16] = "chown", [178] = "lchown", [128] = "gettimeofday",
	[125] = "getitimer", [126] = "setitimer",
	[75] = "getrlimit64", [80] = "mkdir", [148] = "getrlimit", [130] = "prctl",
	[2] = "fork", [129] = "sproc", [204] = "nsproc", [131] = "procblk", [132] = "sprocsp", [20] = "getpid", [164] = "sigprocmask", [166] = "sigpoll", [170] = "waitsys",
	[47] = "getgid", [54] = "ioctl", [56] = "sysmp", [134] = "mmap", [135] = "munmap",
	[136] = "mprotect", [137] = "msync", [150] = "cacheflush", [153] = "fchmod",
	[158] = "xstat", [159] = "lxstat", [160] = "fxstat", [77] = "nanosleep", [82] = "sginap", [87] = "poll", [91] = "connect",
	[89] = "accept", [90] = "bind", [96] = "listen",
	[93] = "getpeername", [94] = "getsockname", [95] = "getsockopt",
	[62] = "fcntl", [99] = "recvmsg", [100] = "select",
	[97] = "recv", [101] = "send", [102] = "sendmsg", [105] = "setsockopt",
	[106] = "shutdown", [107] = "socket", [108] = "gethostname", [114] = "rename", [116] = "readlink",
};

static void
irix_o32_syscall(struct lwp *l, uint32_t status, uint32_t cause, vaddr_t pc)
{
	struct proc * const p = l->l_proc;
	struct trapframe * const tf = l->l_md.md_utf;
	struct reg * const reg = &tf->tf_registers;
	const mips_reg_t saved_v0 = reg->r_regs[_R_V0];
	const uint32_t number = (uint32_t)saved_v0;
	const bool indirect = number == 1000;
	const uint32_t selected = indirect ? reg->r_regs[_R_A0] : number;
	const bool n32 = p->p_md.md_abi == _MIPS_BSD_API_N32;
	const size_t nregs = (n32 ? 8 : 4) - indirect;
	const size_t firstreg = indirect ? _R_A1 : _R_A0;
	register_t args[6] = { 0 };
	int code, error;

	CTASSERT(sizeof(struct irix_o32_mmap_args) == sizeof(args));
	KASSERT(n32 || p->p_md.md_abi == _MIPS_BSD_API_O32);
	/* Preserve the actual trap number, including unsupported calls which
	 * use table slot zero. Only emit records when explicitly traced. */
	if (KTRPOINT(p, KTR_USER)) {
		char record[160];
		int len = snprintf(record, sizeof(record),
		    "syscall=%u pc=%#x a0=%#x a1=%#x a2=%#x a3=%#x",
		    number, (uint32_t)pc, (uint32_t)reg->r_regs[_R_A0],
		    (uint32_t)reg->r_regs[_R_A1], (uint32_t)reg->r_regs[_R_A2],
		    (uint32_t)reg->r_regs[_R_A3]);
		ktr_kuser("irix_o32", record, len);
	}
	irix_prda_sigmask(l);
	curcpu()->ci_data.cpu_nsyscall++;
	reg->r_regs[_R_PC] = (cause & MIPS_CR_BR_DELAY) ?
	    mips_emul_branch(tf, pc, 0, false) : pc + sizeof(uint32_t);

	/* Never subtract or use an unchecked user value as an array index. */
	/* One level of syscall(number, ...); nested/unknown selectors use
	 * slot zero, consume no arguments, and never read the user stack. */
	switch (selected) {
	case 1001: code = 1; break;
	case 1002: code = 2; break;
	case 1003: code = 3; break;
	case 1004: code = 4; break;
	case 1181: code = 181; break;
	case 1182: code = 182; break;
	case 1005: code = 5; break;
	case 1006: code = 6; break;
	case 1008: code = 8; break;
	case 1009: code = 9; break;
	case 1010: code = 10; break;
	case 1115: code = 115; break;
	case 1235: code = 235; break;
	case 1012: code = 12; break;
	case 1013: code = 13; break;
	case 1015: code = 15; break;
	case 1016: code = 16; break;
	case 1017: code = 17; break;
	case 1019: code = 19; break;
	case 1020: code = 20; break;
	case 1024: code = 24; break;
	case 1030: code = 30; break;
	case 1033: code = 33; break;
	case 1037: code = 37; break;
	case 1039: code = 39; break;
	case 1040: code = 40; break;
	case 1041: code = 41; break;
	case 1042: code = 42; break;
	case 1047: code = 47; break;
	case 1054: code = 54; break;
	case 1056: code = 56; break;
	case 1059: code = 59; break;
	case 1060: code = 60; break;
	case 1062: code = 62; break;
	case 1063: code = 63; break;
	case 1075: code = 75; break;
	case 1077: code = 77; break;
	case 1079: code = 79; break;
	case 1080: code = 80; break;
	case 1082: code = 82; break;
	case 1081: code = 81; break;
	case 1204: code = 204; break;
	case 1223: code = 223; break;
	case 1205: code = 205; break;
	case 1207: code = 207; break;
	case 1208: code = 208; break;
	case 1087: code = 87; break;
	case 1088: code = 88; break;
	case 1089: code = 89; break;
	case 1090: code = 90; break;
	case 1091: code = 91; break;
	case 1093: code = 93; break;
	case 1094: code = 94; break;
	case 1095: code = 95; break;
	case 1096: code = 96; break;
	case 1097: code = 97; break;
	case 1099: code = 99; break;
	case 1100: code = 100; break;
	case 1101: code = 101; break;
	case 1102: code = 102; break;
	case 1105: code = 105; break;
	case 1106: code = 106; break;
	case 1107: code = 107; break;
	case 1108: code = 108; break;
	case 1114: code = 114; break;
	case 1116: code = 116; break;
	case 1125: code = 125; break;
	case 1126: code = 126; break;
	case 1128: code = 128; break;
	case 1129: code = 129; break;
	case 1130: code = 130; break;
	case 1131: code = 131; break;
	case 1132: code = 132; break;
	case 1134: code = 134; break;
	case 1135: code = 135; break;
	case 1136: code = 136; break;
	case 1137: code = 137; break;
	case 1148: code = 148; break;
	case 1150: code = 150; break;
	case 1153: code = 153; break;
	case 1155: code = 155; break;
	case 1146: code = 146; break;
	case 1158: code = 158; break;
	case 1159: code = 159; break;
	case 1160: code = 160; break;
	case 1162: code = 162; break;
	case 1164: code = 164; break;
	case 1166: code = 166; break;
	case 1174: code = 174; break;
	case 1175: code = 175; break;
	case 1178: code = 178; break;
	case 1201: code = 201; break;
	case 1202: code = 202; break;
	case 1170: code = 170; break;
	default: code = 0; break;
	}
	const size_t nargs = irix_o32_sysent[code].sy_narg;
	KASSERT(nargs <= __arraycount(args));
	if (code == 19) {
		const int64_t offset = n32 ? reg->r_regs[firstreg + 1] :
		    (int32_t)reg->r_regs[firstreg + 1];
		args[0] = (int32_t)reg->r_regs[firstreg];
		args[1] = (uint32_t)((uint64_t)offset >> 32);
		args[2] = (uint32_t)offset;
		args[3] = (int32_t)reg->r_regs[firstreg + 2];
	} else {
		for (size_t i = 0; i < MIN(nargs, nregs); i++)
			args[i] = (int32_t)reg->r_regs[firstreg + i];
		if (nargs > nregs) {
			const uint32_t usp = reg->r_regs[_R_SP];
			int32_t spill[3];
			const size_t bytes = (nargs - nregs) * sizeof(spill[0]);
			/* The remaining entries use 32-bit arguments, at most six slots.
			 * n32 never spills here; lseek was normalized separately. */
			KASSERT(!n32 && bytes <= sizeof(spill));
			/* Both forms spill after the four o32 argument home slots. */
			if (usp > UINT32_MAX - 16 - (bytes - 1)) {
				error = EFAULT;
				goto done;
			}
			error = copyin(irix_pointer(usp + 16), spill, bytes);
			if (error != 0)
				goto done;
			for (size_t i = nregs; i < nargs; i++)
				args[i] = spill[i - nregs];
		}
	}
	error = sy_invoke(&irix_o32_sysent[code], l, args,
	    &reg->r_regs[_R_V0], code);
done:
	switch (error) {
	case 0:
		/* n32 lseek returns a 64-bit offset; other entries return words. */
		if (!(code == 19 && n32))
			reg->r_regs[_R_V0] = (int32_t)reg->r_regs[_R_V0];
		reg->r_regs[_R_V1] = (int32_t)reg->r_regs[_R_V1];
		reg->r_regs[_R_A3] = 0;
		break;
	case ERESTART:
		reg->r_regs[_R_V0] = saved_v0;
		reg->r_regs[_R_PC] = pc;
		break;
	case EJUSTRETURN:
		break;
	default:
		reg->r_regs[_R_V0] = irix_error_number(error);
		reg->r_regs[_R_A3] = 1;
		break;
	}
	if (KTRPOINT(p, KTR_USER)) {
		char record[100];
		int len = snprintf(record, sizeof(record),
		    "syscall=%u v0=%#x a3=%u", selected,
		    (uint32_t)reg->r_regs[_R_V0],
		    (uint32_t)reg->r_regs[_R_A3]);
		ktr_kuser("irix_ret", record, len);
	}
	KASSERT(l->l_blcnt == 0);
	KASSERT(curcpu()->ci_biglock_count == 0);
	userret(l);
}

static void
irix_o32_syscall_intern(struct proc *p)
{

	p->p_md.md_syscall = irix_o32_syscall;
}

static void
irix_o32_setregs(struct lwp *l, struct exec_package *epp, vaddr_t stack)
{

	/* Commit ABI state only after executable selection has succeeded. */
	const Elf32_Ehdr *eh = epp->ep_hdr;
	l->l_proc->p_md.md_abi = (eh->e_flags & EF_MIPS_ABI2) ?
	    _MIPS_BSD_API_N32 : _MIPS_BSD_API_O32;
	setregs(l, epp, stack);
}

static struct emul emul_irix_o32 = {
	.e_name = "irix_o32",
	.e_flags = EMUL_NOCLDSTOP_CONT,
	.e_path = "/emul/irix",
	.e_nosys = 0,
	.e_nsysent = __arraycount(irix_o32_sysent),
	.e_sysent = irix_o32_sysent,
	.e_nomodbits = irix_o32_nomodbits,
	.e_syscallnames = irix_o32_syscallnames,
	.e_sendsig = irix_sendsig,
	.e_trapsignal = irix_trapsignal,
	.e_setregs = irix_o32_setregs,
	.e_proc_exec = irix_proc_exec,
	.e_proc_fork = irix_proc_fork,
	.e_proc_exit = irix_proc_exit,
	.e_lwp_exit = irix_thread_exit,
	.e_sigmask = irix_prda_sigmask,
	.e_syscall_intern = irix_o32_syscall_intern,
#ifdef _LP64
	.e_vm_default_addr = netbsd32_vm_default_addr,
#else
	.e_vm_default_addr = uvm_default_mapaddr,
#endif
};

static int
irix_o32_copyargs(struct lwp *l, struct exec_package *pack,
    struct ps_strings *arginfo, char **stackp, void *argp)
{
	struct exec_package local_pack = *pack;
	struct execsw local_exec = *pack->ep_esch;
	const uintptr_t vectors_end = (uintptr_t)*stackp +
	    (arginfo->ps_nargvstr + arginfo->ps_nenvstr + 3) * sizeof(uint32_t);
	Aux32Info aux[7];
	struct elf_args * const ap = pack->ep_emul_arg;
	size_t count = 0;
	int error;

	/* IRIX's six dynamic entries, or just AT_NULL for the static fixtures.
	 * Use current copyargs/ps_strings and emul-argument ownership rules. */
	CTASSERT(sizeof(struct elf_args) == 5 * sizeof(Elf32_Addr));
	CTASSERT(sizeof(Aux32Info) == 8);
	if (ap != NULL) {
		aux[count++] = (Aux32Info){ AT_PHDR, ap->arg_phaddr };
		aux[count++] = (Aux32Info){ AT_PHENT, ap->arg_phentsize };
		aux[count++] = (Aux32Info){ AT_PHNUM, ap->arg_phnum };
		aux[count++] = (Aux32Info){ AT_ENTRY, ap->arg_entry };
		aux[count++] = (Aux32Info){ AT_BASE, ap->arg_interp };
		aux[count++] = (Aux32Info){ AT_PAGESZ, PAGE_SIZE };
	}
	aux[count++] = (Aux32Info){ AT_NULL, 0 };
	const size_t size = count * sizeof(aux[0]);
	local_exec.es_arglen = roundup(vectors_end + size, 16) - vectors_end;
	KASSERT(local_exec.es_arglen <= pack->ep_esch->es_arglen);
	local_pack.ep_esch = &local_exec;
#ifdef _LP64
	error = netbsd32_copyargs(l, &local_pack, arginfo, stackp, argp);
#else
	error = copyargs(l, &local_pack, arginfo, stackp, argp);
#endif
	if (error != 0)
		return error;
	/* Explicit 32-bit PRDA prefix measured on the R4400 reference:
	 * PID, scheduling fields, ABI FP flags, and processor revision ID.
	 * The rest of the new native page remains zero-filled. */
	const Elf32_Ehdr *eh = pack->ep_hdr;
	const uint32_t prda[5] = { l->l_proc->p_pid, 0, 0,
	    (eh->e_flags & EF_MIPS_ABI2) != 0 ? 4U : 0U,
	    mips_options.mips_cpu_id };
	if ((error = copyout(prda, irix_pointer(IRIX_PRDA_ADDRESS +
	    IRIX_PRDA_SYS_OFFSET), sizeof(prda))) != 0)
		return error;
	if ((error = copyout(aux, *stackp, size)) != 0)
		return error;
	*stackp += size;
	exec_free_emul_arg(pack);
	return 0;
}

/* Validate the bounded vendor layout before the native ELF mapper sees it.
 * This is a separate contract from the unchanged Xiri static-note probe. */
enum irix_o32_image_kind {
	IRIX_IMAGE_DYNAMIC,
	IRIX_IMAGE_INTERPRETER,
	IRIX_IMAGE_STATIC
};

static int
irix_o32_runtime_image(struct lwp *l, struct vnode *vp, off_t filesize,
    const Elf32_Ehdr *eh, enum irix_o32_image_kind kind, Elf32_Phdr loads[2])
{
	Elf32_Phdr ph[16];
	unsigned nload = 0, ninterp = 0, ndynamic = 0, nphdr = 0;
	unsigned nreginfo = 0, noptions = 0;
	const bool interpreter = kind == IRIX_IMAGE_INTERPRETER;
	const bool standalone = kind == IRIX_IMAGE_STATIC;
	const bool n32 = (eh->e_flags & EF_MIPS_ABI2) != 0;
	/* Original Acrobat 4 uses MIPS-I CPIC and 4 KiB file alignment. */
	const bool legacy_o32 = kind == IRIX_IMAGE_DYNAMIC &&
	    eh->e_flags == EF_MIPS_CPIC;
	const uint32_t flags = standalone ? EF_MIPS_ABI2 :
	    n32 ? (interpreter ? 0x22 : 0x24) : (interpreter ? 3 : 5);
	/* IRIX 6.5.30 ships MIPS IV n32 applications and libc. Match the
	 * flags for the requested image kind only on a MIPS IV processor. */
	const bool mips4_runtime = !standalone && n32 &&
	    eh->e_flags == (EF_MIPS_ARCH_4 | flags) &&
	    (mips_options.mips_cpu_arch & CPU_ARCH_MIPS4) != 0;
	size_t phsize;
	int error;

#ifndef _LP64
	if (n32)
		return ENOEXEC;
#endif
	if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
	    eh->e_ident[EI_CLASS] != ELFCLASS32 ||
	    eh->e_ident[EI_DATA] != ELFDATA2MSB ||
	    eh->e_ident[EI_VERSION] != EV_CURRENT ||
	    eh->e_ident[EI_OSABI] != ELFOSABI_SYSV ||
	    eh->e_ident[EI_ABIVERSION] != 0 || eh->e_version != EV_CURRENT ||
	    eh->e_machine != EM_MIPS ||
	    eh->e_type != (interpreter ? ET_DYN : ET_EXEC) ||
	    (!legacy_o32 && !mips4_runtime &&
	     (n32 || eh->e_flags != (EF_MIPS_ARCH_2 | flags)) &&
	     eh->e_flags != (EF_MIPS_ARCH_3 | flags)) ||
	    mips_options.mips_cpu_arch < CPU_ARCH_MIPS3 ||
	    eh->e_ehsize != sizeof(*eh) || eh->e_phoff != sizeof(*eh) ||
	    eh->e_phentsize != sizeof(ph[0]) ||
	    eh->e_phnum == 0 || eh->e_phnum > __arraycount(ph))
		return ENOEXEC;
	/* The measured static n32 layout has RX/RW loads plus register and
	 * option metadata. It has no interpreter, dynamic section or note;
	 * marked static fixtures retain their separate admission path. */
	if (standalone && (!n32 || eh->e_phnum != 4))
		return ENOEXEC;
	phsize = eh->e_phnum * sizeof(ph[0]);
	if (filesize < 0 || sizeof(*eh) + phsize > (uint64_t)filesize)
		return ENOEXEC;
	if ((error = exec_read(l, vp, eh->e_phoff, ph, phsize,
	    IO_NODELOCKED)) != 0)
		return error;
	for (unsigned i = 0; i < eh->e_phnum; i++) {
		const Elf32_Phdr *p = &ph[i];

		if ((uint64_t)p->p_offset + p->p_filesz > (uint64_t)filesize)
			return ENOEXEC;
		switch (p->p_type) {
		case PT_LOAD: {
			/* Original n32 keyboard places RW data halfway through
			 * an 8 KiB page. The native readvn mapper includes the
			 * matching file prefix; RX/RW virtual pages stay separate.
			 * Do not extend this admission to interpreters or o32. */
			const bool subpage = n32 && !interpreter && !standalone &&
			    nload == 1 && p->p_align == 4096;
			if (nload == 2 ||
			    p->p_flags != (nload == 0 ? PF_R | PF_X : PF_R | PF_W) ||
			    p->p_memsz == 0 || p->p_memsz > 16 * 1024 * 1024 ||
			    p->p_filesz > p->p_memsz ||
			    p->p_vaddr < 0x00400000 ||
			    p->p_vaddr > 0x40000000 - p->p_memsz ||
			    p->p_offset > INT32_MAX - p->p_filesz ||
			    (p->p_vaddr & (subpage ? 4095 : PAGE_MASK)) != 0 ||
			    (p->p_offset & (subpage ||
			    (legacy_o32 && p->p_align == 4096) ? 4095 : PAGE_MASK)) != 0 ||
			    (subpage && (p->p_vaddr & PAGE_MASK) !=
			    (p->p_offset & PAGE_MASK)) ||
			    (subpage && (p->p_vaddr & PAGE_MASK) != 0 &&
			    p->p_filesz == 0) ||
			    p->p_align < (legacy_o32 || (!interpreter && nload == 1) ? 4096U :
			    (unsigned)PAGE_SIZE) || p->p_align > 1024 * 1024 ||
			    !powerof2(p->p_align) ||
			    p->p_vaddr % p->p_align != p->p_offset % p->p_align)
				return ENOEXEC;
			loads[nload++] = *p;
			break;
		}
		case PT_INTERP:
			if (standalone || interpreter || ++ninterp != 1)
				return ENOEXEC;
			break;
		case PT_DYNAMIC:
			if (standalone || ++ndynamic != 1 || p->p_filesz == 0)
				return ENOEXEC;
			break;
		case PT_PHDR:
			if (standalone || ++nphdr != 1 || p->p_offset != eh->e_phoff ||
			    p->p_filesz != phsize ||
			    (p->p_memsz != phsize && !(legacy_o32 && p->p_memsz == 0)))
				return ENOEXEC;
			break;
		case 0x70000000: /* PT_MIPS_REGINFO */
			if (standalone && (++nreginfo != 1 || p->p_filesz != 24 ||
			    p->p_memsz != 24 || p->p_flags != PF_R ||
			    p->p_align != 4 || (p->p_offset & 3) != 0))
				return ENOEXEC;
			break;
		case 0x70000001: /* PT_MIPS_RTPROC: may be outside mapped segments */
			if (standalone)
				return ENOEXEC;
			break;
		case 0x70000002: /* PT_MIPS_OPTIONS */
			if (standalone && (++noptions != 1 || p->p_filesz == 0 ||
			    p->p_filesz > 4096 || p->p_memsz != p->p_filesz ||
			    p->p_flags != PF_R || p->p_align != 8 ||
			    (p->p_offset & 7) != 0 || (p->p_filesz & 7) != 0))
				return ENOEXEC;
			break;
		default:
			return ENOEXEC;
		}
	}
	if (nload != 2 || ndynamic != (standalone ? 0 : 1) ||
	    ninterp != (interpreter || standalone ? 0 : 1) ||
	    (standalone && (nreginfo != 1 || noptions != 1)) ||
	    loads[0].p_offset != 0 || loads[0].p_filesz < sizeof(*eh) + phsize ||
	    loads[0].p_memsz != loads[0].p_filesz ||
	    loads[1].p_vaddr < round_page(loads[0].p_vaddr + loads[0].p_memsz) ||
	    (loads[1].p_filesz != 0 &&
	     loads[1].p_offset < (legacy_o32 || (n32 && !interpreter &&
	     !standalone && loads[1].p_align == 4096) ?
	     loads[0].p_filesz : round_page(loads[0].p_filesz))) ||
	    eh->e_entry < loads[0].p_vaddr ||
	    eh->e_entry >= loads[0].p_vaddr + loads[0].p_filesz ||
	    (eh->e_entry & 3) != 0)
		return ENOEXEC;
	/* Metadata passed to userland must point into file-backed image bytes. */
	for (unsigned i = 0; i < eh->e_phnum; i++) {
		const Elf32_Phdr *p = &ph[i];
		bool contained = false;

		if (p->p_type != PT_PHDR && p->p_type != PT_INTERP &&
		    p->p_type != PT_DYNAMIC && !(standalone &&
		    (p->p_type == 0x70000000 || p->p_type == 0x70000002)))
			continue;
		for (unsigned j = 0; j < 2; j++) {
			if (p->p_offset >= loads[j].p_offset &&
			    (uint64_t)p->p_offset + p->p_filesz <=
			    (uint64_t)loads[j].p_offset + loads[j].p_filesz &&
			    (uint64_t)p->p_vaddr == (uint64_t)loads[j].p_vaddr +
			    p->p_offset - loads[j].p_offset)
				contained = true;
		}
		if (!contained)
			return ENOEXEC;
	}
	return 0;
}

static int
irix_o32_runtime_probe(struct lwp *l, struct exec_package *epp,
    const Elf32_Ehdr *eh, char *interp, vaddr_t *pos)
{
	Elf32_Phdr main_loads[2], interp_loads[2];
	Elf32_Ehdr ieh;
	struct vattr va;
	struct vnode *vp;
	int error;

	if ((eh->e_flags & EF_MIPS_ABI2) ?
	    (strcmp(interp, "/lib32/libc.so.1") != 0 &&
	     strcmp(interp, "/usr/lib32/libc.so.1") != 0) :
	    (strcmp(interp, "/lib/libc.so.1") != 0 &&
	     strcmp(interp, "/usr/lib/libc.so.1") != 0))
		return ENOEXEC;
	if ((error = irix_o32_runtime_image(l, epp->ep_vp,
	    epp->ep_vap->va_size, eh, IRIX_IMAGE_DYNAMIC, main_loads)) != 0)
		return error;
	if ((error = emul_find_interp(l, epp, interp)) != 0)
		return error;
	vp = epp->ep_interp;
	/* Do not recursively lock an executable used as its own interpreter. */
	if (vp == epp->ep_vp)
		return ENOEXEC;
	vn_lock(vp, LK_SHARED | LK_RETRY);
	if (vp->v_type != VREG)
		error = EACCES;
	else if ((error = vn_marktext(vp)) == 0 &&
	    (error = VOP_GETATTR(vp, &va, l->l_cred)) == 0 &&
	    (error = exec_read(l, vp, 0, &ieh, sizeof(ieh), IO_NODELOCKED)) == 0)
		error = irix_o32_runtime_image(l, vp, va.va_size, &ieh,
		    IRIX_IMAGE_INTERPRETER, interp_loads);
	VOP_UNLOCK(vp);
	if (error != 0)
		return error;
	if (((eh->e_flags ^ ieh.e_flags) & EF_MIPS_ABI2) != 0)
		return ENOEXEC;
	/* The native interpreter mapper reserves gaps as well as segments. */
	const vaddr_t lo = interp_loads[0].p_vaddr;
	const vaddr_t hi = round_page(interp_loads[1].p_vaddr + interp_loads[1].p_memsz);
	for (unsigned i = 0; i < 2; i++) {
		if (main_loads[i].p_vaddr < hi &&
		    round_page(main_loads[i].p_vaddr + main_loads[i].p_memsz) > lo)
			return ENOEXEC;
	}
	/* IRIX libc's bootstrap GOT is already linked at this address. */
	*pos = ELF32_LINK_ADDR;
	return 0;
}

static int
irix_o32_probe_image(struct lwp *l, struct exec_package *epp, void *header,
    char *interp, vaddr_t *pos)
{
	const Elf32_Ehdr * const eh = header;
	Elf32_Phdr ph[3];
	const Elf32_Phdr * const load = &ph[0];
	const Elf32_Phdr *note;
	size_t phsize;
	/* namesz=5, descsz=4, type=IRIX, name=Xiri\0, version=1; big endian. */
	static const uint8_t marker[24] = {
		0, 0, 0, 5, 0, 0, 0, 4, 0x49, 0x52, 0x49, 0x58,
		'X', 'i', 'r', 'i', 0, 0, 0, 0, 0, 0, 0, 1
	};
	uint8_t actual[sizeof(marker)];
	int error;

	if (interp != NULL)
		return irix_o32_runtime_probe(l, epp, eh, interp, pos);

	if (eh->e_flags == (EF_MIPS_ARCH_3 | EF_MIPS_ABI2)) {
		Elf32_Phdr loads[2];

		return irix_o32_runtime_image(l, epp->ep_vp,
		    epp->ep_vap->va_size, eh, IRIX_IMAGE_STATIC, loads);
	}

	if (eh->e_ident[EI_CLASS] != ELFCLASS32 ||
	    eh->e_ident[EI_DATA] != ELFDATA2MSB ||
	    eh->e_ident[EI_VERSION] != EV_CURRENT ||
	    eh->e_ident[EI_OSABI] != ELFOSABI_SYSV ||
	    eh->e_ident[EI_ABIVERSION] != 0 || eh->e_version != EV_CURRENT ||
	    eh->e_machine != EM_MIPS || eh->e_type != ET_EXEC || interp != NULL ||
	    (eh->e_flags != 0x20000101
#ifdef _LP64
	     && eh->e_flags != 0x20000021
#endif
	    ) ||
	    mips_options.mips_cpu_arch < CPU_ARCH_MIPS3 ||
	    eh->e_ehsize != sizeof(*eh) || eh->e_phoff != sizeof(*eh) ||
	    eh->e_phentsize != sizeof(ph[0]) ||
	    (eh->e_phnum != 2 && eh->e_phnum != 3))
		return ENOEXEC;
	phsize = eh->e_phnum * sizeof(ph[0]);
	note = &ph[eh->e_phnum - 1];
	if ((error = exec_read(l, epp->ep_vp, eh->e_phoff, ph, phsize,
	    IO_NODELOCKED)) != 0)
		return error;

	/* Fixed RX text, optional separate RW data/BSS, and the exact note. */
	if (load->p_type != PT_LOAD || note->p_type != PT_NOTE ||
	    load->p_offset != 0 || load->p_vaddr != 0x00400000 ||
	    load->p_flags != (PF_R | PF_X) ||
	    load->p_filesz < sizeof(*eh) + phsize ||
	    load->p_filesz != load->p_memsz || load->p_filesz > 1024 * 1024 ||
	    load->p_filesz > epp->ep_vap->va_size ||
	    load->p_align < (unsigned)PAGE_SIZE || load->p_align > 1024 * 1024 ||
	    !powerof2(load->p_align) || (load->p_vaddr % load->p_align) != 0 ||
	    note->p_offset < sizeof(*eh) + phsize ||
	    note->p_filesz != sizeof(marker) ||
	    note->p_offset > load->p_filesz - sizeof(marker) ||
	    eh->e_entry < load->p_vaddr ||
	    eh->e_entry >= load->p_vaddr + load->p_filesz ||
	    (eh->e_entry & 3) != 0)
		return ENOEXEC;
	if (eh->e_phnum == 3) {
		const Elf32_Phdr * const data = &ph[1];

		/* This static subset uses page-separated segments in a bounded
		 * image window. Check subtraction bounds before any native mapper
		 * arithmetic, including its signed file offset and page rounding. */
		if (data->p_type != PT_LOAD || data->p_flags != (PF_R | PF_W) ||
		    data->p_memsz == 0 || data->p_memsz > 1024 * 1024 ||
		    data->p_filesz > data->p_memsz ||
		    data->p_align < (unsigned)PAGE_SIZE || data->p_align > 1024 * 1024 ||
		    !powerof2(data->p_align) ||
		    (data->p_vaddr & PAGE_MASK) != 0 ||
		    (data->p_offset & PAGE_MASK) != 0 ||
		    data->p_vaddr % data->p_align != data->p_offset % data->p_align ||
		    data->p_vaddr < round_page(load->p_vaddr + load->p_memsz) ||
		    data->p_vaddr > 0x01000000 - data->p_memsz ||
		    data->p_offset > INT32_MAX - data->p_filesz ||
		    (uint64_t)data->p_offset + data->p_filesz > epp->ep_vap->va_size ||
		    (data->p_filesz != 0 && data->p_offset < round_page(load->p_filesz)))
			return ENOEXEC;
	}
	if ((error = exec_read(l, epp->ep_vp, note->p_offset, actual,
	    sizeof(actual), IO_NODELOCKED)) != 0)
		return error;
	if (memcmp(actual, marker, sizeof(marker)) != 0)
		return ENOEXEC;
	return 0;
}

static int
irix_o32_probe(struct lwp *l, struct exec_package *epp, void *header,
    char *interp, vaddr_t *pos)
{
	int error = irix_o32_probe_image(l, epp, header, interp, pos);

	if (error != 0)
		return error;
	/* Original IRIX libGL explicitly maps its dispatch area at the page
	 * containing 0x1000 (zero on 8 KiB machines). Permit that range only
	 * after accepting an IRIX image. Native exec still uses its normal
	 * exec_vm_minaddr guard; no global user_va0_disable change is needed. */
	epp->ep_vm_minaddr = VM_MIN_ADDRESS;
	/* Admitted program/interpreter segments start above this private
	 * area. VM commands own allocation and failed-exec cleanup. */
	NEW_VMCMD(&epp->ep_vmcmds, vmcmd_map_zero, PAGE_SIZE,
	    IRIX_PRDA_ADDRESS, NULL, 0, VM_PROT_READ | VM_PROT_WRITE);
#ifdef _LP64
	/* Only package state here; setregs commits the selected process ABI. */
	epp->ep_flags |= EXEC_32;
	epp->ep_vm_maxaddr = USRSTACK32;
#endif
	return 0;
}

static int
irix_o32_makecmds(struct lwp *l, struct exec_package *epp)
{
	vaddr_t base;
	int error;

	error = exec_elf32_makecmds(l, epp);
	if (error)
		return error;

	/*
	 * Some SGI executables align their data to 4 KiB on a machine
	 * with 8 KiB pages.  obreak counts whole pages from vm_daddr.
	 * Include the leading part of the mapped page in that count so
	 * the first heap allocation begins at the actual end of data.
	 */
	base = trunc_page(epp->ep_daddr);
	epp->ep_dsize += epp->ep_daddr - base;
	epp->ep_daddr = base;
	return 0;
}

static struct execsw irix_o32_execsw[] = {
	{
		.es_hdrsz = sizeof(Elf32_Ehdr),
		.es_makecmds = irix_o32_makecmds,
		.u = { .elf_probe_func = irix_o32_probe },
		.es_emul = &emul_irix_o32,
		.es_prio = EXECSW_PRIO_ANY,
		.es_arglen = 7 * sizeof(Aux32Info) + 15,
		.es_copyargs = irix_o32_copyargs,
		.es_coredump = coredump_elf32,
		.es_setup_stack = exec_setup_stack,
	},
};

static int
compat_irix_o32_modcmd(modcmd_t cmd, void *arg)
{
	int error;

	switch (cmd) {
	case MODULE_CMD_INIT:
		error = irix_hdsp_events_init();
		if (error)
			return error;
		error = irix_usema_init();
		if (error) {
			irix_hdsp_events_fini();
			return error;
		}
		error = irix_dms_init();
		if (error) {
			irix_usema_fini();
			irix_hdsp_events_fini();
			return error;
		}
		error = exec_add(irix_o32_execsw, __arraycount(irix_o32_execsw));
		if (error) {
			irix_dms_fini();
			irix_usema_fini();
			irix_hdsp_events_fini();
		} else {
			irix_dms_resume();
			irix_usema_resume();
			irix_hdsp_events_resume();
		}
		return error;
	case MODULE_CMD_FINI:
		error = irix_usema_quiesce();
		if (error)
			return error;
		error = irix_hdsp_events_quiesce();
		if (error) {
			irix_usema_resume();
			return error;
		}
		error = irix_dms_quiesce();
		if (error) {
			irix_hdsp_events_resume();
			irix_usema_resume();
			return error;
		}
		error = exec_remove(irix_o32_execsw, __arraycount(irix_o32_execsw));
		if (error) {
			irix_dms_resume();
			irix_hdsp_events_resume();
			irix_usema_resume();
		} else {
			irix_dms_fini();
			irix_usema_fini();
			irix_hdsp_events_fini();
		}
		return error;
	default:
		return ENOTTY;
	}
}
