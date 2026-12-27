# Native Syllable Foundations

Development branch: `develop/syllable-native-v0.2`. The target is the authentic
Syllable AppServer, libsyllable, Desktop, Dock and FileBrowser on XNU RV32,
without Wayland/X11 dependencies. These components are not all built yet.

`native_ipc.c` supplies process-owned message ports through `/dev/caribe-ipc`:
bounded FIFO queues, generation IDs, publication, AppServer registration,
metadata and XNU scheduler waits with deadlines and signal interruption.
Its independent-exec probe verifies 10,000 bidirectional exchanges, bounds,
permissions, EFAULT no-loss behavior and exec/exit reclamation.

`native_area.c` adds real shared physical objects and independently protected
Sv32 views. Fork registers references before eager pmap cloning and returns
the existing shared PPN only for registered area pages; private pages retain
their old private-clone path. View teardown removes mappings before backing
reuse. A successful exec revokes old-image views only after commit; failed
exec preserves them. Exit and failed fork reclaim registered references.

Areas are a bounded wired prototype: 32 objects, 64 views, 1024 total pages,
512 pages per area. READ/RW and ANY/EXACT addressing are supported. Shared
EXEC, physical remap and demand paging are not. The reserved user VA range
`0x68000000..0x70000000` is protected from generic Linux mapping mutations.
Known area IDs permit cloning; no production capability/security isolation
claim is made for this initial local GUI transport.

Both native subsystems use RV32A simple locks. Area lock order is area -> pmap;
the fork clone callback is invoked without the source/destination pmap lock.
No native blocking port wait holds its global queue lock across thread_block.
pmap removes retain the existing local/RFENCE ordering before zero/reuse.
GUI probe processes remain CPU0-bound. The separate SMP A-F gates continue
to exercise both kernel processors, but area/IPC cross-hart userspace stress
and native multi-threaded AppServer execution are not claimed yet.

Shared-area gates verify alias writes, read-only copyout, permission checks,
full resource exhaustion, failed create copyout/fork rollback, 256 reuse
cycles, fork inheritance, exec/exit lifetime and 10,000 shared-memory exchanges
between independently exec'd processes. A child-rendered shared framebuffer
is presented by its parent to the actual virtio GPU; QMP pixels are checked.

Kernel SHA-256 `bef8795f430f4a27cb6e76052b2c8e703690d4d089ea384f195422bcd53aac1f`
passed area A-E, native IPC A-D, existing graphics/input A-E, private VM
isolation and interactive Bash in OpenSBI UP, OpenSBI SMP2 without F/D/H and
SecureSBI SMP2. It also passed process gates 1-15, Gate 15 SMP stability and
17 CaribeSecurity QEMU regressions. Forced recompilation reproduced the SHA.
The stable Tranche 201 tag and its evidence are unchanged.

