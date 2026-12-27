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
 */
#include <kern/lock.h>
#include <kern/misc_protos.h>
#include <machine/bootinfo.h>
#include <machine/copyio.h>
#include <machine/timer.h>
#include <string.h>
#include "workfs.h"

#define WF_ENOENT 2U
#define WF_ESTALE 116U
#define WF_EBADF 9U
#define WF_EACCES 13U
#define WF_EFAULT 14U
#define WF_EBUSY 16U
#define WF_EEXIST 17U
#define WF_EISDIR 21U
#define WF_EINVAL 22U
#define WF_EFBIG 27U
#define WF_ENOSPC 28U
#define WF_ENAMETOOLONG 36U
#define WF_REG 0100000U
#define WF_DIR 0040000U

/* One flat, volatile mount. A directory link and each open description
 * independently keep a node alive; dup, fork and SCM_RIGHTS share the OFD.
 * Lock order is OFD -> work. Never take an OFD or pool lock from here. */
typedef struct {
	riscv32_work_stat_t st;
	uint32_t opens;
	char name[RV_WORK_NAME_MAX + 1U];
	uint8_t bytes[RV_WORK_SIZE];
} work_node_t;

static simple_lock_data_t work_lock;
static boolean_t mounted;
static work_node_t nodes[RV_WORK_SLOTS];
static riscv32_work_stat_t root;
static uint32_t sequence = RV_WORK_ROOT_INO;
static uint8_t staging[RV_WORK_IO_MAX];

static boolean_t
requested(void)
{
	const char *args = riscv32_boot_args()->CommandLine;
	const char token[] = "native-work";

	while (*args) {
		const char *start;
		while (*args == ' ' || *args == '\t') ++args;
		start = args;
		while (*args && *args != ' ' && *args != '\t') ++args;
		if ((uint32_t)(args - start) == sizeof(token) - 1U &&
		    !strncmp(start, token, sizeof(token) - 1U))
			return TRUE;
	}
	return FALSE;
}

void
riscv32_work_init(void)
{
	riscv32_linux_initrd_file_t file;

	simple_lock_init(&work_lock, 0);
	if (!requested() || !riscv32_linux_initrd_dir_exists(RV_WORK_PARENT) ||
	    riscv32_linux_initrd_lookup(RV_WORK_ROOT, &file) ||
	    riscv32_linux_initrd_dir_exists(RV_WORK_ROOT))
		return;
	root.ino = RV_WORK_ROOT_INO;
	root.links = 2;
	root.mode = WF_DIR | 0700U;
	root.atime_ns = root.mtime_ns = root.ctime_ns = riscv32_realtime_ns();
	mounted = TRUE;
}

boolean_t
riscv32_work_mounted(void)
{
	return mounted;
}

boolean_t
riscv32_work_root(const char *path)
{
	return mounted && !strcmp(path, RV_WORK_ROOT);
}

boolean_t
riscv32_work_path(const char *path)
{
	const uint32_t len = sizeof(RV_WORK_ROOT) - 1U;
	return mounted && !strncmp(path, RV_WORK_ROOT, len) &&
	    (path[len] == '/' || !path[len]);
}

static uint32_t
validate_name(const char *p)
{
	uint32_t i;

	if (!*p || !strcmp(p, ".") || !strcmp(p, "..")) return WF_EINVAL;
	for (i = 0; p[i]; ++i) {
		if (p[i] == '/') return WF_ENOENT;
		if ((uint8_t)p[i] < 32U || p[i] == 127 || p[i] == '\\') return WF_EINVAL;
		if (i == RV_WORK_NAME_MAX) return WF_ENAMETOOLONG;
	}
	return 0;
}

/* All paths arrive canonicalized by resolve_path_at(). */
static uint32_t
leaf(const char *path, const char **name)
{
	if (!riscv32_work_path(path)) return WF_ENOENT;
	if (riscv32_work_root(path)) return WF_EISDIR;
	*name = path + sizeof(RV_WORK_ROOT);
	return validate_name(*name);
}


static work_node_t *
lookup(const char *name)
{
	uint32_t i;
	for (i = 0; i < RV_WORK_SLOTS; ++i)
		if (nodes[i].st.links && !strcmp(nodes[i].name, name)) return &nodes[i];
	return NULL;
}

static work_node_t *
by_ino(uint32_t ino)
{
	uint32_t i;
	if (ino)
		for (i = 0; i < RV_WORK_SLOTS; ++i)
			if (nodes[i].st.ino == ino) return &nodes[i];
	return NULL;
}

static void
drop_link(work_node_t *node)
{
	node->st.links = 0;
	node->st.ctime_ns = root.mtime_ns = root.ctime_ns = riscv32_realtime_ns();
	if (!node->opens) memset(node, 0, sizeof(*node));
}

/* A content change always advances the optimistic concurrency token, even
 * on a coarse RTC, a backwards adjustment or eventual inode reuse. */
static void
modified(work_node_t *node)
{
	static uint64_t last;
	uint64_t now = riscv32_realtime_ns();
	last = now > last ? now : last + 1U;
	node->st.ctime_ns = node->st.mtime_ns = last;
}

