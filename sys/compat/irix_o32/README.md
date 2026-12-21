# Experimental Xiri o32/n32 personality

`options COMPAT_IRIX_O32` builds a deliberately narrow, opt-in personality on
big-endian o32 and LP64 MIPS kernels. It supports Xiri's synthetic static fixtures and a
bounded dynamic interpreter experiment, not restored `COMPAT_IRIX` or general
vendor-application compatibility.

This document retains successive implementation checkpoints. Earlier
unsupported-interface statements describe those checkpoints and can be
superseded by later sections. In particular, the terminal-attribute and
controlling-terminal section below supersedes the earlier TCGETA/TCGETS
limits: the original IRIX shell now passes interactive prompt, foreground
Ctrl-C/resize and normal-exit checks in GNOME Terminal. The companion Xiri
repository records current application qualification and remaining limits.

## Loadable module on an N64 kernel

`sys/modules/compat_irix_o32` builds the same personality as a kernel module
for `MACHINE_ARCH=mips64eb`. Its ELF32 interpreter supports both IRIX o32
and n32 programs. Use `options MODULAR`, `EXEC_ELF32` and `COMPAT_NETBSD32`
in the kernel and omit `COMPAT_IRIX_O32` when testing module delivery.
The module depends on `exec_elf32` and `compat_netbsd32`; these may be built
into the kernel. NetBSD's current MIPS module loader only supports N64, so
the 32-bit kernel still requires the built-in personality.

For direct SGI PROM boot, `makeoptions COPY_SYMTAB=1` supplies kernel symbols
without relying on a NetBSD bootloader's symbol-table bootinfo record.
Install the module beneath `sysctl -n kern.module.path`, in
`compat_irix_o32/compat_irix_o32.kmod`, and enable the modules rc.d service
with an entry in `/etc/modules.conf`. Interactive load/unload is denied at
securelevel 1; lifecycle tests run in single-user mode at securelevel 0.
The standard `exec_remove` scan refuses unload while a process uses this
personality. The Xiri companion repository supplies a bounded native-parent
busy-unload check and module build/guest probes in `lab/irix-module`.

The module currently requires this fork's exported `selcommon_kern` helper
and `emul.e_sigmask` callback, plus the `EMUL_NOCLDSTOP_CONT` policy described
below. It is not a stock-NetBSD deployment yet.
Newport and the native platform drivers remain separate kernel components.

The static probe accepts ELF32/MSB MIPS III `ET_EXEC`, System V OSABI, ABI version zero,
and flags `0x20000101` (o32), or `0x20000021` (n32 on LP64). It requires two or three program headers immediately
after the ELF header, in this order: read/execute text, optional read/write
data/BSS, and one note. Text starts at `0x00400000` and file offset zero, has
equal file/memory sizes of at most 1 MiB, and contains both the entry point and
note. The earlier text-only layout remains accepted. This static path has no
interpreter, dynamic segment, or relocation.

The optional data segment has exactly R/W flags, nonzero memory size up to
1 MiB, and file size no larger than memory size. A zero file size supplies pure
BSS. Virtual address and file offset must be page-aligned, with congruent
power-of-two ELF alignment from PAGE_SIZE through 1 MiB. Data must start after
the rounded text end, and end no higher than `0x01000000`. This small synthetic
image window is a static test constraint, not general IRIX address-space policy.
File-backed data must start after the rounded text file extent. All file
extents are bounded by the actual file and the native signed 32-bit offset
range before mapping; overlapping pages, wrapping ranges, and extra segment
types are rejected.

Current NetBSD ELF VM commands provide private file-backed data, zero-fill in
the partial final file page, and whole BSS pages. The companion suite checks
initialized bytes, BSS including a nonzero file sentinel after data, writable
data, immutable executable files, fresh contents after repeated execs, and
faults on text writes and unmapped pages. Its permission checks do not establish
hardware-enforced non-executable data. Partial segment pages retain the native
page-granularity mapping behavior.

The note's exact 24 bytes encode namesz 5, descsz 4, type `0x49524958`, name
`Xiri\0` with zero padding, and big-endian descriptor 1. This is an experimental
opt-in convention, not historical IRIX branding. Native ELF selection retains
its existing priority; the foreign probe does not change process ABI state.
The selected o32/n32 ABI is committed in `setregs` after selection succeeds.

Direct IRIX trap numbers 1001 (`exit`), 1003 (`read`), 1004 (`write`), 1005
(`open`), 1006 (`close`), 1015 (`chmod`), 1016 (`chown`), 1017 (`break`),
1024 (`getuid`/`geteuid`), 1047 (`getgid`/`getegid`),
1056 (`sysmp`, MP_PGSIZE only), 1134 (`mmap`), 1135 (`munmap`), and 1136 (`mprotect`)
are implemented using current native operations and `sy_invoke`. Trap 1040
implements the bounded `syssgi` queries below. Trap 1000 dispatches one level of
`syscall(number, ...)` through the same checked allowlist. Other numbers and
nested indirect forms select a dedicated handler that returns IRIX
`ENOSYS=89` without posting `SIGSYS`. This is an explicit experiment policy.
The dispatcher never indexes a table with an unchecked user-supplied number.
It handles branch-delay return, kernel restart, and the normal `userret` path.

The six-word direct o32 mmap call takes its descriptor and signed 32-bit offset
from `sp+16` and `sp+20`. An indirect call uses a0 for the selector, a1..a3 for
the first three arguments, and `sp+16` onward for the remaining arguments.
Indirect mmap therefore obtains flags/fd/offset at sp+16/20/24. The dispatcher
checks the entire spill range for arithmetic overflow before `copyin` and
translates failures to foreign `EFAULT`. The wrapper expands the offset into
native `off_t` and initializes the native argument padding.

## Static interface subset

- Argument setup uses current `copyargs` and `ps_strings` handling, with a
  16-byte-aligned first argument string and an explicit static `AT_NULL` pair.
  The o32 stack remains aligned to its native eight-byte requirement. The
  separate dynamic auxv contract is described below. Native `setregs` supplies
  the entry PC, t9, and stack; this has only been observed with the selected libc.
- Open accepts IRIX access modes 0/1/2, NDELAY `0x4`, APPEND `0x8`, NONBLOCK
  `0x80`, CREAT `0x100`, TRUNC `0x200`, EXCL `0x400`, and NOCTTY `0x800`, translating them to
  native flags. Access mode 3 or other flag bits return `EINVAL`. Current NetBSD
  emulation-root lookup uses `/emul/irix`, with its normal native-path fallback.
  This is not a chroot. Native mode/umask and descriptor behavior are used;
  the bounded PTY adaptation is described below.
- Mmap supports positive-length private non-fixed mappings with address
  hints below VM_MAXUSER_ADDRESS, page-aligned nonnegative 32-bit file offsets, and basic R/W/X protection
  bits. `/dev/zero` supplies zero-filled memory through the normal host device
  mapping path. IRIX's `0x1000` means SGI_ANYADDR, so it is rejected and never
  passed through as native MAP_ANON. Native non-fixed placement can round,
  clamp, or fall back from a hint; it never replaces occupied mappings.
  Shared/fixed mappings, autogrow, IRIX reserved-range placement policy, and
  other IRIX flags are not provided.
- Munmap/mprotect require page-aligned addresses and positive signed 32-bit
  lengths; mprotect accepts only basic R/W/X bits. Native VM operations supply
  the actual protections, copy-on-write, bounds checks, and cleanup. This subset
  does not implement IRIX process-sharing or PRDA semantics.

These definitions follow the pre-removal `syscalls.master`, `irix_types.h`,
`irix_exec_elf32.c`, `irix_mman.{c,h}`, `irix_fcntl.c`, and `svr4_fcntl.h` at
`5aca2679d78276864d2980a08314887b2058fb2c`. Unsupported combinations fail explicitly;
this is not a claim that all original IRIX errors or edge cases match.

`irix_errno.h` retains the historical NetBSD definitions and license from
revision `5aca2679d78276864d2980a08314887b2058fb2c`. The translation table uses
symbolic native indices instead of the old positional mapping. Host errors
without a mapping return IRIX `EIO`, never zero. This does not qualify the
semantics of other IRIX calls. Default native signal termination is retained;
there is no interface for installing foreign handlers. A defensive sendsig
hook terminates rather than constructing an unqualified foreign signal frame.
Core dumps, if enabled, use NetBSD's ELF core implementation.

