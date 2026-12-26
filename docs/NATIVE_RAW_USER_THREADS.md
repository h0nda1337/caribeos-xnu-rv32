# Native Raw User Threads

The `develop/syllable-native-v0.2` checkpoint adds an opt-in shared-task
RV32 U-mode thread backend. It is not pthread, threaded musl/GNU TLS or
complete Syllable AppServer support. Workers remain bound to CPU0.

`osfmk/riscv32/native_thread.c` calls actual XNU `thread_create` on the
owning task, initializes independent saved registers/user stack/raw TP,
checks the active shared pmap, and enters U-mode. The existing scheduler
owns each kernel stack and wait state. START, CANCEL, JOIN and EXIT use
generation-tagged owner-checked records. JOIN waits for the generic reaper's
final thread deallocation notification before permitting slot/stack reuse.
Process exit reaps extra threads before tearing down shared descriptors/VM.

Native semaphore worker waits do not transition the main thread's Linux
process state; holder identity distinguishes the actual worker. The
user-return path takes timer preemption only for this opted-in profile,
and a raw worker's fault does not fabricate a main-thread signal frame.
No thread runs on the secondary user CPU by implication of kernel SMP.

The `native-threads` boot option is mandatory for CREATE. Without it,
CREATE returns ENOTSUP without allocating. Raw workers intentionally use
native ECALLs and no libc/C++ thread runtime. Ordinary worker Linux syscalls
return ENOTSUP, except thread EXIT. Main fork/exec/VM mutations return EBUSY
while raw-thread records exist; normal single-thread Linux paths remain
unchanged. A callback must explicitly EXIT; returning through an unset RA
is a user fault, not a successful exit trampoline.

The runtime retains progressive A-D and default-off gates: 309 actual
create/reaper pairs, 256 reuse cycles, 10,000 same-pmap semaphore ping-pongs,
timer cancellation and 16 owner-exit cycles. Complete strict-ISA evidence
requires separate UP/SMP/OpenSBI/SecureSBI results, existing dependency/Bash/
graphics gates, process regression and byte-identical recompilation of the
eight changed kernel C units. These results do not establish libc or GNU
per-thread TLS. See the companion runtime's
[thread contract and runners](https://github.com/h0nda1337/caribeos-runtime-rv32/blob/develop/syllable-native-v0.2/docs/SYLLABLE_NATIVE_THREADS.md).

Kernel additions/modifications remain APSL-2.0. Existing XNU/third-party
notices and the technical `tranche-201-stage2-complete` tag are preserved.
No Linux kernel, RV64 substitute, Wayland or X11 server is introduced.

## Private Futex Follow-Up

An independent `native-futex` boot option now enables real private WAIT/WAKE
for syscall 98/time32 and 422/time64, including raw workers. Default worker
syscall denial is unchanged without that option. A pmap/address-keyed queue
arms XNU waits while holding the same RV32A lock as bounded WAKE. Relative
timeouts, cancellation and owner teardown remove actual wait records; owner
exit asserts zero queued references before releasing VM. Shared/PI/bitset/
requeue futex operations remain ENOSYS, not success stubs. This exception to
the raw syscall boundary does not enable pthread, clear-tid or threaded TLS.
See the companion [private futex gates](https://github.com/h0nda1337/caribeos-runtime-rv32/blob/develop/syllable-native-v0.2/docs/SYLLABLE_PRIVATE_FUTEX.md).

## Concurrent GUI clients

THREAD_STATS retains the global live count and heap totals. Bit 1 of
HEAP_FEATURE indicates two additional owner-only results: reserved[0]
counts unreaped native workers (including suspended ones) and reserved[1]
sums their active allocator scopes. Both are sampled with the thread
queue lock held. These words still have to be zero on input; THREAD_CLOCK
keeps its own timestamp layout. Bit 0 still controls heap availability.

This lets each process switch its own musl allocator into locking mode
before launching its first worker even when AppServer is already running.
It does not grant the caller control of another client's workers. Creating
a worker with its controller's TLS pointer remains forbidden. The matching
runtime tests exercise that rejection, policy changes during suspension,
concurrent allocator activity, deferred cancellation and owner teardown.

## Controller PTY

The separate `native-pty` opt-in exposes one locked `/dev/ptmx` pair to
process controllers. It does not make Linux FD calls available on raw
Window workers. A controller can open the master, unlock it, open
`/dev/pts/0` and fork **before** starting workers. The child starts its
own session, attaches the slave with TIOCSCTTY and execs its shell. The
serial console stays independent. Master ownership or membership in the
controlling session is required to reopen an unlocked slave.

OFD lifetime controls hangup; dup/fork do not create additional endpoints.
The UART and slave share the line discipline functions, not buffers,
termios, foreground group or locks. The pair uses a sequence and an XNU
wait channel, with deadline-based raw reads and pselect/ppoll. Mixed
descriptor sets recheck non-PTY sources at bounded intervals. This is
not a devpts filesystem, a multiplexer for many terminals, or a complete
job-control implementation. Run the matching runtime's `pty-check` mode
against a rebuilt self-image kernel.