static void
resize(work_node_t *node, uint32_t size)
{
	if (size < node->st.size)
		memset(node->bytes + size, 0, node->st.size - size);
	node->st.size = size;
	modified(node);
}

uint32_t
riscv32_work_stat(const char *path, uint32_t ino, riscv32_work_stat_t *info)
{
	const char *name = NULL;
	uint32_t error;
	work_node_t *node;

	if (!mounted) return WF_ENOENT;
	if (path && !riscv32_work_root(path)) {
		error = leaf(path, &name);
		if (error) return error;
	} else if (path) {
		ino = RV_WORK_ROOT_INO;
	}
	simple_lock(&work_lock);
	node = name ? lookup(name) : by_ino(ino);
	error = ino == RV_WORK_ROOT_INO || node ? 0 : WF_ENOENT;
	if (!error && info) *info = node ? node->st : root;
	simple_unlock(&work_lock);
	return error;
}

uint32_t
riscv32_work_open(const char *path, uint32_t op, uint32_t mode, uint32_t *ino)
{
	const char *name = NULL;
	uint32_t i, error = 0;
	work_node_t *node;

	if (op & RV_WORK_TEMPORARY) {
		if (!riscv32_work_root(path)) return WF_EINVAL;
	} else {
		error = leaf(path, &name);
		if (error) return error;
	}
	simple_lock(&work_lock);
	node = name ? lookup(name) : NULL;
	if (!node) {
		if (!(op & RV_WORK_CREATE)) {
			error = WF_ENOENT;
			goto out;
		}
		for (i = 0; i < RV_WORK_SLOTS && nodes[i].st.ino; ++i) {}
		if (i == RV_WORK_SLOTS) {
			error = WF_ENOSPC;
			goto out;
		}
		node = &nodes[i];
		do {
			if (++sequence == 0x58000000U) sequence = RV_WORK_ROOT_INO + 1U;
		} while (by_ino(sequence));
		node->st.ino = sequence;
		node->st.mode = WF_REG | (mode & 0666U);
		modified(node);
		node->st.atime_ns = node->st.mtime_ns;
		if (name) {
			strlcpy(node->name, name, sizeof(node->name));
			node->st.links = 1;
			root.mtime_ns = root.ctime_ns = node->st.mtime_ns;
		}
	} else {
		if ((op & RV_WORK_CREATE) && (op & RV_WORK_EXCLUSIVE)) {
			error = WF_EEXIST;
			goto out;
		}
		if (((op & RV_WORK_WRITE) && !(node->st.mode & 0200U)) ||
		    ((op & RV_WORK_READ) && !(node->st.mode & 0400U))) {
			error = WF_EACCES;
			goto out;
		}
		if (op & RV_WORK_TRUNCATE) resize(node, 0);
	}
	node->opens++;
	*ino = node->st.ino;
out:
	simple_unlock(&work_lock);
	return error;
}

void
riscv32_work_close(uint32_t ino)
{
	work_node_t *node;

	simple_lock(&work_lock);
	node = by_ino(ino);
	if (!node || !node->opens) panic("riscv32: workfs stale OFD ino=%u", ino);
	if (!--node->opens && !node->st.links) memset(node, 0, sizeof(*node));
	simple_unlock(&work_lock);
}

/* Wire layout shared with the runtime's include/uapi/caribe_work.h.
 * The caller must hold a writable description of the staging node. */
struct work_publish {
	uint32_t abi, expected_ino;
	uint64_t expected_mtime_ns;
	char name[64];
};
typedef char work_publish_size[sizeof(struct work_publish) == 80 ? 1 : -1];

uint32_t
riscv32_work_publish(uint32_t ino, uint32_t user_request)
{
	struct work_publish req;
	work_node_t *src, *dst;
	uint32_t error;

	if (riscv32_copyin(user_request, &req, sizeof(req))) return WF_EFAULT;
	if (req.abi != CARIBE_WORK_ABI || req.name[sizeof(req.name) - 1U] ||
	    (!req.expected_ino && req.expected_mtime_ns)) return WF_EINVAL;
	error = validate_name(req.name);
	if (error) return error;

	/* Check and publish under one mount lock, with no fallible operation
	 * after the old link is removed. An unlinked named file is not a temp. */
	simple_lock(&work_lock);
	src = by_ino(ino);
	dst = lookup(req.name);
	if (!src || src->st.links || src->name[0]) error = WF_EINVAL;
	else if (!req.expected_ino && dst) error = WF_EEXIST;
	else if (req.expected_ino && (!dst || dst->st.ino != req.expected_ino ||
	    dst->st.mtime_ns != req.expected_mtime_ns)) error = WF_ESTALE;
	else if (dst && !(dst->st.mode & 0200U)) error = WF_EACCES;
	else {
		if (dst) {
			src->st.mode = dst->st.mode;
			drop_link(dst);
		}
		strlcpy(src->name, req.name, sizeof(src->name));
		src->st.links = 1;
		src->st.ctime_ns = root.mtime_ns = root.ctime_ns = riscv32_realtime_ns();
	}
	simple_unlock(&work_lock);
	return error;
}