The source baseline is `a852b4a03800c32a127640b784fcc9fc94159d12`. Kernel
configurations, assembly fixtures, direct-exec runner, native regression checks,
and CI/ordinary IRIS comparison live in the companion
[Xiri repository](https://github.com/salvogendut/xiri), under `lab/irix-o32` and
`scripts/probe-irix-experiment.py`. Build the unmodified baseline first and keep
its kernel and tool/object paths separate from the qualified NetBSD 11.0 lab.

The data/BSS extension is developed on `xiri/irix-o32-segments` from the
argument/file/memory implementation, `c9ab9ccc062650870e17006571c93e665e2133d9`.
Its companion harness uses `--suite segments` and a version 3 fixture manifest.
The earlier version 1/minimal and version 2/basics suites remain available.

## Bounded interpreter experiment

Branch `xiri/irix-o32-runtime` extends the segment commit
`6a162a938061d16a60842fd9bb31d69e546d66dc`. A distinct dynamic probe accepts
ELF32/MSB/System V MIPS II or III executables with exact flags `0x10000005`
or `0x20000005` and an exact `/lib/libc.so.1` or `/usr/lib/libc.so.1` interpreter
name. These combined traits identify the intended IRIX subset; they do not
authenticate a file's origin. n32, arbitrary interpreter paths, and static
unbranded files remain rejected.

Both executable and interpreter must have two ordered, page-separated loads:
RX text at file offset zero and RW data/BSS. Each is bounded to 16 MiB within
`0x00400000..0x40000000`, with page-aligned address/offset, power-of-two alignment
from PAGE_SIZE to 1 MiB, congruent address/offset, valid file extents, and an
aligned entry inside file-backed text. Headers immediately follow the ELF
header, with at most 16 entries. PHDR, INTERP, and DYNAMIC metadata must point
into corresponding file-backed bytes; duplicates and unsupported segment types
are rejected. MIPS OPTIONS, REGINFO, and RTPROC metadata are permitted but are
not interpreted by the kernel. RTPROC need not be mapped.

The interpreter additionally requires ET_DYN and exact flags `0x10000003` or
`0x20000003`; it cannot have another interpreter or overlap the executable with
its reserved span. Validation uses the interpreter vnode, marks it as text,
and follows current exec ownership/cleanup. The native mapper still performs
its permission and mount checks. Self-interpreter vnode recursion is rejected.
`ELF32_LINK_ADDR` preserves libc's linked address and bootstrap GOT. Native VM
commands supply private data and BSS zero-fill. No relocator is implemented in
the kernel.

Dynamic copyargs supplies PHDR, PHENT, PHNUM, ENTRY, BASE, PAGESZ, and NULL, using
the current `elf_args` ownership API. Static images still receive only NULL.
Argument strings remain 16-byte aligned and the o32 stack eight-byte aligned.
The companion synthetic interpreter checks every auxiliary value, initialized
data/BSS in both mappings, repeated exec, and transfer to the main entry.

An explicitly enabled `ktrace -t u` records actual trap numbers, PCs and the
first four argument registers in `irix_o32` user records. This preserves the
number of unsupported calls routed through table slot zero; no new syscall
semantics are added. Untraced execution emits no records.

The initial runtime branch lets IRIX 6.5.22m asa and matching libc pass exec and
enter libc's bootstrap, stopping at `syssgi(SGI_SYSCONF, _SC_CAP)`. The query
extension moved the observed boundary to `SGI_ELFMAP`. The mapping extension
below enters rld. The dispatch extension subsequently runs asa's filter.

## Runtime query subset

Branch `xiri/irix-o32-queries` extends runtime commit
`64915ea0900cd81e3bc2577504c709fb33051854`. Its trap 1040 query subset is:

- `SGI_SYSCONF` (22), `_SC_PAGESIZE` (11): returns the native page size.
- `SGI_SYSCONF`, `_SC_CAP` (29): returns `CAP_SYS_DISABLED` (0), the IRIX-defined
  traditional superuser model. No IRIX capability enforcement is implemented;
  every operation retains current NetBSD credentials and authorization checks.
  Other sysconf names return EINVAL, rather than invented values.
- `SGI_PROC_ATTR_GET` (85), `SGI_CAP_PROCESS`: copies three zero 64-bit masks,
  exactly 24 bytes, describing effective/permitted/inheritable IRIX capability
  sets. It grants no privileges. Null name or output pointers return EINVAL;
  non-null bad pointers use checked copyinstr/copyout and return EFAULT.
  Names are bounded to 80 bytes including NUL, matching the supplied IRIX kernel.
  Overlong names return ENAMETOOLONG; other names return ENOATTR (IRIX 1009).

Other syssgi requests, including setters, retain the explicit ENOSYS policy;
ELFMAP is the separate bounded addition below. Foreign credential-changing
syscalls also remain unsupported. The supplied IRIX kernel instead
returns EINVAL for an unknown request. That difference is intentional and
covered by the paired probe. The first four argument registers suffice for
these implemented operations; later stack arguments are not fetched.

Trap 1024 returns native real uid in v0 and effective uid in v1; 1047 does the
same for gids. The native `sys_getuid_with_euid`/`sys_getgid_with_egid` operations
provide both values. The companion native parent tests ordinary and differing
real/effective credentials without adding foreign identity-changing syscalls.

Original IRIX 6.5.22m reports capability mode 1 on the supplied installation,
but zero process capability masks for both root and uid/gid 60001. Its query
layout, guarded copyout, errno values, name-length boundary, and identity
returns are measured by the same original static probe used on Xiri. The mode
0 advertisement on Xiri is a deliberate description of its smaller model,
supported by the supplied capability header and historical NetBSD definition;
it is not a claim to reproduce the reference's enabled capability subsystem.

At the query checkpoint, unmodified asa/libc pass the startup queries, open
`/lib/rld` through the emulation root, read its 512-byte ELF header area, and request
`syssgi(SGI_ELFMAP, fd, phdrs, 2)`. That checkpoint leaves the operation
unsupported, producing libc's mapping diagnostic and exit 239. The extension
below advances this boundary without patching vendor files.

## Bounded SGI_ELFMAP

Branch `xiri/irix-o32-elfmap` extends query commit
`dc08d65a8e7b3e6cdbd7ca978a200b6f50a42ad5`. Request 68 accepts exactly two
ELF32 program headers, copied once into a fixed-size kernel array. It returns
the actual first load address. The original checkpoint used only linked
addresses; branch `xiri/irix-elfmap-relocation` adds collision relocation. It
never replaces existing mappings or inspects an ELF header in the file: the caller supplies
the load descriptions, as in the original interface.

The subset requires ordered PT_LOAD headers, RX text at file offset zero
without BSS, then RW data with optional BSS. Each file-backed segment
is at most 16 MiB. The RW mapping including zero fill can occupy up to
48 MiB. The 32 MiB virtual span allowance increases only by whole pages
of RW zero fill, up to 32 MiB extra. The kernel still charges the mapped
pages against RLIMIT_AS. This admits IRIX 6.5.30 Performer 3.2, whose
`libpf.so.9` RW segment has file size `0x201000` and memory size
`0x2207229`. The old `elfmap-oversized` fixture (16 MiB plus one byte,
only four bytes file-backed) now describes a valid mapping.

Preferred library addresses may
use `0x00400000..0x80000000` (the 32-bit user range), with checked segment
ends. This admits freeware libraries such as GTK 1.2 around `0x60000000`.
Collision relocation still searches only `0x04000000..0x40000000`; existing
mappings, including the native compat stack reservation, are preserved.
Addresses/offsets are page-aligned; ELF alignment is a power of two from one
page through 1 MiB with congruent address/offset. File/virtual ranges cannot
overlap, wrap, or exceed the file or signed 32-bit file-offset range. Physical
addresses are ignored. Gaps remain unmapped. Other layouts return ENOEXEC;
other counts return EINVAL, and invalid header pointers return EFAULT.

The descriptor must be readable (otherwise EBADF) and refer to a regular
vnode (otherwise EINVAL). Current credentials must pass VEXEC, the mount must
allow execution, and vn_marktext must reject active writers. File size is
rechecked after marking text. File-backed mappings use the native VOP_MMAP
and exec VM helpers; PaX protection checks remain active. An address-space
limit check precedes mapping. Shared vmspaces, multiple LWPs, and future-wired
maps are explicitly unsupported; this personality has no calls creating them.

Full file pages use private paged-vnode mappings. A partial RW page is first
allocated as zero-filled memory, then read with exactly p_filesz's remaining
bytes; nonzero bytes following p_filesz cannot enter BSS. Whole BSS pages use
the native zero-fill helper. At most four VM commands are needed. Each fixed
insertion refuses overlap without removing an existing entry. The rollback
journal includes a partial page before its read can fail, and unmaps only
ranges successfully created by this request. The single, unshared vmspace
requirement prevents another user thread from replacing journaled mappings.
This provides all-or-nothing completion for the supported process model, not
a general multithreaded mapping transaction.

Before insertion, the relocation extension checks each rounded load range
under the VM map read lock. An occupant solely in the inter-segment gap does
not force a move. On collision it searches whole-layout gaps from 0x04000000
upward, bounded by 0x40000000, preserving the first address's residue modulo
the largest segment alignment. Only the kernel-local header addresses change;
the returned first load address lets the runtime relocate its own objects.
This is placement of segments, not a kernel ELF symbol relocator. An exhausted
search returns ENOMEM. Other insertion failures keep their errors and roll
back owned mappings without retrying elsewhere.

The companion tests exercise executable code, initialized bytes, partial and
whole BSS, pure BSS, private writes and fresh contents after unmap/remap, text
and gap faults, two rollback stages with preserved old data and a successful
retry, descriptor kinds/access modes, non-executable files/mounts, and malformed
bounds/alignment/counts. Original IRIX observations are pinned separately;
its wider layout acceptance and error policy are not advertised as implemented.
In particular, the reference accepts the tested non-executable file, read/write
descriptor, and /dev/zero descriptor. This subset deliberately retains native
execution/text-write checks and rejects device mappings. Its ENOEXEC/EINVAL
results for unsupported layouts/descriptors need not match IRIX's errors.

At the mapping checkpoint, unmodified asa's libc maps the supplied rld at
`0x0fb60000` (RX) and `0x0fbd8000` (RW/BSS), and transfers control into it.
Rld calls the then-unsupported
indirect `syscall(1056, MP_PGSIZE)` (sysmp request 14). Its unchecked -1 page
size contaminates allocation arithmetic: after a successful initial /dev/zero
mmap, it requests a zero-length mapping with a non-null hint, which the current
mmap subset rejects. It prints `rld_sbrk: Can't map /dev/zero -- probably not
enough virtual memory` and exits 1. This diagnostic does not establish host
memory exhaustion. The extension below resolves that measured boundary.

## Indirect calls and asa execution

Branch `xiri/irix-o32-dispatch` extends mapping commit
`755afd768ae96bfde4a52705f1afe0fe1889d068`. Indirect selectors use the same
explicit switch as direct traps, without unchecked subtraction or indexing.
Unsupported selectors consume no arguments and never read the stack. Known
calls copy only the implemented argument words; saved trap number, original
argument registers, restart PC, and branch-delay handling remain intact.
This does not add `__syscall`, recursive dispatch, or 64-bit argument forms.

The `sysmp` dispatcher (1056) marshals five IRIX argument words, including
checked o32 stack spills. It supports page size, CPU counts and the system
activity and real-memory queries used by xosview. `MPSA_SINFO` exports
cumulative user, kernel, interrupt and idle time in IRIX 100 Hz units.
`MPSA_RMINFO` exports native page counts for physical, free, available,
swap-backed and file-cache memory. Activity fields without a native mapping
are zero. The per-CPU query accepts the CPU record. The two 32-bit ABIs
share the same layouts. `SGI_INVENT` exposes main memory in MiB and the
attached LUN-zero SCSI `cd0`, including its bus, target and removable flag.
When a native HAL2 attaches an audio device, its register revision supplies
the state of the IRIX `INV_AUDIO/INV_AUDIO_A2` record. SGI Media Recorder
uses this record to enable the sound port when playing saved movies.

The optical record is available with an empty tray. IRIX `DS_ENTER` accepts
flat read buffers on a readable native CD descriptor. It translates the
CD player's inquiry, TOC, subchannel, seek and digital sector reads through
the native SCSI driver. Data-out and unsupported commands fail.

Media Recorder reads its own scheduling priority using
`sysmp(MP_SCHED, GETNDPRI, 0)`. The query returns 0 for the native
time-sharing class or 39 for the supported round-robin class.

CD Player's playback worker requests nondegrading priority 39 with
`sysmp(MP_SCHED, NDPRI, 0, 39)`. This maps to NetBSD's lowest round-robin
priority (`SCHED_RR`, 0). The worker inherits the scheduling class of its
parent. Root can grant that class to a specific open player before Play
with `schedctl -C SCHED_RR -P 0 -p PID`. Changing scheduling class follows
NetBSD's ordinary authorization rules.

Native non-fixed mmap now accepts the supplied user-space hint
while preserving all previous flag, length, protection and offset checks.

With unchanged IRIX 6.5.22m asa/libc/rld, the page-size query now returns 4096
and rld maps 0x6000 bytes of /dev/zero using hint 0x0fbda000. Startup reaches
the filter, which reads stdin, writes the expected output and exits zero as
root and as an ordinary native user. No vendor file is patched. Optional
syssgi RXEV_GET/USE_FP_BCOPY/TOSSTSAVE, terminal ioctl and prctl calls remain
unsupported; the tested non-terminal filter path tolerates those errors.
This qualifies that application path, not general dynamic linking or terminal
semantics. The companion suite retains all mapping/query/static regressions,
adds paired direct/indirect probes and asa carriage-control inputs, and checks
ordinary/effective credentials through indirect identity calls. Static
regression version 4 updates the two former indirect/hint rejection cases;
earlier fixture contracts remain separately reproducible.

General static recognition, wider ELF layouts, further runtime syscalls,
n64, PRDA, process sharing, caught signals, and the original desktop remain
separate work. No vendor IRIX files are included.


## LP64 and n32 extension

Branch `xiri/irix-lp64` builds on the separately qualified LP64 firmware bridge
and native ABI baseline. The historical option and emulation name remain
`COMPAT_IRIX_O32` and `irix_o32`; the implementation now selects o32 or n32
per accepted ELF image. LP64 also requires the native `compat_netbsd32` module.
The existing 32-bit kernel route remains available.

All implemented foreign argument types are explicitly 32-bit. Pointers are
sign-extended from 32 bits, sizes are widened as unsigned values, and file
offsets retain the supported signed 32-bit form. o32 stack spills are copied
as 32-bit words before expansion into native register slots. n32 takes up to
eight arguments from registers, or seven after the indirect selector. No
current call needs a spilled n32 argument. Full-width saved registers survive
traps, and current 32-bit returns are sign-extended. This does not implement
IRIX calls with 64-bit arguments or returns.

LP64 uses netbsd32 address placement and argument copying, 32-bit argc/argv/
envp/auxv, and the native ABI-specific register/FPR setup. `ELFSIZE=32` is
explicit: exec_elf32 supplies a 20-byte elf_args even to an LP64 personality.
Compile-time assertions guard that layout and the eight-byte auxiliary pair.
Without that definition, native-width fields corrupt the dynamic auxiliary
vector. Original synthetic interpreters check every auxiliary entry, stack
layout, initialized data, and BSS before entering the main program.

Dynamic n32 recognition requires MIPS III, flags 0x20000024 for the executable
and 0x20000022 for libc, and `/lib32/libc.so.1` or `/usr/lib32/libc.so.1`.
Executable/interpreter ABIs must match. The bounded two-load linked-address
policy is otherwise shared with o32. Every load must meet the running kernel's
page alignment; the qualified LP64 kernel uses 8192-byte pages. Four-KiB-only
layouts are rejected. This is not a general IRIX 4-KiB page emulation layer.

`break` (1017) uses native obreak with an explicit 32-bit user bound and a
lower bound at vm_daddr, preventing page-rounding overflow and vm_dsize
underflow. Native RLIMIT_DATA, collision checks, zero-filled private memory,
and page-granular shrinking apply. Successful returns are explicitly zero.
No IRIX executable-heap or shared-process semantics are promised. The Xiri
companion lab adds original growth/shrink, zero-fill, inaccessible released
page, collision and invalid-range fixtures for both ABIs and call forms.


### Experimental select (1100)

Both o32 and n32 decode five 32-bit arguments, including the o32 direct and
indirect stack spill positions. The timeout consists of two signed 32-bit
fields (seconds, microseconds). It is copied and validated first, is allowed
at an unaligned address, and is never written back. Negative seconds or
microseconds, or microseconds >= 1000000, return EINVAL.

The measured IRIX behavior treats negative nfds as zero. This subset caps
positive nfds at 1024 before computing mask sizes. Three aligned arrays of
32-bit mask words are copied into owned storage, then selcommon_kern uses the
native select scan/wait and notification machinery. The adapter counts the
union of the three ready sets, so a descriptor ready for both reading and
writing counts once. Bits above nfds in the final word are preserved. Results
are copied back in read/write/exception order; a fault in one set does not
prevent later sets from being updated before EFAULT is returned. Aliased user sets cannot affect the already computed distinct-fd count.

Two explicit scope differences remain: nfds > 1024 returns EINVAL, and a
selected invalid descriptor within the requested range returns EBADF even
when the original IRIX allocation-dependent scan truncates the range and
ignores that bit. No assumption about IRIX's internal fd-table capacity is
encoded in the native table allocator. Signal delivery and concurrent fd/set
mutation are outside this qualification. Xiri's irix-select lab contains the
paired guarded records, timeout and delayed TCP readiness probes, and native
and vendor controls. Toolchest still needs version-2 xstat for its menu check.


### Experimental SIOCNREAD (1054, 0x4004730a)

The ioctl adapter decodes three explicit 32-bit arguments. Its SIOCNREAD path
supports IPv4 TCP and local stream sockets. Connected local streams return
0, 3, 2 and 0 queued bytes across write and partial-read controls on both
IRIX releases, followed by ECONNRESET after draining EOF. It keeps a native file reference and uses
a kernel-owned integer with native FIONREAD under the socket lock. Exactly
four bytes are copied out after releasing the socket lock. Counts are snapshots;
the query never consumes queued data or changes nonblocking mode.

Paired original IRIX probes establish zero for empty/unconnected streams,
queued-byte counts before and after partial reads, and ECONNRESET for drained
EOF. Descriptor and EOF errors precede output-pointer validation. Unaligned
output is accepted; page-crossing faults retain the copied accessible prefix.
Regular files/directories reject this socket selector with ENOTTY; FIFO and
/dev/null reject it with EINVAL. No socket ioctl is forwarded to a device.

IRIX FIONREAD (0x4004667f) uses the same explicit socket translation.
The SGI video client uses it to read frame notifications from its local
stream. The original TCP probe also accepts this selector. Datagrams,
listening sockets, urgent data, resets, concurrent changes and large
queue counts remain outside this qualification. The companion irix-siocnread lab
holds the original synthetic fixtures and reviewed observations.

### Experimental PTY allocation

Open and F_SETFL accept IRIX O_NDELAY (4), canonicalized to native O_NONBLOCK.
F_GETFL reports 0x80, including when the original call used only the legacy
bit. This intentionally does not reproduce IRIX's distinct legacy empty-read
semantics. Open also translates O_NOCTTY (0x800). chmod (1015) and chown (1016)
decode explicit 32-bit arguments, then use native vnode/credential checks and
emulation-root pathname lookup; no privilege bypass is supplied. Native chown
rejects unprivileged file giveaways that the supplied IRIX installation
permits, leaving ownership unchanged on EPERM.

Only actual native PTY character devices with minor below 400 receive IRIX
master/slave majors 14/15 in st_rdev. Filesystem IDs and other devices retain
their prior encoding, and native ownership/mode stay authoritative. The
companion lab provisions a native ptm clone node, ptyfs with group 0/mode 0600,
a nullfs view inside /emul/irix/dev/pts, and the first 400 IRIX q/r aliases.
Native clone allocation grants the slave to the real UID. This disposable
configuration is not a production session/device-namespace installer.

ioctl I_STR (0x5308) accepts only the four-word request {0x5002, 0, 0, 0}
emitted by original libc's UNLKPT helper, on an actual native PTY master.
Descriptor validation precedes the 16-byte copyin: an absent descriptor gives
EBADF, another descriptor type ENOTTY, and bad request storage EFAULT. Other
inner commands or fields give ENOSYS. No foreign ioctl encoding is forwarded
to a device. NetBSD has no corresponding slave-lock state; this validated
unlock is a no-op and never changes ownership or permissions.

Original libc can allocate a master and open its slave under root and an
ordinary UID. Its next terminal-attribute ioctl (0x54d5) remains ENOSYS;
original xwsh reached unsupported fork at that PTY checkpoint; the process
subset below advances it through child slave opening to unsupported execve. General
STREAMS, higher PTY banks, concurrent lifecycle, IRIX slave-lock isolation,
termios, signals, shell execution and interactive winterm are not qualified.


### Experimental process subset (1002, 1020, 1164, 1170)

The process checkpoint adds native fork and the getpid/getppid register pair,
explicit 16-byte signal-mask marshalling, and positive-P_PID exit waits.
Traditional IRIX signals 1–31 map to native numbers; native-only inherited
mask bits survive replacement. Unsupported checkpoint/realtime bits are
ignored/reported zero. Input copy precedes operation validation; old-mask
copyout follows mutation. NULL input ignores the operation code. How 256
uses the mapped low-word subset.

Wait accepts WEXITED with optional WNOHANG/WNOWAIT. Unsupported selectors,
options and non-NULL rusage fail before consuming a child. NULL info is EINVAL;
unmapped ranges fault before waiting, whereas read-only mapped output can
fault after the native wait consumes the child. Concurrent map changes can
still cause a later copyout fault. The owned 128-byte info buffer has zero
padding/accounting. Reaping an ordinary exited child returns its encoded
status in the second register; no-event/nowait preserves that register.

The paired tests cover fork register returns, PID/identity relationships,
COW data, shared file offsets, actual KERN_PROC2 signal masks, positive-child
exit/nohang/nowait and copy faults under both ABIs. Signal delivery/handlers,
signal-caused child deaths, accounting, stopped/continued children, other wait
selectors, exec/session/descriptor setup and interactive terminal behavior
remain unqualified. See xiri's lab/irix-process and 2026-11-01 process report.


### Experimental shell handoff (1041, 1059, 1063, syssgi 20/109)

The shell branch adds native descriptor duplication and session creation.
SGI_FDHI reads the native descriptor high-water mark under fd_lock and returns
one beyond the highest open descriptor, including holes below that descriptor.
The only admitted ulimit selector is 4, returning the native soft descriptor
limit clamped to INT32_MAX; unsupported selectors return EINVAL.

Exec fetches each argument/environment element as a signed four-byte pointer
for both o32 and n32. Misaligned vectors fault with EFAULT, as measured on
IRIX 6.5.22m. Native execve1 owns pathname lookup, permissions, argument limits,
loading, signal-state reset and the final personality transition. NULL argv
retains native EINVAL; the reference /bin/sh terminates with status 139 for
that input. NULL environment is admitted. This is not a general qualification
of foreign-to-foreign or script exec, native n64 targets, set-ID transitions,
concurrent argument mutation, or caught-signal delivery.

Xiri's lab/irix-shell uses an explicit native helper after the handoff to
reopen the verified native PTY before acquiring its controlling terminal,
set its foreground group and 80x24 size, and exec
native /bin/sh. Foreign termios, window-size changes and signal handlers are
still separate work. Test cleanup reserves an otherwise unused UID in a fresh
guest and drops all privilege before launching descendants, allowing it to
clean up session children that outlive the original winterm launcher.

The native reopen avoids an observed layer_revoke/vrelel panic when shell
teardown revokes a controlling terminal through the nullfs compatibility view.
This is an explicit native-session integration policy; general layered-tty
revoke behavior remains open. Original xwsh and the unchanged winterm launcher
now execute native /bin/sh and accept XTest keyboard commands in the Xiri lab.
See xiri's 2026-11-01 shell report for the accepted runs and limitations.

### Experimental 4 KiB ELF data boundaries

The `xiri/irix-elfmap-subpage` branch admits a data PT_LOAD with a 4 KiB
boundary when its file and virtual offsets agree within a native page. This
covers original 4Dwm's libimdUtil and libXpm on the 8 KiB LP64 kernel. Code
segments retain the previous native-page restrictions. Code and data virtual
pages must be disjoint; overlapping logical file segments remain rejected.

Only an owned header copy is normalized. For nonempty data, mapping starts
at the preceding native file-page boundary and includes those prefix bytes.
For pure BSS, the prefix is zero-filled. A shared backing file page can appear
in separate RX and private RW mappings; native COW keeps writes to the data
alias from changing code or the file. Accounting, collision selection and
rollback use the full normalized native-page ranges. The returned code base
and common relocation displacement retain their previous contract, and the
caller's original headers are unchanged.

The paired synthetic fixtures in xiri's lab/irix-elfmap-subpage distinguish
IRIX's 4 KiB page behavior from native padding and rejection policy. They
retain all prior relocation inputs and add data/prefix/BSS, file-page COW,
collision, protection, limit and invalid-layout checks. This is a bounded
extension, not arbitrary ELF segment layout support.

### Experimental private fixed/local mappings (1134)

The mmap wrapper now accepts IRIX PRIVATE with optional FIXED and LOCAL
(0x2, 0x10 and 0x80), converting only the supported flags. Fixed ranges must
fit the foreign user address space and native page alignment. Native mmap
owns descriptor access checks, protections, page rounding, COW and replacement.
Shared mappings, AUTOGROW, AUTORESRV, ANYADDR and unknown bits remain EINVAL;
0x1000 must never be confused with native MAP_ANON. File offsets remain signed
32-bit values aligned to the native page size.

LOCAL isolates mappings from sproc share groups on IRIX. This implementation
accepts it only with one LWP and an unshared vmspace, and still cannot create
such a group. Ordinary private-map semantics apply within that supported scope.

Original libGL explicitly maps the page containing address 0x1000 for dispatch
data. With 8 KiB pages it requests address zero and length 4096; data at 0x1050
is covered by native rounding. After accepting a validated IRIX ELF image, its
exec probe supplies VM_MIN_ADDRESS instead of the native page-zero guard.
Only the foreign exec package changes: native exec retains exec_vm_minaddr,
and vm.user_va0_disable is not changed globally. Xiri's lab/irix-mmap-local
checks native zero-map rejection both directly and after o32/n32-to-native exec,
under both test identities, before and after the foreign mmap matrix.

The paired original fixtures measure fixed placement, complete rounded-page
payloads, replacement and adjacent mappings, invalid-descriptor preservation,
private file COW, read-only faults and explicit unsupported-input policy.
See the companion lab for reference records, exact kernel pins and results.

### Experimental measured PRDA and fork lifecycle

The validated foreign exec maps a private zero-filled native page at 0x200000.
An explicit uint32 prefix at offset 0xe00 supplies PID, two zero words, measured
initial FP flags (o32 0, n32 4), and native CPU PRId. Xiri's paired IRIX 6.5.22m
records establish these values; the configured R4400 reports 0x440. The older
historical initialization of PRId as PID is not used.

Ordinary fork inherits the page through COW. A child-return callback updates
only the child's PID before native child_return, preserving user data and the
parent's page. Fork rejects absent/read-only PID storage with EFAULT before
child creation; a later copyout failure terminates the child with SIGSEGV.
This damaged-PRDA behavior is native policy. Exec resets the area, and native
exec removes it. Native page-zero guards remain unchanged.

The lab/irix-prda fixtures in Xiri qualify initial state, private user writes,
fork parent/child identity and COW, exec reset, and traditional signal masks.
The LP64 native page's extra half is verified zero. Native controls check PRDA
absence directly and after foreign-to-native exec. All 80 executions/180
records, 20 damaged-state cases and 94 other controls pass across LP64 CI,
LP64 ordinary and o32 CI. Share groups, threads, scheduling hints, user-managed
PRDA signal holds and general FP control remain outside this subset.

On this PRDA kernel, Xiri's original 4Dwm now passes reparenting, pointer focus,
key delivery and dragging on native Xvfb in CI and ordinary IRIS execution.
Combined sessions run Toolchest and a native shell in original winterm/xwsh.
The original resources must be readable, and SG_manageSession/SG_autoSave
are explicitly disabled. Saved-state file operations, the unexpected Trusted
Path panel, startup repeatability and complete desktop services remain open.
See Xiri's 2026-11-01 4Dwm report, including retained failed startup attempts.

### Measured resource-limit queries and executable data alignment

Trap 1148 (`getrlimit`) and 1075 (`getrlimit64`) translate IRIX selectors
0 through 8 to native CPU, FSIZE, DATA, STACK, CORE, NOFILE, AS, RSS and NTHR
limits. The selector is validated before user storage is touched. Invalid
selectors return EINVAL; invalid or read-only output storage returns EFAULT.
Unaligned writable storage is accepted. The native process limits are read
under the process lock and copied through explicit fixed-width arrays.

The original IRIX measurements establish an ABI-dependent layout: ordinary
o32 getrlimit returns two 32-bit fields, while n32 getrlimit and either ABI's
getrlimit64 return two 64-bit fields. Infinity is 0x7fffffff or
0x7fffffffffffffff respectively. Finite o32 values above INT32_MAX remain
unsigned values; those above UINT32_MAX saturate to UINT32_MAX, distinct from
infinity. Soft and hard fields are converted independently. Fork and exec use
the existing native limit inheritance; no new emulation-private limit state
is introduced.

PTHREAD reports native NTHR policy, not a fixed successful placeholder. Its
native accounting rules are not a claim of full IRIX thread equivalence.
Foreign setrlimit calls, pthread creation and synchronization remain outside
this query subset. Native controls set distinct soft/hard descriptor, thread
and large file-size limits before foreign exec to verify actual translation.
See Xiri's lab/irix-rlimit and paired original/NetBSD records.

The bounded runtime executable validator additionally accepts a declared
4 KiB alignment for its RW data segment, as used by original bgicons. Both
virtual address and file offset must still satisfy the native page mask.
Text and interpreter minimum alignment, size/protection/overlap checks,
metadata validation and native VM mapping remain unchanged. Synthetic cases
exercise initialized data and BSS, half-page rejection, invalid alignments,
permissions and the previous loader matrix. This is separate from SGI_ELFMAP's
existing subpage library support.

The paired qualification passes 1,168 original-IRIX records, 4,760 NetBSD
records across LP64 CI/ordinary and o32 CI, 280 loader executions and 24
native/vendor controls. The application follow-up now executes bgicons and
successfully queries PTHREAD in all four file/icon launches. The next observed
failure is mmap with flags 0x102 (PRIVATE|AUTORESRV), returning EINVAL before
libpthread's table-allocation panic. AUTORESRV and general pthread behavior
were still unsupported at that checkpoint; see Xiri's 2026-11-01 resource-limit
and desktop-startup-fixes reports for the exact pins, trace evidence and
interaction limitations.

### Private AUTORESRV mappings

The private mmap subset accepts IRIX MAP_AUTORESRV (0x100), optionally with
FIXED and LOCAL. It requests deferred swap reservation. UVM already creates
private mappings with demand allocation/COW and does not reserve swap for the
whole mapping at mmap time, so no extra native flag is needed. Native
MAP_NORESERVE is unimplemented; passing it would not supply an additional
reservation policy. This adapter continues to translate the accepted flags
explicitly rather than passing their foreign bit values through.

Descriptor access modes, protections, native page alignment, address ranges,
resource limits and fixed replacement remain native mmap responsibilities.
LOCAL still requires one LWP and an unshared vmspace. Shared mappings,
AUTOGROW, ANYADDR and unknown bits remain unsupported. This does not reproduce
IRIX logical-swap accounting, swap-exhaustion SIGBUS behavior or mlock effects;
native memory-pressure policy applies.

Paired fixtures exercise the original pthread table request (1.375 MiB,
READ|WRITE, PRIVATE|AUTORESRV, O_RDWR /dev/zero), regular-file privacy, fixed
replacement, descriptor lifetime/access errors, protection faults and changes,
and private fork inheritance. The prior fixed/local cases and native page-zero
controls remain part of the new matrix. Qualification passes 464 original-IRIX
records, 1,160 native mapping cases, 30 native/vendor/cleanup controls and 32
native page-zero controls. See Xiri's lab/irix-mmap-autoresrv.

Original bgicons, fm and Icon Catalog now pass table allocation and its
following fixed mapping. Their next observed failure is trap 1130,
prctl(PR_INIT_THREADS=20), returning IRIX ENOSYS before libpthread's
INIT_THREADS panic. General pthread initialization and creation remain open.


### Measured first-pthread initialization

PR_INIT_THREADS (prctl option20) now initializes the measured PRDA signal hold
for one native LWP and an unshared vmspace. It copies the effective traditional
signal mask to the second word at 0x200e70 and ORs bit0 at 0x200e6c, preserving
other PRDA data and flags. Per-process emulation data activates the hold;
forging or clearing its user validity bit does not change that kernel state.
Repeated initialization succeeds without resetting the hold. Fork inherits the
effective mask and user bytes but starts the child uninitialized with its
validity bit clear and its own PID. Exec resets the foreign state; native exec
removes the PRDA mapping and frees emulation data.

The adapter imports user holds before foreign syscalls, traps and pending
signal delivery, and exports the mask after supported sigprocmask changes.
The new optional emul.e_sigmask callback runs from lwp_userret in current-LWP
context, without process/LWP locks held. It handles direct PRDA writes followed
by asynchronous delivery without another syscall. Native-only mask bits are
preserved; native signal machinery keeps SIGKILL/SIGSTOP unmaskable. This
callback is another core dependency to resolve for the desired compat_linux-
style loadable module, alongside the existing select helper.

Code revision a9e715bb082a755881799234dfdb54abca5a04c1 passes 260 native
executions / 860 records against 104 original-IRIX executions / 344 records,
32 asynchronous-signal controls, 12 initialized foreign-to-native exec
controls, and the retained native/vendor/cleanup, page-zero and damaged-PRDA
checks. LP64 CI/ordinary and o32 CI kernels are covered. The additional native
exec checks verify inherited SIGUSR1/SIGINFO/SIGRTMIN holds, PRDA removal and
native fork/wait. See Xiri lab/irix-init-threads and its 2026-11-01 reports.

Traditional foreign signals1..31 are the supported mapping. Realtime delivery,
foreign handlers and general pthread semantics remain open.
PR_GETNSHARE/PR_GETSHMASK remain ENOSYS. NetBSD's PRDA protection policy is
explicit: initialization on read-only/inaccessible memory returns EFAULT even
where IRIX succeeds; the kernel does not bypass UVM protections. An unreadable
active hold terminates with SIGSEGV.

Original bgicons, fm and Icon Catalog now pass initialization and reach
session-directory setup. mkdir returns ENOSYS; Icon Catalog displays a fatal
Desktop session-directory dialog. fm also encounters waitsys(options=3)
returning EINVAL. No additional image assets were staged. The CI desktop
retains 4Dwm interaction and typed winterm shell execution; an ordinary run
retains a failed terminal geometry check. These are bounded observations, not
full desktop or startup-repeatability qualification.


### Directory creation

Trap1080 (mkdir) now copies a bounded foreign pathname, removes trailing
slashes after checking the original length, and calls native do_sys_mkdir.
The measured IRIX existing-file-with-trailing-slash result is EEXIST. Native
CREATE lookup retains TRYEMULROOT parent selection/fallback, effective-credential
checks, umask, filesystem authorization and ownership policy. No new core hook
is introduced; the standard VFS helper performs creation.

Source 1690de11a095134b6eee4d7f85a8b046b1a86c47 passes 3,200 native records
against 1,280 original-IRIX records, with 1,540 new directories checked using
independent native before/after find/stat snapshots and 44 native/vendor
controls. The matrix covers o32/n32, direct/indirect dispatch, five real/effective
credential combinations and umasks022/077 on LP64 CI/ordinary and o32 CI kernels.
All three guests halt cleanly. See Xiri lab/irix-mkdir and its 2026-11-01 report.

Native FFS assigns the parent directory's group; the tested original IRIX
children receive effective GID. The qualifier retains 960 explicit group-policy
records. Neither tested creation path retains special mode bits, including
under the parent configured with setgid. All other recorded fields match the
reference. Existing paths retain their native type, mode and UID/GID, and the
native shadow remains untouched when the emulation parent is selected.

This qualifies mkdir only. ACLs, supplementary groups, quota/full-filesystem
behavior, concurrent namespace changes and physical hardware remain outside
this matrix. Directory removal/rename, wider wait semantics and the complete
file/icon desktop remain separate work.


The original desktop retry now observes bgicons exit zero and Icon Catalog's
main window in both CI and ordinary modes. The original defaults name its
empty fallback page Blank; catalog page data is not staged, so emptiness alone
is not a compatibility defect. No additional image assets were added.
Generated state includes HOME/.desktop-xiri-indy and
HOME/.desktophost/xiri-indy/Icons, created under native ownership policy.

Both fm launches now exit 139 with SIGSEGV after pipe (1042) and sgikopt (1083)
return ENOSYS. This identifies the next investigation, not a proven sole crash
cause. Earlier wider-wait limitations remain unqualified. Measure original
pipe semantics, add native descriptor support and retry before assigning the
remaining fault to sgikopt or missing resources.

4Dwm input/drag checks pass in both modes; only CI also passes the native shell
handoff and typed-command marker. Ordinary mode retains TYPE_STATUS=3 with no
terminal handoff and an interrupted XWD capture (BadDrawable). Both guarded
sessions remove descendants and halt cleanly. See Xiri's
2026-11-01-irix-desktop-mkdir report and pixel-verified CI PNG. Full desktop,
repeatable startup, catalog actions and session saving remain unqualified.


### Native pipe dispatch

Trap1042 now dispatches directly to native sys_pipe with zero arguments.
The measured IRIX ABI returns the read/write endpoints in V0/V1, and the
original libc wrapper stores them in its caller's array. Native pipe1 owns
limits, rollback and file-descriptor lifetime; no new core hook is needed.

Source 039ac3ab33386392c178031ad4997b0cd86fb53c passes 220 native records
against 88 original-IRIX records, without error/descriptor normalization,
and 44 native/vendor controls. LP64 CI/ordinary and o32 CI builds cover both
foreign ABIs where supported, direct/indirect traps, UID0/UID1234, ignored
argument pointers, endpoint/descriptor flags, lowest-slot reuse, partial I/O,
nonblocking and reversed-direction errors, dup/EOF, inherited fork endpoints,
reaped exit status and EPIPE with SIGPIPE blocked. Zero/one/two-slot tests at
RLIMIT_NOFILE=32 verify atomic allocation failure and descriptor recovery.
All guests halt cleanly; every foreign execution proves process-group removal.

See Xiri lab/irix-pipe and the 2026-11-01-irix-pipe report. STREAMS interfaces,
poll translation, capacity/atomicity under contention, foreign signal handlers
and physical hardware remain outside this qualification. sgikopt behavior is
unchanged; desktop behavior is checked separately.


The pipe desktop retry renders FileManager in ordinary mode; fm -b remains
until guarded cleanup and the separate home launch exits zero. Repeated
select EINVAL remains, with usable browsing unqualified. Ordinary 4Dwm/shell
checks pass; the independent CI desktop capture times out and is retained as
an unclean diagnostic, not a seed. The isolated select tracer records missing
gettimeofday but does not reproduce EINVAL; its cause remains open.

### Original software installer and native homes

The supplied May 2004 freeware media contains four CD sets and 489 distinct
packages. The selected installation test is xmahjongg 3.6.1 through original
inst and its iconcatalogedit hooks for the Freeware page, followed by original
Software Manager. Runtime imports do not substitute for this workflow.

Original inst loads on the pipe kernel but faults before distribution reading.
A checked capture measures mmap(0, 0x100000, READ|WRITE, 0x141, 3, 0), after
opening /dev/zero read/write. Flags are SHARED|AUTOGROW|AUTORESRV, outside the
private-mapping subset at that checkpoint. After EINVAL, libinst iStringG::vprintf stores
through the failed pointer: EPC 0x043e18d4, delay-slot sb at 0x043e18d8,
register8 all ones, fault address 0xffffffff. Captured code matches the original
library. The following shared-mapping checkpoint resolves this boundary.
No vendor bytes/returns are modified and no installer success is claimed.

The native account helper now creates /usr/people/<username> homes with native
ksh and account skeletons. Native ksh writes and original asa reads the same
file; its ownership/content survive a cold boot. Original root sessions use
HOME=/; native administrator accounts are not relocated. Eight native
execution and two known-fault controls pass, and both installer test guests
halt cleanly. Graphical login persistence and catalog actions remain open.
See Xiri's 2026-11-01-irix-installer and irix-freeware reports.


### Shared mmap and AUTOGROW

The mmap adapter translates IRIX SHARED to native MAP_SHARED and holds
the descriptor reference until the map has been created. Native mmap
converts the zero character device and its aliases to anonymous memory.
These mappings have shared fork visibility, private COW and lifetime
beyond descriptor close.

For a shared regular file opened read/write, AUTOGROW tags its VM entry.
A user load or store that faults on a page wholly beyond EOF extends the
file to the end of that native page. Creation of the mapping has no effect
on file size. The module obtains a vnode reference under the map lock,
serializes growth under the vnode lock, checks the file-size limit and
filesystem permissions, and retries the VM access. The normal trap path
delivers any remaining fault. Native mmaps use the ordinary EOF policy.

IRIX 6.5.22f and 6.5.30f grow a 17-byte file to 12288 bytes on a read
or store at offset 8192 with 4096-byte pages. Unflagged mappings signal
SIGBUS. Original IRIX also provides private zero-filled pages past EOF.
The signal-mask result copy can also grow an untouched shared AUTOGROW
page. The module retries the copy outside the process lock, one page at a
time. Other kernel copies and private regular-file growth are unqualified.
IRIX msync (1137) delegates the mapped range and standard flags to native
msync. Media Recorder uses MS_INVALIDATE without an explicit sync flag.
Native zero-device access policy, page alignment, stricter invalid flags,
empty/bad-protection errors and signed 32-bit offsets remain explicit limits.
AUTORESRV does not establish IRIX logical-swap accounting/exhaustion behavior;
LOCAL still requires one LWP and an unshared vmspace.

The module registers the character driver `xiriusema`. Minor zero provides
the `/dev/usemaclone` endpoint in the emulation root. An open creates an
independent queue whose descriptor can be inherited across fork. The clone
reports its device identity, owner and mode through fstat; fchmod changes
that clone's mode. An asynchronous block queues the calling process. An
unblock wakes the oldest waiter. Poll readiness belongs to that process
and persists until it queues again. Unblocks with no waiters accumulate
credits for subsequent blocks. The count ioctl reports credits minus
waiters. Process exit, exec and descriptor close release queue state.
Open clones keep the module busy. The separate `/dev/usema` attachment
interface, synchronous operations and checkpoint/restore are unimplemented.

Xiri lab/irix-mmap-shared compares 472 original records/backing files with
1,180 native records/backing files and 44 native/vendor controls across LP64
CI/ordinary and o32 CI. Both kernel builds and all final guests pass, with
clean shutdown. Its size-snapshot lseek remains ENOSYS here; independent
native copies verify every final backing byte. Retained failed archive exports
are separate harness diagnostics, not qualified results.

At the shared-mmap checkpoint, original inst passed the former MAP_FAILED
crash. Its -H command printed
an incomplete hardware report and maps the original machfile; the distribution
dry run stopped before reading packages when trap1129 sproc returned ENOSYS.
The request uses PR_SADDR|PR_BLOCK|PR_NOLIBC (0x03000040), at libc _nsproc trap
0x0fa75038 with entry0x0fa750a8. Plain fork is not the failing call. Measure
child entry/stack, shared VM, parent release, PRDA and exec/exit cleanup before
implementing this lifecycle. Signal registration, hardware queries, time and
creat also remain observed gaps. Exit zero accompanies the fatal dry-run
message and must not be treated as installation success. Native shared-home
checks still pass with /usr/people/xiritest and original root HOME=/.
See Xiri's 2026-11-01-irix-mmap-shared and irix-installer-shared reports.


### Original sproc reference

Xiri's 2026-11-01-irix-sproc-reference checkpoint checks 112 executions and
200 records on original IRIX 6.5.22m, covering o32/n32, direct/indirect traps,
and root/UID1234. Those original measurements precede the bounded native
implementation below; they do not establish package-installation success.

With PR_SADDR|PR_BLOCK|PR_NOLIBC, explicit procblk unblock releases the parent.
PR_UNBLKONEXEC releases it on successful exec OR child exit; failed exec
leaves it blocked. Without that arrangement, child exit or successful exec
alone does not release it. Child data and parent-stack writes are visible
with SADDR, as is a newly created mapping after child exit. PRDA user storage
and a preexisting LOCAL mapping remain private copies. Descriptors remain
independent unless SFDS is requested. GETNSHARE is zero before creation, two
in the child, one in the surviving parent, and zero after child exec.

Raw child entry preserves the measured low words of s0-s3, passes the argument
in a0, clears a1-a3/v0/ra and sets v1=1. An explicit sprocsp stack enters at
its top minus 64 bytes; a1 is still zero at this raw boundary. A null-stack
4096-byte request returns EINVAL. The zero-entry watchdog case establishes
cleanup only, not an errno or signal. Full register-width and FP state,
signals, nested groups, parent death and broader map operations remain open.

The implementation therefore needs explicit share-group/LOCAL ownership and
the measured exec/exit distinction. A fork alias or plain FORK_SHAREVM cannot
preserve these semantics. The adapter below uses current UVM/process APIs
and personality-owned state for the eventual compat_linux-style module.

All 112 reference groups were absent after cleanup, including 24 bounded
watchdog groups; smoke and full guests halted cleanly. See Xiri lab/irix-sproc
and docs/results/2026-11-01-irix-sproc-reference.md for raw records, limitations
and the independent qualifier.


### Bounded two-member sproc adapter

irix_sproc.c implements syscall entries 129/131/132 and measured prctl options 2/6/13/14.
A founder may create one single-LWP child with NOLIBC and optional SADDR,
BLOCK and SFDS. Separate native vmspaces retain private PRDA/LOCAL mappings;
fork temporarily shares other backing and restores both maps' original
inheritance before user execution. Nonfixed mmap reserves an exact free
peer range and extracts shared backing; failure rolls back owned mappings.
SFDS uses native descriptor sharing. Sound Editor uses the complete sharing
mask (0x7f). CD Player uses the same mask with independent credentials (0x5f).
Both use native shared cwd and umask and the same two-member limit.

A group mutex/cv owns membership and pending parent release. Explicit unblock
releases PR_BLOCK. Armed UNBLKONEXEC releases on successful exec or exit;
failed exec retains membership and the arrangement. Each member retains its
old vmspace until its emulation exec/exit hook. Departures clear incoming
target pointers and remove owned automatic stacks from surviving maps.
Explicit user stacks are not removed. The founder may repeat after child
exit; native fork subsequently retains its original COW behavior.

LOCAL intervals are coalesced and bounded to 32. Fixed replacements and partial
unmaps prepare metadata before native mutation and commit only on success.
Active pairs reject ordinary fork, nested creation, LOCAL/fixed mmap, munmap,
mprotect, break, ELFMAP and PR_INIT_THREADS. Pthread-initialized and ptraced
processes are rejected. Automatic stacks use the native soft limit, capped at
64 MiB, without growth. Zero entry is explicitly EFAULT; the original reference
only established a watchdog result. Procblk only releases an existing wait,
not its general counting semaphore. Prctl targets are the caller/current peer.

The adapter adds no core kernel hook; it uses existing emulation callbacks,
fork and UVM APIs. It remains built in pending the compat_linux-style module.
Full multi-member groups, parent-death races, caught-signal/restart behavior,
resource-exhaustion fork failure injection and full-width register/FP state
remain unqualified. See Xiri lab/irix-sproc and the native sproc report for
record layouts, native-policy guard tests, qualification and installer status.

Native sproc qualification passes 340 executions, 600 records / 38,400 words and
44 native/vendor controls across LP64 CI/ordinary and o32 CI. All 340 groups
are absent after cleanup, including 40 measured unarmed-exit/exec watchdogs;
all three guests halt cleanly. Extra native fixtures check rejected operations,
LOCAL middle-page replacement, ordinary-fork COW and 12 alternating shared/
nonshared child creations under a 192 MiB address-space ceiling with 16 MiB
stacks. The original 128 MiB fixture ceiling was too small for LP64's 120 MiB
reserved main stack; those early failures are retained as harness diagnostics.

At the sproc checkpoint, original inst creates its child, arms UNBLKONEXEC
and execs native /bin/sh. Its next concrete failure there is fcntl(F_DUPFD): selector 0 returns EINVAL for the
requested fd4->stdout and fd6->stderr pipe duplications. The parent later
repeats gettimeofday ENOSYS and reaches its 30-second watchdog. Helper searches
for ls/mkdir also omit native /bin. Fix descriptor setup before interpreting
that timeout as a time-only problem. Shared-home/native controls still pass;
no distribution reading, package installation or catalog hook is qualified.
See Xiri's 2026-11-01-irix-sproc and irix-installer-sproc reports.

The unchanged shared-mmap regression suite also passes 1,180 mapping records,
1,180 whole backing files and 44 controls on these kernels across LP64
CI/ordinary and o32 CI. Both kernel builds and all final/diagnostic guests
finish cleanly; the initial missing-declaration/dispatch build failure was
corrected before qualification. Qualified source is f32cbf59a52; subsequent
documentation commits do not change the pinned kernel artifacts.


### Measured F_DUPFD

The fcntl adapter now explicitly maps IRIX selector 0 to native F_DUPFD,
converts its lower bound from signed 32 bits and preserves the newly allocated
descriptor return. It does not pass arbitrary foreign commands into native
fcntl or normalize this success to zero like the flag-setting cases.
Native descriptor allocation owns the source reference, bounds, publication
and clearing of the new close-on-exec/fork flags. No core hook is added.

Xiri lab/irix-dupfd measures 168 original IRIX records and matches all 64 words
of 420 native records across LP64 CI/ordinary and o32 CI, with 44 native/vendor
controls. Both kernel builds pass at source 572dcb832cb. The tests cover lowest
available descriptor selection, holes, signed/limit errors, source-error
precedence, exhaustion and exact slot recovery, independent descriptor flags,
shared offsets/status, lifetime after close and close-on-exec behavior.
The installer's closed stdout/stderr pipe-writer pattern passes for both ABIs,
dispatch forms and identities. Native controls additionally check native
close-on-fork flag handling and forked pipe output. All native case groups
are absent after cleanup; reference and native guests halt cleanly.

This adds only F_DUPFD, not broad fcntl support, new foreign close-on-fork
semantics, system-wide resource-pressure guarantees or concurrent descriptor
stress. Deployment remains built in pending the compat_linux-style module.
See Xiri docs/results/2026-11-01-irix-dupfd.md for the pinned fixtures,
independent qualifier, regressions and installer follow-up.

The unchanged pipe regressions pass another 220 records and 44 controls.
Original inst now receives descriptor 1 and 2 from its F_DUPFD requests before
native shell exec. Its dry run still reaches its bounded watchdog amid
gettimeofday ENOSYS calls; helper searches continue to omit native /bin.
Shared-home and native controls pass, but no distribution reading or package
installation was qualified at that checkpoint. The time follow-up below
addresses both calls required by the installer and original xclock.


### Measured time and gettimeofday

Traps 1013 and 1128 now use native microtime with explicit IRIX return/layout
rules. Raw time consumes no arguments and returns signed32-bit seconds without
writing a destination. This differs from the historical SVR4 pointer-taking
adapter; the actual installed IRIX probe governs this implementation.
Gettimeofday consumes one pointer and copies exactly two signed32-bit fields,
seconds followed by microseconds. It returns zero, preserves V1, ignores a
second argument and returns EFAULT for a null or inaccessible destination.
Native copyout permits unaligned buffers and preserves the measured prefix
when an eight-byte write crosses into an inaccessible page. The native LP64
timeval layout is never copied directly to the foreign application.

Both direct and indirect forms share the handlers. No native clock-setting
behavior or core hook changes. Deployment remains built in pending the
planned compat_linux-style module. Only current positive signed32-bit dates
are qualified; pre-epoch dates, 2038 overflow, clock adjustment and timezone/DST
remain unqualified.

Source 76de548ab644cb471f4c5b97ec89671c1d385c5b builds cleanly for LP64 and o32.
The companion lab/irix-time records 192 original IRIX executions and checks
480 native records with 44 native/vendor controls across LP64 CI/ordinary and
o32 CI. Checks include independent guest-date bounds, ordering, microseconds,
progression after sleep, exact returns, identities, guarded writes, partial
faults, read-only memory and ignored arguments. Native time/select and prior
native/vendor execution controls pass before and after. Twelve corrupted
records are rejected; all case groups are absent and guests halt cleanly.

Original xclock now displays current UTC time and advances. The companion
report retains analog/digital update and Expose captures under both identities
and execution modes, native controls and before/after PNGs. Interactive clocks
use an intentional bounded watchdog; this does not qualify natural app exit,
longer sessions or a combined desktop session.

The unchanged installer dry run receives three successful time calls and
54 successful gettimeofday calls, but still reaches its 30-second watchdog.
Its child still duplicates stdout/stderr and executes native /bin/sh; helper
searches omit /bin for ls/mkdir. Next capture helper arguments/output and
qualify paths and parent output/completion handling. Signal registration,
hardware/system information, umask and creat remain observed gaps. No
package distribution read or installation is qualified. See Xiri's
2026-11-01-irix-time and irix-installer-time reports for complete evidence.

### Measured traditional signals and child completion

Source 4680cd61b625a5eaa393a0deaea73f4b9f7ed7bc adds irix_signal.c with
sigaction, kill, explicit o32/n32 legacy/SA_SIGINFO delivery and sigreturn.
Native signal, machine-context and PCU facilities retain ownership. Foreign
metadata inherits on fork and resets on exec. Waitsys accepts the measured
P_ALL/id=0 exit callback with WTRAPPED, retaining positive-child waits.

The companion Xiri lab checks 480 corrected-fixture original-IRIX records,
then 1,216 native records and 76 controls: LP64 CI/ordinary, o32 CI, and extra
fork-inheritance/malformed-context cases. FPU restoration requires marking
the replacement native PCB valid after cpu_setmcontext. Sigaction output is
bytewise to preserve original 4/28-byte fault prefixes on the o32 kernel.
All fixture groups are absent and all guests halt cleanly.

At this checkpoint, signals 32..64, unsupported action-mask bits,
SIGCHLD-specific high flags and multi-LWP disposition changes were outside
the subset. The later signal-mask extension below accepts full masks and
SIGCHLD NOCLDSTOP while retaining the other stated limits. Reserved output
is zeroed. Alternate-stack setup, nested delivery, restart, realtime signals,
broad fault translation and general multi-child waits remain unqualified.
Invalid return-context checks enforce user PC/SP bounds and known fields;
user status-register bits are ignored through the native context setter.

Process (1,248 records), sproc (240 records) and time (192 records) regressions
pass on 1e29ed231349, before the sole subsequent sigaction copyout correction;
their reports retain that earlier pin. Full final signal matrices cover the
correction. See Xiri docs/results/2026-11-01-irix-signal.md for exact scope,
native controls and diagnostic exclusions. No new core hook is needed;
deployment remains built in pending the compat_linux-style module.

Installer retries are deferred in favor of copying already installed apps
and their original catalog registration from the user's image. This does
not qualify inst, package history, upgrade/removal or every imported app.

## Desktop symbolic links and MAC feature discovery

The desktop needs `lxstat(1159)` and `readlink(1116)` to inspect its original
application links. lxstat shares xstat's measured serializer and path validation,
while leaving the final symlink unresolved. readlink retains native vnode lookup,
credentials and copyout, with IRIX trailing-slash handling and signed capacity.
The observed negative capacity behaves as zero, without bypassing lookup.

`SGI_SYSCONF` selector 28 (`_SC_MAC`) now reports zero: this personality does not
provide IRIX mandatory access control. Returning EINVAL made 4Dwm interpret -1
as a true feature value and show its Trusted Path panel. Native NetBSD access
checks remain authoritative. This query does not grant an IRIX security mode.

The Xiri labs `irix-lxstat` and `irix-desktop-queries` contain independent
o32/n32, direct/indirect, root/UID1234 reference fixtures and qualification.
They measure 672 metadata and 240 query/readlink executions on IRIX 6.5.22m.
Native qualification and desktop results are recorded by the Xiri repository.

Desktop directory and RPC adapters (2026-11-02)
----------------------------------------------

The desktop follow-up adds raw 1087 `poll` and raw 1081/1205/1207/1208
`getdents`/`getdents64`/`ngetdents`/`ngetdents64`, and completes the explicit
1116/1159 dispatch entries for the preceding link adapters. The original
IRIX probes cover both ABIs, direct/indirect traps and root/UID 1234.

Directory conversion uses native vnode credentials, native inode numbers and
filesystem cookies, with explicit o32 record sizes (4-byte
alignment) or 24/32-byte n32/64 record sizes (8-byte alignment). n32 selects the
64-bit format even through the older syscall numbers. Small buffers preserve
the next unreturned entry. ngetdents writes its required EOF pointer after
committing successful records and the cursor, including when that pointer
faults. Full requested spans are checked before copying; read-only spans use
EACCES as observed on IRIX. Padding is unspecified and left untouched. The
unmapped-buffer precheck deliberately avoids IRIX's occasional partial-byte
write on an unaligned fault. Filesystem ordering, inode values and cookies
are native values, not fabricated IRIX/XFS values. Union-mount traversal is
outside this adapter's current scope.

Poll forwards the shared fixed-width pollfd layout and flag assignments to
native poll, normalizing all negative timeouts to an indefinite wait. Native
socket readiness supports the desktop's RPC port-mapper exchange. Native
pipe readiness differs from IRIX: the read end does not report POLLOUT, and
POLLHUP does not add unrequested POLLRDNORM. These differences are explicit
qualification limits, not claimed IRIX equivalence.

The guarded readlink probes exposed native FFS fast-symlink reads discarding
uiomove errors. The adapter reads into a bounded kernel buffer and performs
its own user copyout so invalid output pointers report EFAULT and preserve
any already copied prefix.


## GIMP full action masks (2026-11-03)

Original GIMP 1.2.5 registers handlers with a sigfillset action mask. The
adapter now projects the 128-bit input mask onto supported traditional
signals 1..31, matching the existing sigprocmask subset. Queries expose that
effective mask; they do not promise IRIX's wider mask retention or delivery
of checkpoint/realtime signals. Handler registration for signals 32..64
remains unsupported. SIGCHLD NOCLDSTOP (0x20000), added for winterm, is
supported; NOCLDWAIT (0x10000) remains unsupported.

IRIX retains a signal explicitly included in sa_mask even with NODEFER.
Native NetBSD sigaction1 clears it whenever native SA_NODEFER is present.
The adapter therefore omits the native flag when the explicit self-mask
must be retained, while preserving the foreign flag in query metadata.
Native signal machinery still owns delivery and unmaskable signals.

The companion Xiri GIMP lab passes 80 paired original-IRIX/native records
covering full/libc masks, o32/n32, direct/indirect calls, root/UID1234,
legacy/siginfo/NODEFER delivery, SIGCHLD reaping and mask restoration. Another
80 established signal regressions and four native controls pass. The module
with this change uses the previously qualified N64 core kernel; no new core
hook is required. Build/source pins and clean shutdown evidence are in
Xiri docs/results/2026-11-03-irix-gimp-signals.json.

With separately inventoried original resources and a native-visible freeware
prefix, GIMP completes setup, paints, saves/reopens matching XCF and PNG,
quits normally, and launches from its existing Icon Catalog entry. These
bounded checks do not qualify every plug-in. Shared-memory tile transport
uses its fallback; preference backup rename (1114) remains unimplemented.
See Xiri docs/results/2026-11-03-irix-gimp.md for resource and UI evidence.


## Local stream buffers (2026-12-21)

Both IRIX 6.5.22f and 6.5.30f start a fresh socket(1,2,0) with 131072 bytes
in each direction. The IRIX socket handler requests those reservations
before publishing the descriptor. Native socket limits still apply. If
one request fails, that direction keeps its native reservation. This
change leaves native NetBSD clients, system settings, socketpair and TCP
defaults alone.

The IRIX SOL_SOCKET (0xffff) options SO_SNDBUF (0x1001) and SO_RCVBUF
(0x1002) take a signed 32-bit byte count on both o32 and n32. Read back
the native value directly. Only SO_ERROR (0x1007) maps an errno. The
Xiri lab/irix-browser-network buf-o32 and buf-n32 probes check these
defaults and set each buffer to 8192, 65536 and 131072 bytes on both
local and TCP streams. The unconnected TCP control starts at 61440 bytes
on the two IRIX machines and 32768 on the XiriBSD Octane. The companion
so-o32 and so-n32 probes check the existing pending-error behavior.

## GNOME pathname stream sockets (2026-11-04)

The catalog's busy gedit startup is an ORBit Unix-listener loop: repeated
socket(1,2,0) returns IRIX EAFNOSUPPORT, followed by close(-1). Independent
sampling locates iiop_connection_server_unix in the original libIIOP.so.1.
The module now accepts AF_UNIX/SOCK_STREAM/protocol 0 and implements bind
(1090), listen (1096), accept (1089), pathname connect and local/peer queries.
The adapters convert the foreign 16-bit address family to native length/
family fields; IRIX SOCK_STREAM=2 maps to native SOCK_STREAM=1. Native
socket operations retain ownership of credentials and filesystem access.
The module also supports Unix stream socketpair and the one-descriptor
legacy sendmsg/recvmsg protocol used by GNOME. Local recvmsg rejects name
outputs. Datagram Unix sockets remain unsupported. Accept is limited to
AF_LOCAL. Address inputs are bounded to 2..110 bytes. Empty paths fail
and paths too long for native sun_path are rejected without truncation.
This native field is four bytes smaller than IRIX's. Name outputs report
their full length even when truncated. The module preserves original
IRIX's zero-length unnamed getsockname and 16-byte unnamed accept outputs.
Connected Unix-stream SIOCNREAD is covered above. Additional accept
output-fault cases and broader concurrency remain unqualified.

Independent o32/n32 direct/indirect fixtures produce 136 NetBSD observations
under root and UID/GID 1234, compared with 68 original IRIX 6.5.22m captures.
There are 96 original-IRIX comparisons and 40 explicit subset-policy checks.
The same module passes 368 existing IPv4 TCP/recvmsg regression executions
with independent native peers. The core kernel is unchanged; module builds
and the symbol/relocation audit pass. See the companion Xiri repository's
lab/irix-gnome and docs/results/2026-11-04-irix-gnome.md for exact source,
artifact, reference and shutdown records.

With separately inventoried original GNOME VFS/gedit resources, gedit opens,
edits, saves a new text document, reopens it and overwrites the file as
xiritest. The existing Freeware catalog entry launches it and signals the
running state. Basic document checks do not qualify preference persistence:
.gnome/gedit and Editor_Plugins writes still report Function not implemented.
Help, imlib image loading and wider plug-ins remain application follow-ups.


## IRIX terminal attributes and controlling terminals

`irix_tty.c` translates the measured IRIX 6.5.22 old/new `termio` and
`termios` interfaces for native PTY master/slave descriptors. Both foreign
ABIs use 32-bit flags and 23 control bytes; modern forms add two explicit
32-bit rates. Echo, canonical/raw input, input/output conversions, signal
characters and supported flow-control flags are mapped explicitly. Native
`TIOCSETA`, `TIOCSETAW` and `TIOCSETAF` perform setting, draining and flushing.
Unrepresented foreign flags and reserved character functions return EINVAL.
Undefined output padding is zero. Modern flags omit obsolete baud bits retained
by IRIX after legacy setters; both explicit speed fields report the applied
output rate, matching the reference's single-rate PTY behavior.

A successful foreign open without O_NOCTTY tries to acquire a native PTY slave
only when the caller is a session leader without a controlling terminal.
Native TIOCSCTTY authorizes the operation. Other devices and existing terminal
ownership are unaffected. IRIX's 0x7416 session query and encoded foreground
process-group get/set requests use native TIOCGSID/TIOCGPGRP/TIOCSPGRP. A master
is not a controlling terminal. An absent target group keeps NetBSD's EPERM;
the measured IRIX driver returns EINVAL. Historical 0x7414/0x7415 selectors
are rejected, as on the measured IRIX PTYs.

This is PTY support, not general serial hardware, STREAMS modules or every
IRIX line discipline. Unsupported tty modes remain explicit errors. The Xiri
companion's termios fixtures compare attribute buffers, faults, non-root
access, automatic acquisition, O_NOCTTY and foreground/session ownership
against independent probes on the original installation.


## Hard links

IRIX trap 1009 (`link`) takes two 32-bit pathname pointers in both o32 and
n32. It uses native `do_sys_linkat` with source symlink following disabled,
as required by SGI's distinction between `link` and `linkfollow`. NetBSD
performs both pathname lookups, permission checks and the filesystem link
operation. The module returns zero on success. SGI's timezone compiler uses
this call to give one compiled zone multiple names.

## Measured pathname rename

Trap 1114 now uses native POSIX rename with explicit 32-bit pathname pointers.
Both strings are copied before lookup. Measured IRIX semantics remove trailing
slashes even for ordinary files, retain both names when they identify the same
inode, and report EEXIST when replacing a nonempty directory. Native lookup
retains permissions, atomic vnode operations and emulation-root selection.

The companion Xiri pathname observer compares 256 records against original
IRIX 6.5.22m: 32 cases, o32/n32, direct/indirect traps, root and UID/GID 1234.
Return values, contents, types, ownership and inode relationships agree after
matching fixture parent groups. Sixteen native namespace controls also pass.
These do not cover concurrent renames, power loss or cross-filesystem moves.
GNOME Terminal now writes its preferences file without the prior rename warning;
application preference dialogs and broader desktop qualification are tracked in
the companion repository. The core kernel is unchanged.


## Legacy Acrobat ELF layouts (2026-11-04)

The runtime validator admits the measured original Acrobat 4 o32 MIPS-I
CPIC executable format (exact e_flags 0x4), including 4 KiB load alignment
and PT_PHDR with a zero p_memsz and the correct nonzero file extent. Virtual
load boundaries remain aligned to native pages. Main/interpreter ABI,
metadata containment, bounds, protections and nonoverlap checks still apply.
Other unrecognized flags, invalid PHDR sizes and malformed layouts fail.

SGI_ELFMAP additionally accepts 4 KiB-aligned library text at a native-page
boundary, and RW data whose 4 KiB file offset falls halfway through an 8 KiB
page while its virtual address is native-page aligned. Such RW data uses
owned zero-filled anonymous pages plus a file read, rather than the vnode
pager. The existing mapping journal handles failed reads, BSS and cleanup.
RX/RW virtual pages remain disjoint; the backing file stays unchanged.
Existing congruent subpage behavior and collision relocation are retained.

The companion fixtures exercise 174 executable and 340 library-map cases on
the N64 kernel, covering both user ABIs and root/UID 1234. This includes all
retained 70 executable and 74 library layouts plus the measured legacy forms
and negative controls. Forty-four new mapping observations also run on the
original IRIX image; only the documented collision placement addresses differ.
The symbol/relocation build audit passes. The core kernel is unchanged.

The original Reader now reaches its UI with the complete original resources,
a native-visible /usr/adobe prefix, and its supported ACRO_CONFIG=mipsirix
launcher setting. Application operations and the cumulative manual image are
qualified separately in the companion Xiri repository's Acrobat report.

The rename follow-up also verifies GNOME Terminal scrollback, gedit tab width
and GIMP default-image dimensions through save, normal exit and relaunch.
GIMP's gimprc.old is byte-identical to the preceding preferences file.
fchmod/unlink, shared-memory transport and broader application behavior remain
separate work; these observed preference paths complete without those calls.


## Sleep, child state and process groups (2026-11-05)

Trap 1077 implements the measured o32/n32 nanosleep layout and interruption
rules. Both ABIs use two signed 32-bit words. Nanoseconds are validated first;
negative seconds complete immediately. Positive requests round up to 100 Hz
ticks and cap at INT32_MAX ticks. Successful completion leaves remaining-time
storage untouched. Interrupted output uses 10 ms units and preserves partial
copyout/EFAULT precedence. kpause's EINTR/ERESTART distinction is retained so
IRIX SA_RESTART can restart the request. Native timer granularity remains a
limit for sub-10 ms requests.

waitsys now supports P_PID/P_PGID/P_ALL and nonempty combinations of
WEXITED/WTRAPPED/WSTOPPED/WCONTINUED with WNOHANG/WNOWAIT. NetBSD owns selection,
state consumption and authorization. Ordinary stops use CLD_STOPPED, traced
stops use CLD_TRAPPED, and continuations carry the IRIX SIGCONT number.
Stop/continue preserve the secondary return register; consuming a death or
exit updates it. Non-null rusage remains unsupported. Two differences are
explicit: P_PGID/id=0 reaps exits rather than returning original IRIX's ECHILD,
and an empty event selection retains native EINVAL rather than IRIX's
successful no-event WNOHANG|WNOWAIT result.

IRIX SA_NOCLDSTOP suppresses continuation as well as stop notices. The generic
EMUL_NOCLDSTOP_CONT personality flag lets child_psignal apply that policy under
the parent's lock before queueing SIGCHLD. Native NetBSD does not opt in.
This requires a matching core and module; it is the third core interface
alongside selcommon_kern and emul.e_sigmask needed for eventual stock-kernel
module delivery.

SGI_GETPGID (64) and SGI_SETPGID (21) delegate to native group operations with
measured IRIX ID boundaries and error precedence. The getter excludes
0x7ffffff0, while the setter permits that group value. Native ownership,
after-exec and session checks remain in force. These interfaces let the
original IRIX shell start with monitor mode enabled and give foreground jobs
their own process groups.

The companion Xiri lab retains independent original binaries/records for
264 sleep cases, 256 child-state contracts, 888 process-group operations and
360 nonempty wait-flag selections across both ABIs, dispatch forms and
identities. It explicitly reports 32 P_PGID/0 exit and 24 empty-selection
differences. Raw siginfo padding/accounting is not an oracle; unused candidate
fields remain zero. Original-libc timing, native notification controls,
existing signal/sproc/process checks and real terminal jobs are recorded
separately in Xiri's 2026-11-05 job-control report.

Native multi-child wait follow-up
--------------------------------

The terminal cycle also exposed a generic kern_exit.c defect, independently
reproduced by native programs. Resuming a child already removes an uncollected
stop from p_nstopchild; consuming WCONTINUED must not subtract again. The
child-list shortcut must also keep scanning when WCONTINUED is requested,
because continued events are not included in the stopped/zombie count.

The shared fix changes neither signal policy nor module interfaces. New
wait6_continued_multiple and wait6_stop_exit_after_continue cases in
tests/lib/libc/sys/t_wait.c fail on the unfixed core under root and UID 1234,
while the existing single-child stop/go tests pass. The identical native
binary passes all eight runs on the fixed core, with owned descendants
absent afterward. The companion Xiri native-wait lab retains the paired
records and a separate core/build/image pin. This does not establish the
cause of the historical catalog bootstrap or shutdown failures.


## File Manager filesystem metadata (2026-11-14)

The filesystem-statistics and unlink/rmdir adapters introduced in the preceding
cycle use native ownership and filesystem state. The companion Xiri lab retains
384 statvfs-family and 336 removal observations across both ABIs, dispatch forms
and identities.

Trap 1115 now creates symbolic links through the native VFS helper. It preserves
the target bytes, including dangling, empty and trailing-slash targets; only
trailing slashes on the new link pathname are removed to match measured IRIX.
Native lookup, umask, ownership and access checks remain in force.

Trap 1030 implements legacy utime with two signed 32-bit seconds on o32
and n32. Direct and indirect calls share the pathname and VFS permission
handling used by utimets. Explicit times have zero nanoseconds. A null
time pointer also permits a writable non-owner to request the current time.
The original Freeware wget 1.8.2 uses this call for HTTP Last-Modified.
Both 6.5.22f and 6.5.30f accept -1 seconds on XFS. The module returns
EINVAL for that value because NetBSD vattr reserves it for an omitted field.

Trap 1235 implements utimets, including the indirect form used by File Manager.
Both supported ABIs pass two signed 32-bit seconds/nanoseconds pairs. The adapter
follows the target, retains emulation-root lookup, and delegates setting times
and permission checks to native VFS. A null pointer requests current time.
Two limits are explicit: noncanonical nanoseconds and seconds equal to -1 return
EINVAL without changing metadata. IRIX accepts them, but native timestamp/vattr
sentinels could otherwise turn them into a different operation or a silent no-op.

The companion filemeta observer contains 328 original-IRIX records and requires
exact results except for those 24 bounded error-policy cases. Its GUI companion
covers FFS-to-tmpfs moves, directory symlinks, timestamps, collisions, access
failures, read-only destinations and native file notifications. No additional
core-kernel hook is introduced by these adapters.

## n32 executable data on a 4 KiB boundary

The original IRIX 6.5.22 Keyboard panel places initialized RW data at
`0x10019000`, file offset `0x9000`, with 4096-byte alignment. Dynamic n32
executables may now use this layout: the address and file offset must have
matching offsets within the native 8 KiB page. NetBSD's existing
`vmcmd_map_readvn` includes the preceding file bytes in a private anonymous
page. No native ELF-loader change is needed.

RX and RW virtual pages must remain separate, even when the corresponding
file page is shared. Initialized data and zero-filled/writable BSS retain
the existing bounds. Half-page pure-BSS segments remain rejected because
the native zero-map path does not populate their initial partial page.
Interpreter, o32, static-image, protection, metadata and address-limit rules
are unchanged. The companion Xiri `build-irix-exec-subpage.py` fixtures retain
the prior executable cases and exercise copied prefixes, a shared file-page
alias, full-page data, BSS and malformed layouts under two identities.

The exec switch records the RW segment from its native page boundary and
includes the leading bytes in its data size. This makes the break used by
NetBSD's VM agree with the end of the mapped ELF pages. SGI's
`iconcatalogedit` has a 4 KiB segment at 0x10013000. Its first heap write
at 0x10014000 previously faulted after a successful break to 0x10016000.
The subpage fixture also writes both ends of its first new heap page.

### n32 pthread kernel workers on a uniprocessor

On the two Indy release lines, SGI libpthread creates its default worker with
`nsproc` (trap 1204), flags `0x020000ff`, a caller-owned stack and a null
scheduling pointer. The worker is a detached NetBSD LWP in the caller's
process. Its entry PC is the syscall trampoline and its stack starts 64 bytes
below the 16-byte-aligned top. The parent receives the worker ID. The child's
PRDA begins as a copy of the parent's, with the new ID at offset 0xe40.

`irix_thread.c` wires a kernel alias of the anonymous PRDA page. The native
scheduler calls the LWP's switch-in hook before resuming it. The hook saves
and restores the 4 KiB IRIX PRDA only when another worker in the same process
owns the window. This requires a matching kernel and module. Multiprocessor
kernels reject hook registration. Exec or process exit drains the other LWPs
before releasing the alias. Operations requiring a single unshared mapping,
including fork and fixed replacement, keep their conservative guards after
the first worker starts.

A pthread process can use SGI_ELFMAP for the same two-segment layouts as a
single LWP. From the address-space limit check through the final segment or
rollback, ELF mapping holds a per-process VM lock. Ordinary non-fixed mmap
uses the same lock during insertion. Threaded break can grow the heap and
release pages down to the rounded break recorded at first worker setup.
This preserves earlier fixed mappings. Growth respects the data and address
space limits and fails on contact with an existing mapping. Other workers cannot replace or unmap
an extent in the rollback journal. The lock lives as long as the wired
PRDA window. Separate sproc address spaces keep their existing admission
rules.

The n32 event-worker request adds `PR_EVENT` (0x04000000) to the
ordinary flags. The descriptor may contain the ordinary flags or match
the syscall flags. Workers receive the lowest available positive ID.
Creation reserves the ID under the process lock and exit releases it.

`PR_THREAD_CTL` supports worker exit, interruptible block, counted unblock
and directed traditional signals within the current process. A signal of
zero checks whether the target exists. The n32 signal wait (`__sigpoll`,
trap 1166) translates the IRIX mask, optional 128-byte siginfo and optional
32-bit timespec at the ABI boundary, and waits on NetBSD's signal queues.
On both Indy lines, a blocked SIGUSR1 sent to a named worker is consumed
once. Other mask words lack native signal mappings. The private signal 47
send returns EOPNOTSUPP. Original IRIX accepts it, but a subsequent
synchronous wait for 47 times out on both vendor releases.

The measured privileged system-scope request uses IRIX round-robin scheduling
at priority zero. The adapter authorizes round-robin through native kauth and
scales IRIX priorities 0 through 255 into NetBSD's real-time range. Other
scheduling policies are outside the current adapter. The two original IRIX
controls and both Xiri Indys passed default-scope create, shared writes,
distinct thread identity and join. Root also passed system scope. Ordinary
users received EPERM from vendor libpthread when selecting system scope.

The n32 libc lock operations on trap 1223 use a version-1002 request with
zero flags. Interruptible block (2) uses policy 1. Unblock (4) ignores the
policy field, which SGI libpthread leaves unset. Both operations use the
private lock word's address within the process image. One unblock grants a
single waiting LWP its wake, or saves one credit for a future wait. A process
can retain credits at 256 distinct addresses at once. Consuming the last
credit frees its slot. Exec and exit discard outstanding credits. A child
starts with an empty table. Shared mappings and other usync operations need
separate ABI qualification.

A private n32 pthread vmspace can change read/write permissions on a
contiguous range of private anonymous pages while workers are live. This
allows libpthread to install and remove a stack guard. The adapter excludes
the fixed PRDA page used by the switch hook and serializes the range check
and native mprotect with heap resizing, mmap and ELF loading. Native UVM
enforces maximum permissions. Process-shared ranges, file-backed ranges
and requests for execute permission remain outside the threaded subset.


### Indy microphone recording and Sound Editor

Both original SGI command-line clients, `sfrecord` and `sfplay`, work with
the captured HAL2 microphone on the 6.5.22f and 6.5.30f emulated Indys.
Input and output have independent sample rates. The default analog input
uses the microphone and the recording port checks native device permissions.
The microphone interface defaults to one channel, copying the left sample
into both slots of a stereo port, as on the original Indy. Setting
`AL_CHANNELS` on that interface to two preserves both input channels.

Sound Editor also uses IRIX `fcntl` commands 10 and 11 to size a scratch
file. Both use the caller's flock layout and set EOF relative to the file
start, current offset or end. The subsequent file-backed
`MAP_SHARED | MAP_AUTOGROW` uses the shared-file fault handling described above.


### Legacy Indy audio clock queries

The original Audio Library uses ioctl 5 on `/dev/hdsp/hdsp0master` for
`ALgetparams`. Both IRIX ABIs pass an odd word count followed by 32-bit
parameter/value pairs. The analog input and output clocks come from the
same source as the newer AL resource query. The legacy codes for 48 kHz
and 44.1 kHz are 0 and 4. Input and output port counts track acquired
IRIX streams until close. Xiri exposes the microphone as its analog
source and has no AES receiver input. Unknown parameter pairs retain
their caller-supplied values, as on the original Indy.

SGI Media Recorder asks for the input rate, source and digital rate in
one call. If the call fails the recorder can mistake an untouched word for
the audio rate and drop most of the video in a stereo movie. The Xiri
`legacy-clock` and `frame-time` probes exercise the packed reply and
port lifetimes as an ordinary user.

### Indy Media Recorder I/O workers

On the Xiri kernel, a single-LWP `PR_SALL` worker can create a second
generation of workers. A group has eight slots. A new worker receives a
private PRDA and LOCAL mappings. Other members see its automatically
allocated stack, new shared mappings and monotonic heap growth. Failed
reservations are unwound. A leaving member releases its automatic stack
in the surviving VMs. The previous partial sharing modes remain limited
to a pair.

`prctl(PR_TERMCHILD)` requests SIGHUP at the exit of the real parent. The
request is per process, clears on a set-ID exec and starts clear in an
ordinary fork child. This requires the matching kernel process-exit hook.

The n32 writer uses version 1002 interruptible semaphore waits with policy
2, zero flags and one waiter per lock. Wakes are handed to an existing
waiter or saved for later consumption. The table belongs to the share
group. Anonymous keys retain their amap slot and shared files retain their
backing object and byte offset. The slot stays stable when another member
writes elsewhere on the same page. Private PRDA and LOCAL mappings are
excluded. General inter-process arenas and ordering concurrent policy-2
waiters are outside this implementation.

IRIX trap 1150 dispatches to NetBSD's MIPS user cache-flush routine after
checking the guest range. IRIX cacheability changes remain unsupported.
The Xiri lab's `recorder-workers` probe checks parent notification,
noninheritance, nested sharing, counted wakes and cache flushing.

### Indy audio frame timing

On an acquired HAL2 stereo port, SGI selectors 19 and 11 return a 24-byte
position containing a 64-bit stereo frame number, the two 32-bit sample
indices in the mapped ring and a 64-bit UST in nanoseconds. Selector 19
latches the timestamp. Selector 11 leaves it latched while reading the
position. The module counts native input or output block deltas in the
port's sample format and relates them to monotonic time at track setup.
The `frame-time-o32` and `frame-time-n32` Xiri probes exercise capture
and playback independently.

The AL poll threshold in ring word 3 encodes the complement of the
application's requested sample count. Capture becomes readable when free
slots are strictly below it. Playback becomes writable when queued slots
are strictly below it. An unmet threshold arms the request in ring word 2.
On original IRIX, a playback queue containing 75,000 words stayed blocked
at threshold 75,000 and became writable at 75,002. The corresponding input
control held 5,000 words in a 100,002-slot ring and became readable at
95,002. Both controls reserve one stereo frame.

A temporary close-on-fork descriptor opened during HDSP setup can leave
NetBSD's descriptor-table hint set after the descriptor closes. An IRIX
`sproc` sharing file descriptors checks the live entries when the hint
is set. A live close-on-fork descriptor still returns `EINVAL`.

### Indy video FIFO readiness

SGI Media Recorder monitors the VINO preview queue through Xt and
`select(2)`. NetBSD requests `POLLRDNORM` for the read set. A queued
record makes both the attached FIFO and a registered watcher readable
until the last record is dequeued. The module also supports clients that
request `POLLIN` through `poll(2)`. The o32 and n32 FIFO probes checked
empty, populated and drained queues on original IRIX and XiriBSD.
