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
 * Created by h0nda1337, 2026-12-26: level-triggered poll sets and per-description counters.
 */
#include <kern/clock.h>
#include <kern/lock.h>
#include <machine/copyio.h>
#include <machine/timer.h>
#include "io_wait.h"
#include "io_events.h"

#define EV_ENOENT 2U
#define EV_EBADF 9U
#define EV_EAGAIN 11U
#define EV_EFAULT 14U
#define EV_EEXIST 17U
#define EV_EINVAL 22U
#define EV_ENFILE 23U
#define EV_ENOSPC 28U
#define EV_EOVERFLOW 75U
#define EV_ENOTSUP 95U
#define EV_IN 0x01U
#define EV_OUT 0x04U
#define EV_ONESHOT (1U << 30)
#define EV_SUPPORTED (EV_ONESHOT | 0x2000U | 0x1fU)
#define EV_SETS 16U
#define EV_WATCHES 32U
#define EV_SEC 1000000000ULL

typedef struct {
	uint32_t target, fd;
	rv_epoll_event_t event;
	boolean_t disabled;
} watch_t;

typedef struct {
	uint32_t id, cursor;
	watch_t watches[EV_WATCHES];
} set_t;

static set_t sets[EV_SETS];
static simple_lock_data_t set_lock, counter_lock;

void
riscv32_events_init(void)
{
	simple_lock_init(&set_lock, 0);
	simple_lock_init(&counter_lock, 0);
}

void
riscv32_counter_init(rv_counter_t *source, boolean_t timer,
    boolean_t semaphore, uint32_t value)
{
	/* Called before the creating syscall publishes the descriptor. */
	*source = (rv_counter_t){ .timer = timer, .semaphore = semaphore,
	    .realtime = timer && value == 0, .pending = timer ? 0 : value };
}

static uint64_t
saturating_add(uint64_t a, uint64_t b)
{
	return UINT64_MAX - a < b ? UINT64_MAX : a + b;
}

/* Expirations accrue without a periodic interrupt. A sleeping reader
 * arms XNU's wait deadline at the earliest requested expiration. */
static uint64_t
advance(rv_counter_t *source)
{
	uint64_t now = source->realtime ? riscv32_realtime_ns() : mach_absolute_time();
	uint64_t period = source->interval, steps;
	if (source->next && now >= source->next) {
		steps = period ? 1 + (now - source->next) / period : 1;
		source->pending = saturating_add(source->pending, steps);
		if (!period || steps > (UINT64_MAX - source->next) / period)
			source->next = 0;
		else
			source->next += steps * period;
	}
	return now;
}

static void
update_deadline(const rv_counter_t *source, uint64_t now, rv_io_scan_t *scan)
{
	uint64_t next = source->next;
	if (!next) return;
	if (source->realtime)
		next = saturating_add(mach_absolute_time(), next - now);
	if (!scan->next || next < scan->next) scan->next = next;
}

uint32_t
riscv32_timer_update(rv_counter_t *source, boolean_t absolute,
    const uint64_t *setting, uint32_t user_old, boolean_t time64)
{
	uint64_t old[4], now, remaining;
	uint32_t old32[4], i, error = 0;
	simple_lock(&counter_lock);
	now = advance(source);
	if (user_old) {
		remaining = source->next ? source->next - now : 0;
		old[0] = source->interval / EV_SEC;
		old[1] = source->interval % EV_SEC;
		old[2] = remaining / EV_SEC;
		old[3] = remaining % EV_SEC;
		if (time64) {
			if (riscv32_copyout(old, user_old, sizeof(old))) error = EV_EFAULT;
		} else if (old[0] > INT32_MAX || old[2] > INT32_MAX) {
			error = EV_EOVERFLOW;
		} else {
			for (i = 0; i < 4; i++) old32[i] = (uint32_t)old[i];
			if (riscv32_copyout(old32, user_old, sizeof(old32))) error = EV_EFAULT;
		}
	}
	if (setting && !error) {
		source->pending = 0;
		source->interval = setting[0];
		source->next = !setting[1] || absolute ? setting[1] :
		    saturating_add(now, setting[1]);
	}
	simple_unlock(&counter_lock);
	if (setting && !error) riscv32_io_notify();
	return error;
}

uint32_t
riscv32_counter_poll(rv_counter_t *source, uint32_t events,
    rv_io_scan_t *scan)
{
	uint32_t ready = 0;
	simple_lock(&counter_lock);
	if (source->timer && (events & EV_IN)) {
		uint64_t now = advance(source);
		update_deadline(source, now, scan);
	}
	if (source->pending) ready |= events & EV_IN;
	if (!source->timer && source->pending < UINT64_MAX - 1)
		ready |= events & EV_OUT;
	simple_unlock(&counter_lock);
	return ready;
}

static uint32_t
transfer(const rv_counter_part_t *parts, uint32_t count, boolean_t write,
    uint64_t *value)
{
	uint32_t i, offset = 0;
	uint8_t *p = (uint8_t *)value;
	for (i = 0; i < count; i++) {
		uint32_t length = parts[i].bytes;
		if (length > sizeof(*value) - offset) return EV_EINVAL;
		if (write ? riscv32_copyin(parts[i].addr, p + offset, length) :
		    riscv32_copyout(p + offset, parts[i].addr, length))
			return EV_EFAULT;
		offset += length;
	}
	return offset == sizeof(*value) ? 0 : EV_EINVAL;
}

