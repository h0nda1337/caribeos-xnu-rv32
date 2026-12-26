/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * https://opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * CARIBEOS MODIFICATION NOTICE
 * Created by h0nda1337, 2026-12-26: native pseudoterminal for Syllable.
 */
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <machine/copyio.h>
#include <machine/linux_signal.h>
#include <string.h>
#include "tty_line.h"
#include "pty.h"

#define PTY_OUT 8192U
#define PTY_EPERM 1U
#define PTY_EIO 5U
#define PTY_EBUSY 16U
#define PTY_EINVAL 22U
#define PTY_ENOTTY 25U
#define PTY_POLLIN 1U
#define PTY_POLLOUT 4U
#define PTY_POLLERR 8U
#define PTY_POLLHUP 16U

/* A single pair for the first graphical session. Counts refer to open file
 * descriptions, not descriptors: fork and dup already retain the same OFD. */
static struct {
	riscv32_tty_state_t tty;
	uint8_t out[PTY_OUT];
	uint32_t head, count;
	uint32_t masters, slaves, key;
	uint16_t winsize[4];
	boolean_t locked, connected;
} pair;
static uint32_t generation;
static uint32_t sequence;
static decl_simple_lock_data(, pair_lock)

void
riscv32_pty_init(void)
{
	simple_lock_init(&pair_lock, 0);
}

static void
notify(void)
{
	__sync_add_and_fetch(&sequence, 1U);
	thread_wakeup((event_t)&sequence);
}

uint32_t
riscv32_pty_sequence(void)
{
	return __sync_fetch_and_add(&sequence, 0U);
}

uint32_t
riscv32_pty_wait(riscv32_linux_process_t *p, uint32_t expected,
    boolean_t timed, uint64_t deadline)
{
	event_t saved;

	/* Signals wake the process's published channel. Arm the XNU wait
	 * before rechecking the sequence so data cannot race us to sleep. */
	simple_lock(&p->lock);
	saved = p->wait_channel;
	p->wait_channel = (event_t)&sequence;
	simple_unlock(&p->lock);
	if (!riscv32_linux_process_transition(p, RISCV32_LINUX_PROCESS_SLEEPING))
		panic("riscv32: PTY sleep");
	if (timed)
		assert_wait_deadline((event_t)&sequence, THREAD_UNINT, deadline);
	else
		assert_wait((event_t)&sequence, THREAD_UNINT);
	if (expected == riscv32_pty_sequence() &&
	    !riscv32_linux_signal_has_deliverable(p) &&
	    (!timed || mach_absolute_time() < deadline))
		thread_block(THREAD_CONTINUE_NULL);
	else
		(void)clear_wait(current_thread(), THREAD_AWAKENED);

	simple_lock(&p->lock);
	p->wait_channel = saved;
	simple_unlock(&p->lock);
	if (!riscv32_linux_process_transition(p, RISCV32_LINUX_PROCESS_RUNNABLE) ||
	    !riscv32_linux_process_transition(p, RISCV32_LINUX_PROCESS_RUNNING))
		panic("riscv32: PTY resume");
	return riscv32_linux_signal_has_deliverable(p) ? RISCV32_TTY_EINTR : 0U;
}

boolean_t
riscv32_pty_controls(uint32_t sid)
{
	boolean_t owns;

	simple_lock(&pair_lock);
	owns = sid != 0U && sid == pair.tty.session_id;
	simple_unlock(&pair_lock);
	return owns;
}

uint32_t
riscv32_pty_open(boolean_t master, uint32_t master_key, uint32_t sid, uint32_t *key)
{
	uint32_t error = 0U;

	simple_lock(&pair_lock);
	if (master) {
		if (pair.masters || pair.slaves) {
			error = PTY_EBUSY;
		} else {
			memset(&pair, 0, sizeof(pair));
			if (++generation == 0U) generation++;
			pair.key = generation;
			pair.masters = 1U;
			pair.locked = TRUE;
			pair.winsize[0] = 24;
			pair.winsize[1] = 80;
			riscv32_tty_set_default_termios(&pair.tty);
			pair.tty.echo_capacity = sizeof(pair.tty.echo);
		}
	} else if (!pair.masters || pair.locked) {
		error = PTY_EIO;
	} else if (master_key != pair.key && (!sid || sid != pair.tty.session_id)) {
		error = PTY_EPERM;
	} else {
		pair.slaves++;
		pair.connected = TRUE;
	}
	if (!error) *key = pair.key;
	simple_unlock(&pair_lock);
	if (!error) notify();
	return error;
}

