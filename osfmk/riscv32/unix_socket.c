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
 * Created by h0nda1337, 2026-12-26: unnamed AF_UNIX streams over XNU waits.
 */
#include <kern/debug.h>
#include <kern/lock.h>
#include <machine/copyio.h>
#include <machine/linux_process.h>
#include "io_wait.h"
#include "unix_socket.h"

#define LOCAL_PAIRS 8U
#define LOCAL_EBADF 9U
#define LOCAL_EAGAIN 11U
#define LOCAL_EFAULT 14U
#define LOCAL_EINVAL 22U
#define LOCAL_ENFILE 23U
#define LOCAL_EPIPE 32U
#define LOCAL_POLLIN 0x01U
#define LOCAL_POLLOUT 0x04U
#define LOCAL_POLLHUP 0x10U
#define LOCAL_POLLNVAL 0x20U
#define LOCAL_POLLRDHUP 0x2000U

#define LOCAL_MARKS 8U

typedef struct {
	uint32_t start, length;
	riscv32_unix_rights_t rights;
} local_mark_t;

typedef struct {
	uint32_t head, used;
	uint32_t first, count;
	local_mark_t marks[LOCAL_MARKS];
	uint8_t data[RV_UNIX_CAPACITY];
} local_queue_t;

typedef struct {
	uint32_t key, credentials[3];
	boolean_t open[2], read_shut[2], write_shut[2];
	local_queue_t input[2];
} local_pair_t;

/* A handle belongs to an OFD, not to a descriptor. Low bits encode
 * the slot and side, upper bits disambiguate recycled slots. */
static local_pair_t pairs[LOCAL_PAIRS];
static uint32_t generation;
static decl_simple_lock_data(, local_lock)

void
riscv32_unix_init(void)
{
	simple_lock_init(&local_lock, 0);
}

static local_pair_t *
lookup(uint32_t handle)
{
	local_pair_t *p = &pairs[(handle >> 1) % LOCAL_PAIRS];
	return p->key == (handle & ~1U) && p->open[handle & 1U] ? p : NULL;
}

uint32_t
riscv32_unix_pair(uint32_t pid, uint32_t uid, uint32_t gid,
    uint32_t handles[2])
{
	uint32_t slot, side;

	simple_lock(&local_lock);
	for (slot = 0; slot < LOCAL_PAIRS; slot++) {
		local_pair_t *p = &pairs[slot];
		if (p->open[0] || p->open[1]) continue;
		generation += 2U * LOCAL_PAIRS;
		if (!generation) generation = 2U * LOCAL_PAIRS;
		p->key = generation + 2U * slot;
		p->credentials[0] = pid;
		p->credentials[1] = uid;
		p->credentials[2] = gid;
		for (side = 0; side < 2; side++) {
			p->open[side] = TRUE;
			p->read_shut[side] = p->write_shut[side] = FALSE;
			p->input[side].head = p->input[side].used = 0;
			p->input[side].first = p->input[side].count = 0;
			handles[side] = p->key | side;
		}
		simple_unlock(&local_lock);
		return 0;
	}
	simple_unlock(&local_lock);
	return LOCAL_ENFILE;
}

static uint32_t
shut(uint32_t handle, uint32_t how, boolean_t closing)
{
	uint32_t side = handle & 1U;
	local_pair_t *p;
	riscv32_unix_rights_t drop[LOCAL_MARKS];
	uint32_t discard = 0;

	if (how > 2U) return LOCAL_EINVAL;
	simple_lock(&local_lock);
	p = lookup(handle);
	if (p) {
		if (how != 1U) {
			p->read_shut[side] = TRUE;
			local_queue_t *q = &p->input[side];
			q->used = 0;
			while (q->count) {
				drop[discard++] = q->marks[q->first].rights;
				q->first = (q->first + 1U) % LOCAL_MARKS;
				q->count--;
			}
		}
		if (how != 0U) p->write_shut[side] = TRUE;
		if (closing) p->open[side] = FALSE;
	}
	simple_unlock(&local_lock);
	if (!p) return LOCAL_EBADF;
	while (discard) riscv32_linux_unix_drop(&drop[--discard]);
	riscv32_io_notify();
	return 0;
}

void
riscv32_unix_close(uint32_t handle)
{
	if (shut(handle, 2U, TRUE)) panic("riscv32: stale socket handle");
}

uint32_t
riscv32_unix_shutdown(uint32_t handle, uint32_t how)
{
	return shut(handle, how, FALSE);
}

uint32_t
riscv32_unix_info(uint32_t handle, uint32_t *queued,
    uint32_t credentials[3])
{
	local_pair_t *p;

	simple_lock(&local_lock);
	p = lookup(handle);
	if (p) {
		if (queued) *queued = p->input[handle & 1U].used;
		if (credentials) {
			credentials[0] = p->credentials[0];
			credentials[1] = p->credentials[1];
			credentials[2] = p->credentials[2];
		}
	}
	simple_unlock(&local_lock);
	return p ? 0 : LOCAL_EBADF;
}