uint32_t
riscv32_work_unlink(const char *path)
{
	const char *name;
	uint32_t error = leaf(path, &name);
	work_node_t *node;

	if (error) return error;
	simple_lock(&work_lock);
	node = lookup(name);
	if (node) drop_link(node);
	else error = WF_ENOENT;
	simple_unlock(&work_lock);
	return error;
}

uint32_t
riscv32_work_rename(const char *from, const char *to, boolean_t exclusive)
{
	const char *old_name, *new_name;
	work_node_t *src, *dst;
	uint32_t error;

	if (riscv32_work_root(from) || riscv32_work_root(to)) return WF_EBUSY;
	error = leaf(from, &old_name);
	if (!error) error = leaf(to, &new_name);
	if (error) return error;
	simple_lock(&work_lock);
	src = lookup(old_name);
	dst = lookup(new_name);
	if (!src) error = WF_ENOENT;
	else if (dst && exclusive) error = WF_EEXIST;
	else if (dst != src) {
		if (dst) drop_link(dst);
		strlcpy(src->name, new_name, sizeof(src->name));
		src->st.ctime_ns = root.mtime_ns = root.ctime_ns = riscv32_realtime_ns();
	}
	simple_unlock(&work_lock);
	return error;
}

boolean_t
riscv32_work_readlink(uint32_t ino, char *buf, uint32_t size)
{
	work_node_t *node;
	simple_lock(&work_lock);
	node = by_ino(ino);
	if (node) {
		strlcpy(buf, RV_WORK_ROOT "/", size);
		strlcat(buf, node->name[0] ? node->name : "#unnamed", size);
		if (!node->st.links) strlcat(buf, " (deleted)", size);
	}
	simple_unlock(&work_lock);
	return node != NULL;
}

boolean_t
riscv32_work_next(uint32_t *index, char *name, uint32_t capacity, uint32_t *ino)
{
	uint32_t i;
	if (!mounted || capacity <= RV_WORK_NAME_MAX) return FALSE;
	simple_lock(&work_lock);
	/* Cookies track physical slots, not the number of currently live entries. */
	for (i = *index; i < RV_WORK_SLOTS; ++i) {
		if (!nodes[i].st.links) continue;
		strlcpy(name, nodes[i].name, capacity);
		*ino = nodes[i].st.ino;
		*index = i + 1U;
		break;
	}
	simple_unlock(&work_lock);
	return i < RV_WORK_SLOTS;
}

uint32_t
riscv32_work_truncate(uint32_t ino, uint32_t size)
{
	work_node_t *node;
	if (size > RV_WORK_SIZE) return WF_EFBIG;
	simple_lock(&work_lock);
	node = by_ino(ino);
	if (node) resize(node, size);
	simple_unlock(&work_lock);
	return node ? 0 : WF_EBADF;
}

uint32_t
riscv32_work_io(uint32_t ino, uint32_t *offset, const riscv32_unix_iovec_t *vec,
    uint32_t count, boolean_t writing, boolean_t append, uint32_t *total)
{
	work_node_t *node;
	uint32_t pos, i, len, n = 0, error = 0;

	*total = 0;
	simple_lock(&work_lock);
	node = by_ino(ino);
	if (!node) {
		error = WF_EBADF;
		goto out;
	}
	pos = writing && append ? node->st.size : *offset;
	if (!writing && pos >= node->st.size) goto out;
	/* Serialize each append across independent opens, including writev.
	 * An invalid later iovec must not leave a half-written document. */
	for (i = 0; i < count && n < RV_WORK_IO_MAX; ++i) {
		len = vec[i].length;
		if (!len) continue;
		if (len > RV_WORK_IO_MAX - n) len = RV_WORK_IO_MAX - n;
		if (writing) {
			if (pos > RV_WORK_SIZE - n || len > RV_WORK_SIZE - pos - n) {
				error = WF_EFBIG;
				goto out;
			}
			if (riscv32_copyin(vec[i].address, staging + n, len)) {
				error = WF_EFAULT;
				goto out;
			}
		} else {
			if (len > node->st.size - pos - n) len = node->st.size - pos - n;
			if (!len) break;
			if (riscv32_copyout(node->bytes + pos + n, vec[i].address, len)) {
				if (!n) error = WF_EFAULT;
				break;
			}
		}
		n += len;
	}
	if (n) {
		if (writing) {
			memcpy(node->bytes + pos, staging, n);
			if (pos + n > node->st.size) node->st.size = pos + n;
			modified(node);
		} else node->st.atime_ns = riscv32_realtime_ns();
		*offset = pos + n;
		*total = n;
	}
out:
	simple_unlock(&work_lock);
	return error;
}

void
riscv32_work_usage(uint32_t *used, uint32_t *opens, uint32_t *bytes)
{
	uint32_t i;
	*used = *opens = *bytes = 0;
	simple_lock(&work_lock);
	for (i = 0; i < RV_WORK_SLOTS; ++i) {
		*used += nodes[i].st.ino != 0;
		*opens += nodes[i].opens;
		*bytes += nodes[i].st.size;
	}
	simple_unlock(&work_lock);
}
