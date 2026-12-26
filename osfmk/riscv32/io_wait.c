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
 * Created by h0nda1337, 2026-12-26: shared readiness channel for user descriptors.
 */
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <machine/linux_signal.h>
#include "io_wait.h"

static uint32_t sequence;

void
riscv32_io_notify(void)
{
	__sync_add_and_fetch(&sequence, 1U);
	thread_wakeup((event_t)&sequence);
}

uint32_t
riscv32_io_sequence(void)
{
	return __sync_fetch_and_add(&sequence, 0U);
}

uint32_t
riscv32_io_wait(riscv32_linux_process_t *p, uint32_t expected,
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
		panic("riscv32: descriptor sleep");
	if (timed)
		assert_wait_deadline((event_t)&sequence, THREAD_UNINT, deadline);
	else
		assert_wait((event_t)&sequence, THREAD_UNINT);
	if (expected == riscv32_io_sequence() &&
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
		panic("riscv32: descriptor resume");
	return riscv32_linux_signal_has_deliverable(p) ? 4U /* EINTR */ : 0U;
}