uint32_t
riscv32_unix_poll(uint32_t handle, uint32_t events)
{
	uint32_t side = handle & 1U, peer = side ^ 1U, result = 0;
	local_pair_t *p;

	simple_lock(&local_lock);
	p = lookup(handle);
	if (p) {
		boolean_t eof = p->read_shut[side] || p->write_shut[peer];
		boolean_t broken = p->write_shut[side] || p->read_shut[peer];
		if (eof || p->input[side].used) result |= events & LOCAL_POLLIN;
		if (eof) result |= events & LOCAL_POLLRDHUP;
		if (broken || p->input[peer].used < RV_UNIX_CAPACITY)
			result |= events & LOCAL_POLLOUT;
		if (eof && broken) result |= LOCAL_POLLHUP;
	} else result = LOCAL_POLLNVAL;
	simple_unlock(&local_lock);
	return result;
}

/* RV32 copyio walks resident pages and never sleeps. As for pipes, the
 * ring is locked across the bounded copies. Commit its cursors only after
 * every vector, including any wraparound, completed successfully. */
static uint32_t
copy_vectors(local_queue_t *q, boolean_t sending, riscv32_unix_io_t *io, uint32_t n)
{
	uint32_t pos = q->head, i;

	if (sending) pos = (pos + q->used) % RV_UNIX_CAPACITY;
	for (i = 0; i < io->count && n; i++) {
		uint32_t addr = io->vec[i].address, len = io->vec[i].length;
		if (len > n) len = n;
		while (len) {
			uint32_t chunk = RV_UNIX_CAPACITY - pos;
			if (chunk > len) chunk = len;
			if (sending ? riscv32_copyin(addr, q->data + pos, chunk) :
			    riscv32_copyout(q->data + pos, addr, chunk))
				return LOCAL_EFAULT;
			addr += chunk;
			pos = (pos + chunk) % RV_UNIX_CAPACITY;
			len -= chunk;
			n -= chunk;
		}
	}
	return n ? LOCAL_EINVAL : 0;
}

uint32_t
riscv32_unix_transfer(uint32_t handle, boolean_t sending, riscv32_unix_io_t *io)
{
	uint32_t side = handle & 1U, peer = side ^ 1U;
	uint32_t n, seq, error;
	local_pair_t *p;
	local_queue_t *q;
	const riscv32_unix_rights_t *record = NULL;

	io->done = 0;
	if (!io->length) return 0;
	for (;;) {
		seq = riscv32_io_sequence();
		simple_lock(&local_lock);
		p = lookup(handle);
		if (!p) {
			simple_unlock(&local_lock);
			return LOCAL_EBADF;
		}
		q = &p->input[sending ? peer : side];
		if (sending && (p->write_shut[side] || p->read_shut[peer])) {
			simple_unlock(&local_lock);
			return LOCAL_EPIPE;
		}
		n = sending ? RV_UNIX_CAPACITY - q->used : q->used;
		if (sending && io->rights.count && q->count == LOCAL_MARKS) n = 0;
		if (n) break;
		if (!sending && (p->read_shut[side] || p->write_shut[peer])) {
			simple_unlock(&local_lock);
			return 0;
		}
		simple_unlock(&local_lock);
		if (io->flags & RV_MSG_DONTWAIT) return LOCAL_EAGAIN;
		error = riscv32_io_wait(riscv32_linux_process_current(), seq, FALSE, 0);
		if (error) return error;
	}
	if (n > io->length) n = io->length;
	/* Deliver one rights record when the first byte of its send is
	 * reached. A recvmsg may include preceding plain data, but cannot
	 * cross the end of the marked send in that same call. */
	if (!sending && q->count) {
		local_mark_t *m = &q->marks[q->first];
		uint32_t offset = (m->start + RV_UNIX_CAPACITY - q->head) %
		    RV_UNIX_CAPACITY;
		if (offset < n) {
			record = &m->rights;
			if (n > offset + m->length) n = offset + m->length;
		}
	}
	error = copy_vectors(q, sending, io, n);
	if (!error && !sending)
		error = riscv32_linux_unix_deliver(io, record);
	if (!error) {
		io->done = n;
		if (sending) {
			if (io->rights.count) {
				local_mark_t *m = &q->marks[(q->first + q->count) % LOCAL_MARKS];
				m->start = (q->head + q->used) % RV_UNIX_CAPACITY;
				m->length = n;
				m->rights = io->rights;
				q->count++;
				io->rights.count = 0;
			}
			q->used += n;
		} else if (!(io->flags & RV_MSG_PEEK)) {
			if (record) {
				q->first = (q->first + 1U) % LOCAL_MARKS;
				q->count--;
			}
			q->head = (q->head + n) % RV_UNIX_CAPACITY;
			q->used -= n;
		}
	}
	simple_unlock(&local_lock);
	if (!error && !(io->flags & RV_MSG_PEEK)) riscv32_io_notify();
	return error;
}