void
riscv32_pty_ref(boolean_t master, uint32_t key)
{
	uint32_t *refs = master ? &pair.masters : &pair.slaves;
	simple_lock(&pair_lock);
	if (!key || key != pair.key || !*refs) panic("riscv32: stale PTY reference");
	(*refs)++;
	simple_unlock(&pair_lock);
}

void
riscv32_pty_close(boolean_t master, uint32_t key)
{
	uint32_t *refs = master ? &pair.masters : &pair.slaves;
	uint32_t pgid = 0U, sid = 0U;

	if (!key) return; /* An open that failed before attaching the OFD. */
	simple_lock(&pair_lock);
	if (key != pair.key || !*refs) panic("riscv32: PTY reference underflow");
	(*refs)--;
	if (!pair.masters && !pair.slaves) {
		memset(&pair, 0, sizeof(pair));
	} else if (master && !pair.masters) {
		pgid = pair.tty.foreground_pgid;
		sid = pair.tty.session_id;
	}
	simple_unlock(&pair_lock);
	notify();
	if (pgid && sid) (void)riscv32_tty_signal_group(pgid, sid, 1U);
}

static uint32_t
output_read_locked(uint32_t user, uint32_t len, uint32_t *done)
{
	uint8_t chunk[RISCV32_TTY_READ_CHUNK];
	uint32_t n = 0U;

	while (n < len && n < sizeof(chunk) && n < pair.count) {
		chunk[n] = pair.out[(pair.head + n) % PTY_OUT];
		n++;
	}
	if (riscv32_copyout(chunk, user, n)) return RISCV32_TTY_EFAULT;
	pair.head = (pair.head + n) % PTY_OUT;
	pair.count -= n;
	*done = n;
	return 0U;
}

uint32_t
riscv32_pty_read(boolean_t master, uint32_t user, uint32_t len,
    boolean_t nonblocking, uint32_t *done)
{
	riscv32_tty_state_t *t = &pair.tty;
	riscv32_linux_process_t *p = riscv32_linux_process_current();
	uint64_t deadline = 0U, interval;
	uint32_t expected, error, threshold, vtime, prev = 0U;
	boolean_t canonical, ready;

	*done = 0U;
	if (!len) return 0U;
	for (;;) {
		if (riscv32_linux_signal_has_deliverable(p)) return RISCV32_TTY_EINTR;
		simple_lock(&pair_lock);
		if (master) {
			if (pair.count || (pair.connected && !pair.slaves)) {
				error = pair.count ? output_read_locked(user, len, done) : PTY_EIO;
				simple_unlock(&pair_lock);
				if (*done) notify();
				return error;
			}
		} else {
			canonical = (riscv32_tty_get_u32(t->termios, 12U) &
			    RISCV32_TTY_LFLAG_ICANON) != 0U;
			threshold = t->termios[RISCV32_TTY_CC_OFFSET + RISCV32_TTY_CC_VMIN];
			vtime = t->termios[RISCV32_TTY_CC_OFFSET + RISCV32_TTY_CC_VTIME];
			if (threshold > len) threshold = len;
			ready = canonical ? (t->input_count || t->eof_pending) :
			    (t->input_count >= (threshold ? threshold : 1U) ||
			    (!threshold && !vtime) || (nonblocking && t->input_count));
			if (ready || !pair.masters || (deadline && mach_absolute_time() >= deadline)) {
				error = 0U;
				if (t->input_count)
					error = riscv32_tty_copy_ready_locked(t, user, len, done);
				else if (t->eof_pending) t->eof_pending--;
				simple_unlock(&pair_lock);
				if (!error) notify();
				return error;
			}
			if (!canonical && vtime && (!threshold || t->input_count)) {
				if (!deadline || (threshold && t->input_count != prev)) {
					nanoseconds_to_absolutetime((uint64_t)vtime * 100000000ULL,
					    &interval);
					clock_absolutetime_interval_to_deadline(interval, &deadline);
					prev = t->input_count;
				}
			} else deadline = 0U;
		}
		expected = riscv32_pty_sequence();
		simple_unlock(&pair_lock);
		if (nonblocking) return RISCV32_TTY_EAGAIN;
		error = riscv32_pty_wait(p, expected, deadline != 0U, deadline);
		if (error) return error;
	}
}

static void
output_put_locked(uint8_t byte)
{
	pair.out[(pair.head + pair.count) % PTY_OUT] = byte;
	pair.count++;
}