uint32_t
riscv32_counter_io(rv_counter_t *source, boolean_t write,
    boolean_t nonblock, const rv_counter_part_t *parts, uint32_t count)
{
	uint32_t error, sequence;
	uint64_t value = 0;
	if (write) {
		if (source->timer) return EV_EINVAL;
		error = transfer(parts, count, TRUE, &value);
		if (error) return error;
		if (value == UINT64_MAX) return EV_EINVAL;
	}
	for (;;) {
		rv_io_scan_t scan = {0};
		sequence = riscv32_io_sequence();
		simple_lock(&counter_lock);
		if (source->timer) {
			uint64_t now = advance(source);
			update_deadline(source, now, &scan);
		}
		if (write && value <= UINT64_MAX - 1 - source->pending) {
			source->pending += value;
			error = 0;
		} else if (!write && source->pending) {
			value = source->semaphore ? 1 : source->pending;
			error = transfer(parts, count, FALSE, &value);
			if (!error) source->pending -= value;
		} else {
			error = EV_EAGAIN;
		}
		simple_unlock(&counter_lock);
		if (!error) riscv32_io_notify();
		if (error != EV_EAGAIN || nonblock) return error;
		error = riscv32_io_wait(riscv32_linux_process_current(), sequence,
		    scan.next != 0, scan.next);
		if (error) return error;
	}
}

/* Lock order: set -> OFD pool -> (released) -> individual sources.
 * A retiring OFD is unpublished before taking set_lock. It cannot be
 * finalized or recycled until its watches have been removed under it. */
static set_t *
find_set(uint32_t id)
{
	uint32_t i;
	for (i = 0; i < EV_SETS; i++)
		if (sets[i].id == id) return &sets[i];
	return NULL;
}

uint32_t
riscv32_epoll_new(uint32_t id)
{
	set_t *set;
	simple_lock(&set_lock);
	set = find_set(0);
	if (set) {
		set->cursor = 0;
		set->id = id;
	}
	simple_unlock(&set_lock);
	return set ? 0 : EV_ENFILE;
}

void
riscv32_epoll_release(uint32_t id)
{
	uint32_t i, j;
	boolean_t changed = FALSE;
	simple_lock(&set_lock);
	for (i = 0; i < EV_SETS; i++) {
		set_t *set = &sets[i];
		if (!set->id) continue;
		for (j = 0; j < EV_WATCHES; j++) {
			watch_t *watch = &set->watches[j];
			if (set->id == id || watch->target == id) {
				watch->target = 0;
				changed = TRUE;
			}
		}
		if (set->id == id) set->id = 0;
	}
	simple_unlock(&set_lock);
	if (changed) riscv32_io_notify();
}

uint32_t
riscv32_epoll_ctl(uint32_t id, uint32_t op, uint32_t fd,
    uint32_t target, const rv_epoll_event_t *event)
{
	uint32_t i, error = 0;
	set_t *set;
	watch_t *watch = NULL, *free = NULL;
	if (op < 1 || op > 3 || id == target) return EV_EINVAL;
	if (op != 2 && (event->events & ~EV_SUPPORTED)) return EV_ENOTSUP;
	simple_lock(&set_lock);
	set = find_set(id);
	if (!set) {
		error = EV_EBADF;
		goto out;
	}
	for (i = 0; i < EV_WATCHES; i++) {
		watch_t *w = &set->watches[i];
		if (!w->target && !free) free = w;
		if (w->target == target && w->fd == fd) {
			watch = w;
			break;
		}
	}
	if (op == 1 && watch) error = EV_EEXIST;
	else if (op != 1 && !watch) error = EV_ENOENT;
	else if (op == 1 && !free) error = EV_ENOSPC;
	else if (op == 2) watch->target = 0;
	else {
		if (!watch) watch = free;
		watch->target = target;
		watch->fd = fd;
		watch->event = *event;
		watch->disabled = FALSE;
	}
out:
	simple_unlock(&set_lock);
	if (!error) riscv32_io_notify();
	return error;
}

uint32_t
riscv32_epoll_scan(uint32_t id, uint32_t maxevents, uint32_t user,
    boolean_t peek, rv_io_scan_t *scan, uint32_t *ready)
{
	rv_epoll_event_t events[EV_WATCHES];
	uint8_t slots[EV_WATCHES];
	uint32_t i, n = 0, error = 0;
	set_t *set;
	simple_lock(&set_lock);
	set = find_set(id);
	if (!set) {
		error = EV_EBADF;
		goto out;
	}
	for (i = 0; i < EV_WATCHES && n < maxevents; i++) {
		uint32_t slot = (set->cursor + i) % EV_WATCHES;
		watch_t *w = &set->watches[slot];
		uint32_t revents;
		if (!w->target || w->disabled) continue;
		revents = riscv32_linux_poll_id(w->target,
		    w->event.events & ~EV_ONESHOT, scan);
		if (!revents) continue;
		slots[n] = (uint8_t)slot;
		events[n++] = (rv_epoll_event_t){revents, 0, w->event.data};
	}
	/* Polling an epfd, or a failed copyout, must not consume a one-shot
	 * registration or advance the round-robin cursor. */
	if (!peek && n) {
		if (riscv32_copyout(events, user, n * sizeof(*events))) {
			error = EV_EFAULT;
			goto out;
		}
		for (i = 0; i < n; i++) {
			watch_t *w = &set->watches[slots[i]];
			if (w->event.events & EV_ONESHOT) w->disabled = TRUE;
		}
		set->cursor = (slots[n - 1] + 1U) % EV_WATCHES;
	}
out:
	simple_unlock(&set_lock);
	*ready = n;
	return error;
}
