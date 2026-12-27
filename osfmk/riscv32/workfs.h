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
 * Created by h0nda1337, 2026-12-27: bounded volatile desktop documents.
 * 2026-12-27: per-open-description Work directory notifications.
 * 2026-12-27: guarded namespace changes on the Work directory.
 */
#ifndef _RISCV32_WORKFS_H_
#define _RISCV32_WORKFS_H_

#include <machine/linux_initrd.h>
#include "unix_socket.h"

#define RV_WORK_PARENT "/home/guest/Desktop"
#define RV_WORK_NAME "Work"
#define RV_WORK_ROOT RV_WORK_PARENT "/" RV_WORK_NAME
#define RV_WORK_ROOT_INO 0x57000000U
#define RV_WORK_SLOTS 16U
#define RV_WORK_SIZE 16384U
#define RV_WORK_IO_MAX 4096U
#define RV_WORK_NAME_MAX (RISCV32_LINUX_INITRD_NAME_MAX - 1U)

#define RV_WORK_READ 1U
#define RV_WORK_WRITE 2U
#define RV_WORK_CREATE 4U
#define RV_WORK_EXCLUSIVE 8U
#define RV_WORK_TRUNCATE 16U
#define RV_WORK_TEMPORARY 32U

#define CARIBE_WORK_ABI 0x00010000U
#define CARIBE_WORK_PUBLISH 0x40505701U
#define CARIBE_WORK_MOVE 0x40905702U
#define CARIBE_WORK_REMOVE 0x40505703U

typedef struct {
	uint32_t ino, mode, size, links;
	uint64_t atime_ns, mtime_ns, ctime_ns;
} riscv32_work_stat_t;

void riscv32_work_init(void);
boolean_t riscv32_work_mounted(void);
boolean_t riscv32_work_path(const char *path);
boolean_t riscv32_work_root(const char *path);
uint32_t riscv32_work_stat(const char *path, uint32_t ino, riscv32_work_stat_t *info);
uint32_t riscv32_work_open(const char *path, uint32_t operation, uint32_t mode, uint32_t *ino);
void riscv32_work_close(uint32_t ino, boolean_t writable);
uint32_t riscv32_work_change(uint32_t request, uint32_t user_request);
uint32_t riscv32_work_watch_new(uint32_t id);
void riscv32_work_watch_release(uint32_t id);
uint32_t riscv32_work_watch_set(uint32_t id, uint32_t mask, uint32_t *wd);
uint32_t riscv32_work_watch_remove(uint32_t id, uint32_t wd);
uint32_t riscv32_work_watch_pending(uint32_t id);
uint32_t riscv32_work_watch_read(uint32_t id, boolean_t nonblock,
    const riscv32_unix_iovec_t *vec, uint32_t count, uint32_t *total);
uint32_t riscv32_work_publish(uint32_t ino, uint32_t user_request);
uint32_t riscv32_work_unlink(const char *path);
uint32_t riscv32_work_rename(const char *from, const char *to, boolean_t exclusive);
boolean_t riscv32_work_readlink(uint32_t ino, char *buf, uint32_t size);
boolean_t riscv32_work_next(uint32_t *index, char *name, uint32_t capacity, uint32_t *ino);
uint32_t riscv32_work_truncate(uint32_t ino, uint32_t size);
uint32_t riscv32_work_io(uint32_t ino, uint32_t *offset, const riscv32_unix_iovec_t *vec,
    uint32_t count, boolean_t writing, boolean_t append, uint32_t *total);
void riscv32_work_usage(uint32_t *used, uint32_t *opens, uint32_t *bytes);

#endif