/* Reserve room for the full echo of a line kill. Never consume a key if
 * either its canonical commit or its echo would overflow the other end. */
static boolean_t
input_space_locked(void)
{
	riscv32_tty_state_t *t = &pair.tty;
	uint32_t lflag = riscv32_tty_get_u32(t->termios, 12U);
	uint32_t echo = 4U;
	uint32_t need = 1U;
	if (lflag & RISCV32_TTY_LFLAG_ICANON) {
		need += t->line_count;
		if (3U * t->line_count > echo) echo = 3U * t->line_count;
	}
	return !t->eof_pending && need <= RISCV32_TTY_INPUT_SIZE - t->input_count &&
	    (!(lflag & RISCV32_TTY_LFLAG_ECHO) || echo <= PTY_OUT - pair.count);
}

uint32_t
riscv32_pty_write(boolean_t master, uint32_t user, uint32_t len,
    boolean_t nonblocking, uint32_t *done)
{
	riscv32_linux_process_t *p = riscv32_linux_process_current();
	riscv32_tty_state_t *t = &pair.tty;
	uint8_t chunk[128];
	uint32_t n, i, expected, error, sig, sid, pgid, oflag;
	boolean_t cr;

	*done = 0U;
	while (*done < len) {
		n = len - *done;
		if (n > sizeof(chunk)) n = sizeof(chunk);
		if (riscv32_copyin(user + *done, chunk, n))
			return *done ? 0U : RISCV32_TTY_EFAULT;
		simple_lock(&pair_lock);
		if (master ? (!pair.slaves && pair.connected) : !pair.masters) {
			simple_unlock(&pair_lock);
			return *done ? 0U : PTY_EIO;
		}
		sig = sid = pgid = 0U;
		oflag = riscv32_tty_get_u32(t->termios, 4U);
		for (i = 0; i < n && !sig; i++) {
			if (master) {
				if (!input_space_locked()) break;
				(void)riscv32_tty_receive_locked(t, chunk[i], &sig, &pgid, &sid);
				while (t->echo_count) {
					output_put_locked(t->echo[t->echo_head]);
					t->echo_head = (t->echo_head + 1U) % t->echo_capacity;
					t->echo_count--;
				}
			} else {
				cr = chunk[i] == '\n' &&
				    (oflag & (RISCV32_TTY_OFLAG_OPOST | RISCV32_TTY_OFLAG_ONLCR)) ==
				    (RISCV32_TTY_OFLAG_OPOST | RISCV32_TTY_OFLAG_ONLCR);
				if (PTY_OUT - pair.count < (cr ? 2U : 1U)) break;
				if (cr) output_put_locked('\r');
				output_put_locked(chunk[i]);
			}
		}
		expected = riscv32_pty_sequence();
		simple_unlock(&pair_lock);
		if (i) {
			*done += i;
			notify();
			if (sig && pgid && sid) (void)riscv32_tty_signal_group(pgid, sid, sig);
			continue;
		}
		if (*done) break;
		if (nonblocking) return RISCV32_TTY_EAGAIN;
		error = riscv32_pty_wait(p, expected, FALSE, 0U);
		if (error) return error;
	}
	return 0U;
}

uint32_t
riscv32_pty_poll(boolean_t master, uint32_t events)
{
	uint32_t result = 0;
	simple_lock(&pair_lock);
	if (master) {
		if (pair.count) result |= events & PTY_POLLIN;
		if (pair.connected && !pair.slaves) result |= PTY_POLLHUP;
		else if (input_space_locked()) result |= events & PTY_POLLOUT;
	} else {
		if (pair.tty.input_count || pair.tty.eof_pending) result |= events & PTY_POLLIN;
		if (!pair.masters) result |= PTY_POLLHUP | PTY_POLLERR;
		else if (pair.count <= PTY_OUT - 2U) result |= events & PTY_POLLOUT;
	}
	simple_unlock(&pair_lock);
	return result;
}

/* RV32 Linux ioctl numbers from the guest's musl bits/ioctl.h. */
#define PTY_TCGETS     0x5401U
#define PTY_TCSETS     0x5402U
#define PTY_TCSETSW    0x5403U
#define PTY_TCSETSF    0x5404U
#define PTY_TIOCSCTTY  0x540eU
#define PTY_TIOCGPGRP  0x540fU
#define PTY_TIOCSPGRP  0x5410U
#define PTY_TIOCGWINSZ 0x5413U
#define PTY_TIOCSWINSZ 0x5414U
#define PTY_FIONREAD   0x541bU
#define PTY_TIOCGSID   0x5429U
#define PTY_TIOCGPTN   0x80045430U
#define PTY_TIOCSPTLCK 0x40045431U
#define PTY_TIOCGPTLCK 0x80045439U

