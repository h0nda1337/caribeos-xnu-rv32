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
 * Created by h0nda1337, 2026-12-26: bounded local stream transport for the RV32 Linux ABI.
 */
#ifndef _RISCV32_UNIX_SOCKET_H_
#define _RISCV32_UNIX_SOCKET_H_
#include <mach/boolean.h>
#include <stdint.h>

#define RV_UNIX_IOV_MAX 16U
#define RV_UNIX_CAPACITY 8192U
#define RV_MSG_PEEK 0x02U
#define RV_MSG_DONTWAIT 0x40U
#define RV_MSG_NOSIGNAL 0x4000U

typedef struct {
	uint32_t address, length;
} riscv32_unix_iovec_t;

typedef struct {
	riscv32_unix_iovec_t vec[RV_UNIX_IOV_MAX];
	uint32_t count, length, flags, done;
} riscv32_unix_io_t;

void riscv32_unix_init(void);
uint32_t riscv32_unix_pair(uint32_t pid, uint32_t uid, uint32_t gid,
    uint32_t handles[2]);
void riscv32_unix_close(uint32_t handle);
uint32_t riscv32_unix_shutdown(uint32_t handle, uint32_t how);
uint32_t riscv32_unix_transfer(uint32_t handle, boolean_t sending,
    riscv32_unix_io_t *io);
uint32_t riscv32_unix_poll(uint32_t handle, uint32_t events);
uint32_t riscv32_unix_info(uint32_t handle, uint32_t *queued,
    uint32_t credentials[3]);

#endif