See [runtime APIs, exact limits and runners](https://github.com/h0nda1337/caribeos-runtime-rv32/blob/develop/syllable-native-v0.2/docs/SYLLABLE_NATIVE.md)
and [recorded evidence](https://github.com/h0nda1337/caribeos-runtime-rv32/tree/develop/syllable-native-v0.2/docs/evidence/syllable-areas-v0.3).
Full C++/Message/Looper/thread/bitmap/font/configuration/attribute support
remains required before an authentic complete Syllable Desktop can boot.

## Native Dock Profile

The historical measurements above predate the opt-in AppServer bitmap
protocol. With `native-surfaces`, the upper 32 MiB of the area arena
(`[0x6e000000, 0x70000000)`) belongs to pixel views. Ordinary areas keep
their 2 MiB slot stride. A surface is at most 256 KiB, so automatic
placement advances by that size instead of wasting a 2 MiB slot. This lets
the server map more than 16 bitmaps without increasing the 32-object,
64-view or 1024-page limits. Surface grants still require the live IPC
peer, do not survive fork, and are not generic shared memory.

With Desktop, Dock and FileBrowser active on one server, the prior global
limit of 64 semaphores was insufficient. The bounded table now holds 112
entries. Seven low handle bits store a one-based slot; the ABI, generation
bits, lock order and process cleanup rules are unchanged. Keep the matching
runtime header and native sync probe together. The new table was exercised
to exhaustion, recycled and checked with gates A-E on OpenSBI UP/SMP2 and
SecureSBI SMP2, with RV32 userspace still on the boot CPU.

The surface ECALL also accepts `CARIBE_SURFACE_LOCAL_STATS` (operation 6).
It returns unique pixel objects, mapped views and wired pages for the
current PID and pmap under the area lock. No handle or other PID is an
input, and global allocation counters are not returned. A FileBrowser
can therefore check its own lifetime while another client keeps drawing.
The existing global counters still cover the entire session at logout.
The PNG gate verifies zero local views before clone, one after clone,
zero after release while the server retains its view, and eight views
on ten pages with the gallery alive.

## Multi-client capacity

`native-desktop` is an independent, boot-only option for the Terminal
profile. The ordinary 32 ports, 112 counting semaphores, 32 area objects
and 64 views become 56, 192, 56 and 112 respectively. The maximum tables
are statically reserved even without the option (self-image BSS delta:
65,376 bytes from ae49939). Payload budgets remain 64 messages of 8192
bytes and 1024 shared pages. Surface and ordinary address placement rules
are unchanged. Table capacity is not a promise of contiguous VA space.

The 128-byte requests keep their layouts. IPC STATS reports port capacity
in `queued` and writer notifications in `size`. Sync STATS reports capacity
in `units`; global area STATS reports object/view capacities in `id/source`.
Counting semaphore IDs retain seven index bits by default and use eight
only in the new profile. Exhausted generations retire instead of wrapping.

Under the IPC lock, a blocked sender registers interest in a full queue
or the global payload pool before taking its sequence snapshot. A dequeue
wakes local writers and, only under shared pressure, interested queues.
Deleting a port still wakes its own readers and writers unconditionally;
only actually freeing messages needs to signal shared-pool waiters. A
timeout can leave a conservative hint until the next matching notification.
No thread pointer is retained. See runtime `testproject.ps1 -Mode limits-check`
for default regression, blocked senders, depletion, reuse and process exit.

## Terminal and desktop ABI

The opt-in `native-pty` profile exposes the fixed `/dev/ptmx` and
`/dev/pts/0` nodes in directory listings as well as by absolute path.
Listing a device does not grant access to the slave. The console and slave
share mode-transition logic, not ring data. When Bash restores noncanonical
input, uncommitted text follows older readable bytes without an extra echo
or newline. A switch back to canonical mode marks the existing raw prefix
readable. Explicit flush still discards the queue.

Path resolution now handles repeated slashes, dot and parent components,
relative directory descriptors and trailing slash checks within the fixed
initrd path limit. This does not implement general symlink traversal.
`sysinfo` and `/proc/meminfo` report the VM free list, not a boot-time
fraction of RAM. Per-process private pages in `/proc/caribe/resources`
measure a different pool. See runtime `-Mode tools-check`, `-Mode pty-check`
and `-Mode terminal-check`.

## Volatile Documents

The exact boot token `native-work` requests one bounded, flat directory
at `/home/guest/Desktop/Work`. XNU mounts it only when the initrd supplies
the parent and no file or directory would be hidden. Without the token,
the existing directory contents and resource report are unchanged.

This is a small filesystem in the RV32 process personality, not a writable
initrd, HFS+ driver, general vnode layer or persistent storage. Neither the
CBX boot disk nor the firmware is modified. The 16 nodes have fixed 16 KiB
backing each in the kernel BSS. This reservation is independent of the
shared graphics area and anonymous file pools, including on disabled boots.
The mount reports its limits through statfs and accounts for live nodes,
open descriptions and bytes in `/proc/caribe/resources`.

Open descriptions retain nodes separately from directory links. Unlink and
atomic rename can remove the last name while readers still hold a snapshot
of the old inode. The last close releases an unnamed node. An OFD lock
protects the shared offset; a separate mount lock serializes name changes
and appends across independent descriptions. Staging at most 4096 bytes
before committing a write vector prevents an invalid later user buffer
from partially updating the file. Directory cookies identify slots, so
deleting a previously returned name does not skip its successor.

The companion runtime's `-Mode work-check` verifies opt-out, a pre-existing
initrd child, Bash redirection, independent RV32 processes, directory
cursors and cleanup on OpenSBI UP/SMP and SecureSBI SMP. File-backed mmap,
execution, nested directories, ownership changes, hard links and persistence
are outside this interface.

### Conditional Publish

An RV32 controller can stage a document with `open(Work, O_TMPFILE |
O_WRONLY, 0600)`. The staging inode is invisible in directory scans and
has no link; failure or process exit cannot leave a partial file name.
After writing, `CARIBE_WORK_PUBLISH` (0x40505701) takes the 80-byte ABI
from the companion runtime's `include/uapi/caribe_work.h`. Only an open
writable unnamed Work file is eligible. A zero identity means create only.
For replacement, the target inode and its content mtime in nanoseconds
must both match. The mount advances content time even across identical
clock readings. Namespace changes do not modify that content timestamp.

Validation and copying the request precede the locked commit. On a stale
version, missing original, occupied name or mode error the target is left
alone. A successful publish preserves destination mode on replacement,
retains the old inode for existing readers, and consumes the staging
capability. Ordinary POSIX rename keeps its unconditional semantics.