uint32_t
riscv32_pty_ioctl(boolean_t master, uint32_t request, uint32_t arg,
    uint32_t pid, uint32_t sid, uint32_t pgid)
{
	riscv32_tty_state_t *t = &pair.tty;
	uint32_t value = 0U, error = 0U, size = 0U, signal_sid = 0U, signal_pgid = 0U;
	uint8_t buf[RISCV32_TTY_TERMIOS_SIZE];
	uint16_t winsize[4];
	boolean_t changed = FALSE;

	if (request == PTY_TIOCSPTLCK || request == PTY_TIOCSPGRP) {
		if (riscv32_copyin(arg, &value, sizeof(value))) return RISCV32_TTY_EFAULT;
		if (request == PTY_TIOCSPGRP &&
		    (!value || !riscv32_linux_process_group_exists(value, sid))) return PTY_EPERM;
	} else if (request == PTY_TIOCSWINSZ) {
		if (riscv32_copyin(arg, winsize, sizeof(winsize))) return RISCV32_TTY_EFAULT;
	} else if (request == PTY_TCSETS || request == PTY_TCSETSW || request == PTY_TCSETSF) {
		if (riscv32_copyin(arg, buf, sizeof(buf))) return RISCV32_TTY_EFAULT;
	}

	simple_lock(&pair_lock);
	switch (request) {
	case PTY_TIOCGPTN:
	case PTY_TIOCGPTLCK:
		if (!master) error = PTY_ENOTTY;
		else {
			value = request == PTY_TIOCGPTN ? 0U : (uint32_t)pair.locked;
			size = sizeof(value);
		}
		break;
	case PTY_TIOCSPTLCK:
		if (!master) error = PTY_ENOTTY;
		else pair.locked = value != 0U;
		break;
	case PTY_TIOCSCTTY:
		if (master || arg || !sid || pid != sid || !pair.masters ||
		    (t->session_id && t->session_id != sid)) error = PTY_EPERM;
		else {
			t->session_id = sid;
			t->foreground_pgid = pgid;
		}
		break;
	case PTY_TIOCGPGRP:
	case PTY_TIOCGSID:
		if (!master && (!t->session_id || t->session_id != sid)) error = PTY_ENOTTY;
		else {
			value = request == PTY_TIOCGSID ? t->session_id : t->foreground_pgid;
			size = sizeof(value);
		}
		break;
	case PTY_TIOCSPGRP:
		if (master || !sid || t->session_id != sid) error = PTY_ENOTTY;
		else t->foreground_pgid = value;
		break;
	case PTY_TCGETS:
		size = sizeof(t->termios);
		memcpy(buf, t->termios, size);
		break;
	case PTY_TCSETS:
	case PTY_TCSETSW:
	case PTY_TCSETSF:
		memcpy(t->termios, buf, sizeof(t->termios));
		if (request == PTY_TCSETSF) {
			t->input_head = t->input_tail = t->input_count = 0U;
			t->line_count = t->eof_pending = 0U;
			memset(t->input_eol, 0, sizeof(t->input_eol));
		}
		changed = TRUE;
		break;
	case PTY_TIOCGWINSZ:
		size = sizeof(pair.winsize);
		memcpy(buf, pair.winsize, size);
		break;
	case PTY_TIOCSWINSZ:
		if (winsize[0] != pair.winsize[0] || winsize[1] != pair.winsize[1] ||
		    winsize[2] != pair.winsize[2] || winsize[3] != pair.winsize[3]) {
			memcpy(pair.winsize, winsize, sizeof(pair.winsize));
			signal_sid = t->session_id;
			signal_pgid = t->foreground_pgid;
		}
		break;
	case PTY_FIONREAD:
		value = master ? pair.count : t->input_count;
		size = sizeof(value);
		break;
	default:
		error = PTY_ENOTTY;
		break;
	}
	simple_unlock(&pair_lock);
	if (signal_pgid && signal_sid)
		(void)riscv32_tty_signal_group(signal_pgid, signal_sid, 28U);
	if (changed) notify();
	if (!error && size) {
		if (size == sizeof(value)) memcpy(buf, &value, size);
		if (riscv32_copyout(buf, arg, size)) error = RISCV32_TTY_EFAULT;
	}
	return error;
}
