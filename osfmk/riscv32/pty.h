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
 * Created by h0nda1337, 2026-12-26: opt-in RV32 pseudoterminal pair.
 */
#ifndef _RISCV32_PTY_H_
#define _RISCV32_PTY_H_
#include <machine/tty.h>

void riscv32_pty_init(void);
boolean_t riscv32_pty_controls(uint32_t sid);
uint32_t riscv32_pty_open(boolean_t master, uint32_t master_key,
    uint32_t sid, uint32_t *key);
void riscv32_pty_ref(boolean_t master, uint32_t key);
void riscv32_pty_close(boolean_t master, uint32_t key);
uint32_t riscv32_pty_read(boolean_t master, uint32_t user, uint32_t len,
    boolean_t nonblocking, uint32_t *done);
uint32_t riscv32_pty_write(boolean_t master, uint32_t user, uint32_t len,
    boolean_t nonblocking, uint32_t *done);
uint32_t riscv32_pty_ioctl(boolean_t master, uint32_t request, uint32_t arg,
    uint32_t pid, uint32_t sid, uint32_t pgid);
uint32_t riscv32_pty_poll(boolean_t master, uint32_t events);
uint32_t riscv32_pty_sequence(void);
uint32_t riscv32_pty_wait(riscv32_linux_process_t *process,
    uint32_t expected, boolean_t timed, uint64_t deadline);

#endif
