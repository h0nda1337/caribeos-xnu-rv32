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
 * Created by h0nda1337, 2026-12-26: readiness, timer and event descriptors for the RV32 Linux ABI.
 */
#ifndef _RISCV32_IO_EVENTS_H_
#define _RISCV32_IO_EVENTS_H_
#include <machine/linux_process.h>

/* A watch uses (descriptor number, open description), not just the fd.
 * The target can outlive a particular fd via dup, fork or SCM_RIGHTS. */
typedef struct {
	uint32_t events;
	uint32_t padding;
	uint64_t data;
} rv_epoll_event_t;

typedef struct {
	uint64_t next;
	boolean_t other;
} rv_io_scan_t;

typedef struct {
	uint64_t pending;
	uint64_t next;
	uint64_t interval;
	boolean_t timer;
	boolean_t realtime;
	boolean_t semaphore;
} rv_counter_t;

typedef struct {
	uint32_t addr, bytes;
} rv_counter_part_t;

void riscv32_events_init(void);
void riscv32_counter_init(rv_counter_t *source, boolean_t timer,
    boolean_t semaphore, uint32_t value);
uint32_t riscv32_counter_io(rv_counter_t *source, boolean_t write,
    boolean_t nonblock, const rv_counter_part_t *parts, uint32_t count);
uint32_t riscv32_counter_poll(rv_counter_t *source, uint32_t events,
    rv_io_scan_t *scan);
uint32_t riscv32_timer_update(rv_counter_t *source, boolean_t absolute,
    const uint64_t *setting, uint32_t user_old, boolean_t time64);
uint32_t riscv32_epoll_new(uint32_t id);
void riscv32_epoll_release(uint32_t id);
uint32_t riscv32_epoll_ctl(uint32_t id, uint32_t op, uint32_t fd,
    uint32_t target, const rv_epoll_event_t *event);
uint32_t riscv32_epoll_scan(uint32_t id, uint32_t maxevents, uint32_t user,
    boolean_t peek, rv_io_scan_t *scan, uint32_t *ready);
uint32_t riscv32_linux_poll_id(uint32_t target, uint32_t events,
    rv_io_scan_t *scan);
#endif
