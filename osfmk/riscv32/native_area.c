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
 * Created for native Syllable shared areas on XNU RV32, 2026-10-12.
 * Bounded wired shared objects and independently protected Sv32 views.
 * Modified 2026-11-29: optional recipient-bound pixel surfaces in a separate arena.
 * Modified 2026-12-26: bind to live IPC channels and isolate surface lifetimes.
 * Modified 2026-12-26: account for each GUI client's live views independently.
 * Modified 2026-12-26: larger metadata tables only with native-desktop.
 * Modified 2026-12-26: OFD-backed memfd views and page-offset inheritance.
 * Modified 2026-12-27: private bounded AppServer backbuffers from Mach VM.
 */
#include <machine/native_area.h>
#include <machine/bootinfo.h>
#include <machine/copyio.h>
#include <machine/linux_process.h>
#include <machine/native_ipc.h>
#include <machine/native_thread.h>
#include <machine/pmap.h>
#include <kern/misc_protos.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <vm/pmap.h>
#include <vm/vm_page.h>
#include <string.h>

#define AREA_PERM 1
#define AREA_NOENT 2
#define AREA_NOMEM 12
#define AREA_FAULT 14
#define AREA_EXIST 17
#define AREA_INVAL 22
#define AREA_NOTTY 25
#define AREA_NOSPC 28
#define AREA_NOTSUP 95

/* Keep the shared bitmap/memfd pool untouched. These untabled Mach pages
 * remain busy until the last translation is gone. Neither the page free
 * queue nor a multi-page clear is entered under the area table spinlock. */
typedef struct {
    volatile uint32_t held;
    uint32_t count;
    vm_page_t pages[CARIBE_AREA_MAX_PAGES];
} caribe_buffer_t;
static caribe_buffer_t buffers[CARIBE_BACKBUFFER_SLOTS];
static uint32_t buffer_allocations, buffer_frees;

static void drop_buffer(caribe_buffer_t *buffer)
{
    if (!buffer) return;
    while (buffer->count) {
        vm_page_t page = buffer->pages[--buffer->count];
        buffer->pages[buffer->count] = VM_PAGE_NULL;
        pmap_zero_page(page->phys_page);
        vm_page_release(page);
    }
    __sync_lock_release(&buffer->held);
}

static caribe_buffer_t *grab_buffer(uint32_t count)
{
    uint32_t i;
    caribe_buffer_t *b;
    if (!count || count > CARIBE_AREA_MAX_PAGES) return 0;
    for (i = 0; i < CARIBE_BACKBUFFER_SLOTS; ++i)
        if (__sync_bool_compare_and_swap(&buffers[i].held, 0U, 1U)) break;
    if (i == CARIBE_BACKBUFFER_SLOTS) return 0;
    b = &buffers[i];
    while (b->count < count) {
        vm_page_t page;
        if (vm_page_free_count <= vm_page_free_reserved + 128U) break;
        page = vm_page_grab();
        if (page == VM_PAGE_NULL) break;
        pmap_zero_page(page->phys_page);
        b->pages[b->count++] = page;
    }
    if (b->count == count) return b;
    drop_buffer(b);
    return 0;
}

typedef struct {
    uint32_t count, references, channel, creator, recipient;
    uint32_t key, bytes, seals;
    caribe_buffer_t *buffer;
    uint32_t pages[CARIBE_AREA_MAX_PAGES];
} caribe_area_object_t;
typedef struct {
    uint32_t owner, generation, handle, object, address, size, protection;
    uint32_t first;
    pmap_t pmap;
    char name[64];
} caribe_area_view_t;
static uint32_t object_limit = CARIBE_AREA_MAX_OBJECTS;
static uint32_t view_limit = CARIBE_AREA_MAX_VIEWS;
#if CARIBE_AREA_DESKTOP_VIEWS > 127U || CARIBE_AREA_MAX_VIEWS > CARIBE_AREA_DESKTOP_VIEWS || CARIBE_AREA_MAX_OBJECTS > CARIBE_AREA_DESKTOP_OBJECTS
#error "native area table exceeds storage or seven-bit view namespace"
#endif
static caribe_area_object_t objects[CARIBE_AREA_DESKTOP_OBJECTS];
static caribe_area_view_t views[CARIBE_AREA_DESKTOP_VIEWS];
static uint8_t backing[CARIBE_AREA_POOL_PAGES][4096] __attribute__((aligned(4096)));
static uint32_t page_used[CARIBE_AREA_POOL_PAGES];
static decl_simple_lock_data(, area_lock);
static volatile uint32_t initialized;
static uint32_t allocations, frees;

static void area_init(void)
{
    if (__sync_fetch_and_add(&initialized, 0U) == 2U) return;
    disable_preemption();
    if (__sync_bool_compare_and_swap(&initialized, 0U, 1U)) {
        simple_lock_init(&area_lock, 0);
        if (riscv32_boot_arg_has("native-desktop")) {
            object_limit = CARIBE_AREA_DESKTOP_OBJECTS;
            view_limit = CARIBE_AREA_DESKTOP_VIEWS;
        }
        __sync_synchronize();
        initialized = 2U;
    } else {
        while (__sync_fetch_and_add(&initialized, 0U) != 2U)
            __asm__ volatile("nop");
    }
    enable_preemption();
}
static void lock_areas(void)
{
    disable_preemption();
    simple_lock(&area_lock);
}
static void unlock_areas(void)
{
    simple_unlock(&area_lock);
    enable_preemption();
}
int riscv32_native_area_reserved(uint32_t address, uint32_t size)
{
    return size && address < CARIBE_AREA_END &&
        (uint64_t)address + size > CARIBE_AREA_BASE;
}
static ppnum_t area_ppnum(uint32_t page)
{
    return (ppnum_t)(riscv32_kva_to_phys((vm_offset_t)(uintptr_t)backing[page]) >> PAGE_SHIFT);
}
static caribe_area_view_t *find_view(uint32_t id, uint32_t owner)
{
    uint32_t i;
    for (i = 0; i < view_limit; i++) {
        if (views[i].owner && !objects[views[i].object].key && views[i].handle == id &&
            (!owner || views[i].owner == owner)) return &views[i];
    }
    return 0;
}
/* All callers hold area_lock. Never allocate a prefix on pool exhaustion. */
static int resize_pages(caribe_area_object_t *object, uint32_t count)
{
    uint32_t i, available = 0;
    if (count > CARIBE_AREA_MAX_PAGES) return AREA_NOMEM;
    if (count > object->count) {
        for (i = 0; i < CARIBE_AREA_POOL_PAGES; i++) available += !page_used[i];
        if (available < count - object->count) return AREA_NOMEM;
        for (i = 0; i < CARIBE_AREA_POOL_PAGES && object->count < count; i++) {
            if (page_used[i]) continue;
            memset(backing[i], 0, sizeof(backing[i]));
            page_used[i] = 1;
            object->pages[object->count++] = i;
            allocations++;
        }
    }
    while (object->count > count) {
        uint32_t page = object->pages[--object->count];
        if (!page_used[page]) panic("riscv32: shared area double free");
        memset(backing[page], 0, sizeof(backing[page]));
        page_used[page] = 0;
        frees++;
    }
    return 0;
}

static void free_object(uint32_t slot)
{
    caribe_area_object_t *object = &objects[slot];
    if (object->references) panic("riscv32: shared area freed with live references");
    if (object->buffer) {
        buffer_frees += object->count;
        frees += object->count;
    } else (void)resize_pages(object, 0);
    memset(object, 0, sizeof(*object));
}
static caribe_buffer_t *delete_view(caribe_area_view_t *view)
{
    uint32_t generation = view->generation;
    uint32_t object_slot = view->object;
    caribe_area_object_t *object = &objects[object_slot];
    /* pmap_remove completes local/RFENCE invalidation before the last zero/reuse. */
    pmap_remove(view->pmap, view->address, view->address + view->size);
    if (!object->references) panic("riscv32: shared area reference underflow");
    object->references--;
    memset(view, 0, sizeof(*view));
    view->generation = generation;
    if (!object->references) {
        caribe_buffer_t *retired = object->buffer;
        free_object(object_slot);
        return retired;
    }
    return 0;
}
void riscv32_native_area_release_owner(uint32_t pid)
{
    uint32_t i, count = 0;
    caribe_buffer_t *retired[CARIBE_BACKBUFFER_SLOTS];
    if (!pid || __sync_fetch_and_add(&initialized, 0U) != 2U) return;
    lock_areas();
    for (i = 0; i < view_limit; i++) {
        if (views[i].owner == pid) {
            caribe_buffer_t *buffer = delete_view(&views[i]);
            if (buffer) retired[count++] = buffer;
        }
    }
    unlock_areas();
    while (count) drop_buffer(retired[--count]);
}
int riscv32_native_area_inherit(uint32_t parent, uint32_t child, pmap_t pmap)
{
    uint32_t i, j, required = 0, available = 0;
    if (__sync_fetch_and_add(&initialized, 0U) != 2U) return 0;
    lock_areas();
    for (i = 0; i < view_limit; i++) {
        /* A surface is a two-party mapping, not a fork-inheritable area. */
        if (views[i].owner == parent && objects[views[i].object].channel) {
            unlock_areas();
            return AREA_PERM;
        }
        required += views[i].owner == parent;
        available += views[i].owner == 0;
    }
    if (available < required) { unlock_areas(); return AREA_NOSPC; }
    for (i = 0; i < view_limit; i++) {
        if (views[i].owner != parent) continue;
        for (j = 0; j < view_limit; j++) {
            if (!views[j].owner) {
                uint32_t generation = views[j].generation;
                views[j] = views[i];
                views[j].generation = generation;
                views[j].owner = child;
                views[j].pmap = pmap;
                /* Fork preserves the parent's virtual address and local area ID. */
                objects[views[j].object].references++;
                break;
            }
        }
    }
    __sync_synchronize();
    unlock_areas();
    return 0;
}
int riscv32_native_area_fork_page(uint32_t child, uint32_t vaddr, uint32_t source_page)
{
    uint32_t i;
    int shared = 0;
    if (__sync_fetch_and_add(&initialized, 0U) != 2U) return 0;
    lock_areas();
    for (i = 0; i < view_limit; i++) {
        caribe_area_view_t *view = &views[i];
        if (view->owner == child && vaddr >= view->address &&
            vaddr < view->address + view->size) {
            uint32_t index = view->first + ((vaddr - view->address) >> PAGE_SHIFT);
            uint32_t page = objects[view->object].pages[index];
            if (area_ppnum(page) != source_page) panic("riscv32: shared fork backing mismatch");
            shared = 1;
            break;
        }
    }
    unlock_areas();
    return shared;
}
static int range_free(pmap_t pmap, uint32_t address, uint32_t size)
{
    uint32_t va;
    for (va = address; va < address + size; va += 4096)
        if (pmap_extract(pmap, va)) return 0;
    return 1;
}
int riscv32_surface_range(uint32_t address, uint32_t size)
{
    return size && address < CARIBE_AREA_END && (uint64_t)address + size > CARIBE_SURFACE_BASE &&
        riscv32_boot_arg_has("native-surfaces");
}
static int choose_address(pmap_t pmap, struct caribe_area_request *arg, int surface)
{
    uint32_t address, base = surface ? CARIBE_SURFACE_BASE : CARIBE_AREA_BASE;
    uint32_t end = !surface && riscv32_boot_arg_has("native-surfaces") ? CARIBE_SURFACE_BASE : CARIBE_AREA_END;
    /* An AppServer maps surfaces for every client. Keep the ordinary area
     * stride, but do not spend a 2 MiB address slot per <=256 KiB surface. */
    uint32_t stride = surface ? CARIBE_SURFACE_MAX_BYTES : CARIBE_AREA_SLOT_SIZE;
    if (arg->policy == CARIBE_AREA_EXACT) {
        if ((arg->address & 4095U) || arg->address < base ||
            (uint64_t)arg->address + arg->size > end) return AREA_INVAL;
        return range_free(pmap, arg->address, arg->size) ? 0 : AREA_EXIST;
    }
    if (arg->policy) return AREA_INVAL;
    for (address = base; (uint64_t)address + arg->size <= end; address += stride) {
        if (range_free(pmap, address, arg->size)) { arg->address = address; return 0; }
    }
    return AREA_NOMEM;
}
static int map_pages(pmap_t pmap, caribe_area_object_t *object, uint32_t first,
    uint32_t address, uint32_t size, uint32_t protection)
{
    uint32_t i;
    for (i = 0; i < size / 4096U; i++) {
        uint32_t va = address + i * 4096U;
        ppnum_t physical = object->buffer ? object->buffer->pages[first + i]->phys_page :
            area_ppnum(object->pages[first + i]);
        pmap_enter(pmap, va, physical, protection, protection, 0, TRUE);
        if ((pmap_extract(pmap, va) >> PAGE_SHIFT) != physical) {
            pmap_remove(pmap, address, address + size);
            return AREA_NOMEM;
        }
    }
    return 0;
}

/* One object reference represents the open file description. Views
 * independently pin the object across close, SCM_RIGHTS, fork and exec. */
#define MEM_BADF 9
#define MEM_BUSY 16
#define MEM_BIG 27
#define MEM_SEAL_SEAL 1U
#define MEM_SEAL_SHRINK 2U
#define MEM_SEAL_GROW 4U
#define MEM_SEAL_WRITE 8U
#define MEM_SEAL_FUTURE_WRITE 16U
#define MEM_WRITE_MASK (MEM_SEAL_WRITE | MEM_SEAL_FUTURE_WRITE)
#define MEM_MAX (CARIBE_AREA_MAX_PAGES * 4096U)
static uint32_t memfd_generation;

static caribe_area_object_t *find_file(uint32_t key)
{
    uint32_t slot = key & 255U;
    if (!key || slot >= object_limit || objects[slot].key != key) return 0;
    return &objects[slot];
}

int riscv32_memfd_create(uint32_t sealing, uint32_t *key)
{
    uint32_t i;
    area_init();
    lock_areas();
    for (i = 0; i < object_limit; i++) {
        caribe_area_object_t *o = &objects[i];
        if (o->references) continue;
        memfd_generation += 256U;
        if (!memfd_generation) memfd_generation = 256U;
        o->references = 1;
        o->seals = sealing ? 0 : MEM_SEAL_SEAL;
        *key = o->key = memfd_generation | i;
        unlock_areas();
        return 0;
    }
    unlock_areas();
    return AREA_NOSPC;
}

void riscv32_memfd_close(uint32_t key)
{
    caribe_area_object_t *o;
    lock_areas();
    o = find_file(key);
    if (!o || !o->references) panic("riscv32: stale memfd close");
    if (!--o->references) free_object(key & 255U);
    unlock_areas();
}

int riscv32_memfd_info(uint32_t key, uint32_t *size, uint32_t *seals)
{
    caribe_area_object_t *o;
    lock_areas();
    o = find_file(key);
    if (o) {
        if (size) *size = o->bytes;
        if (seals) *seals = o->seals;
    }
    unlock_areas();
    return o ? 0 : MEM_BADF;
}

void riscv32_memfd_usage(uint32_t *files, uint32_t *mapped, uint32_t *pages)
{
    uint32_t i;
    *files = *mapped = *pages = 0;
    if (__sync_fetch_and_add(&initialized, 0U) != 2U) return;
    lock_areas();
    for (i = 0; i < object_limit; i++) {
        if (!objects[i].key) continue;
        ++*files;
        *pages += objects[i].count;
    }
    for (i = 0; i < view_limit; i++)
        if (views[i].owner && objects[views[i].object].key) ++*mapped;
    unlock_areas();
}

int riscv32_memfd_seal(uint32_t key, uint32_t flags)
{
    uint32_t i;
    int error = 0;
    caribe_area_object_t *o;
    if (flags & ~(MEM_SEAL_SEAL | MEM_SEAL_SHRINK | MEM_SEAL_GROW | MEM_WRITE_MASK))
        return AREA_INVAL;
    lock_areas();
    o = find_file(key);
    if (!o) error = MEM_BADF;
    else if (o->seals & MEM_SEAL_SEAL) error = AREA_PERM;
    else {
        if (flags & MEM_SEAL_WRITE) {
            for (i = 0; i < view_limit; i++) {
                if (views[i].owner && &objects[views[i].object] == o &&
                    (views[i].protection & VM_PROT_WRITE)) {
                    error = MEM_BUSY;
                    break;
                }
            }
        }
        if (!error) o->seals |= flags;
    }
    unlock_areas();
    return error;
}

static int resize_file(caribe_area_object_t *o, uint32_t bytes)
{
    int error;
    uint32_t prior = o->bytes;
    if (bytes > MEM_MAX) return MEM_BIG;
    if (bytes == prior) return 0;
    if (bytes < prior) {
        if (o->seals & MEM_SEAL_SHRINK) return AREA_PERM;
        /* There is no file-backed SIGBUS fault path yet. Never leave
         * live translations pointing at released or recycled pages. */
        if (o->references > 1U) return MEM_BUSY;
    } else if (o->seals & MEM_SEAL_GROW) return AREA_PERM;
    error = resize_pages(o, (bytes + 4095U) / 4096U);
    if (error) return error;
    /* The tail of a mapped partial page may have been touched directly. */
    if (bytes > prior && (prior & 4095U))
        memset(backing[o->pages[prior / 4096U]] + (prior & 4095U), 0,
            4096U - (prior & 4095U));
    if (bytes < prior && (bytes & 4095U))
        memset(backing[o->pages[bytes / 4096U]] + (bytes & 4095U), 0,
            4096U - (bytes & 4095U));
    o->bytes = bytes;
    return 0;
}

int riscv32_memfd_truncate(uint32_t key, uint32_t bytes)
{
    int error;
    caribe_area_object_t *o;
    lock_areas();
    o = find_file(key);
    error = o ? resize_file(o, bytes) : MEM_BADF;
    unlock_areas();
    return error;
}

int riscv32_memfd_io(uint32_t key, uint32_t offset, uint32_t address,
    uint32_t length, int writing, uint32_t *done)
{
    riscv32_linux_process_t *p = riscv32_linux_process_current();
    caribe_area_object_t *o;
    int error = 0;
    uint32_t total, remaining, pos;
    *done = 0;
    if (!length) return 0;
    lock_areas();
    o = find_file(key);
    if (!o) { error = MEM_BADF; goto out; }
    total = length;
    if (writing) {
        if (o->seals & MEM_WRITE_MASK) { error = AREA_PERM; goto out; }
        if (offset > MEM_MAX || length > MEM_MAX - offset) { error = MEM_BIG; goto out; }
    } else {
        if (offset >= o->bytes) goto out;
        if (total > o->bytes - offset) total = o->bytes - offset;
    }
    if (!p || !riscv32_pmap_user_range_accessible(p->pmap, address, total, !writing)) {
        error = AREA_FAULT;
        goto out;
    }
    if (writing && offset + total > o->bytes) {
        error = resize_file(o, offset + total);
        if (error) goto out;
    }
    for (pos = offset, remaining = total; remaining; ) {
        uint32_t n = 4096U - (pos & 4095U);
        uint8_t *page = backing[o->pages[pos / 4096U]] + (pos & 4095U);
        if (n > remaining) n = remaining;
        if (writing ? riscv32_copyin(address, page, n) : riscv32_copyout(page, address, n)) {
            error = AREA_FAULT;
            goto out;
        }
        address += n;
        pos += n;
        remaining -= n;
    }
    *done = total;
out:
    unlock_areas();
    return error;
}

int riscv32_memfd_map(uint32_t key, uint32_t first, uint32_t size,
    uint32_t prot, uint32_t *addr)
{
    struct caribe_area_request arg = {0};
    riscv32_linux_process_t *p = riscv32_linux_process_current();
    caribe_area_object_t *o;
    caribe_area_view_t *v;
    uint32_t slot;
    int error = 0;

    if (!p || p->pmap == PMAP_NULL || !size || (size & 4095U) ||
        (prot != VM_PROT_READ && prot != (VM_PROT_READ | VM_PROT_WRITE)))
        return AREA_INVAL;
    lock_areas();
    o = find_file(key);
    if (!o) { error = MEM_BADF; goto out; }
    if (first >= o->count || size / 4096U > o->count - first) {
        error = AREA_INVAL;
        goto out;
    }
    if ((prot & VM_PROT_WRITE) && (o->seals & MEM_WRITE_MASK)) {
        error = AREA_PERM;
        goto out;
    }
    for (slot = 0; slot < view_limit; slot++) if (!views[slot].owner) break;
    if (slot == view_limit) { error = AREA_NOSPC; goto out; }
    arg.size = size;
    error = choose_address(p->pmap, &arg, 0);
    if (error) goto out;
    error = map_pages(p->pmap, o, first, arg.address, size, prot);
    if (error) goto out;
    v = &views[slot];
    v->pmap = p->pmap;
    v->owner = p->pid;
    v->object = key & 255U;
    v->first = first;
    v->address = *addr = arg.address;
    v->size = size;
    v->protection = prot;
    o->references++;
out:
    unlock_areas();
    return error;
}

/* Split only a single contiguous memfd view. A request spanning an
 * unrelated area or surface must not remove any part of it. */
int riscv32_memfd_unmap(uint32_t addr, uint32_t size)
{
    riscv32_linux_process_t *p = riscv32_linux_process_current();
    uint32_t i, j, end;
    int error = AREA_INVAL;
    if (!p || !size || ((addr | size) & 4095U) || addr > UINT32_MAX - size ||
        __sync_fetch_and_add(&initialized, 0U) != 2U) return AREA_INVAL;
    end = addr + size;
    lock_areas();
    for (i = 0; i < view_limit; i++) {
        caribe_area_view_t *v = &views[i];
        uint32_t last, generation;
        if (v->owner != p->pid || v->pmap != p->pmap || !objects[v->object].key) continue;
        last = v->address + v->size;
        if (addr < v->address || end > last) continue;
        if (addr == v->address && end == last) {
            delete_view(v);
        } else {
            if (addr > v->address && end < last) {
                for (j = 0; j < view_limit; j++) if (!views[j].owner) break;
                if (j == view_limit) { error = AREA_NOMEM; break; }
                generation = views[j].generation;
                views[j] = *v;
                views[j].generation = generation;
                views[j].first += (end - v->address) / 4096U;
                views[j].address = end;
                views[j].size = last - end;
                objects[v->object].references++;
            }
            pmap_remove(v->pmap, addr, end);
            if (addr == v->address) {
                v->address = end;
                v->first += size / 4096U;
                v->size = last - end;
            } else v->size = addr - v->address;
        }
        error = 0;
        break;
    }
    unlock_areas();
    return error;
}

int riscv32_native_area_ioctl(uint32_t request, uint32_t user_arg)
{
    struct caribe_area_request arg;
    riscv32_linux_process_t *process = riscv32_linux_process_current();
    caribe_area_view_t *view, *source;
    caribe_area_object_t *object;
    uint32_t i, slot, object_slot, needed;
    int error = 0, creating, surface = request == CARIBE_SURFACE_ECALL;
    uint32_t creator = 0, recipient = 0, channel = 0;
    int private_buffer = 0;
    caribe_buffer_t *pending = 0;
    if (surface && !riscv32_boot_arg_has("native-surfaces")) return AREA_NOTSUP;
    if (!surface && request != CARIBE_AREA_CALL) return AREA_NOTTY;
    if (!process || process->pmap == PMAP_NULL) return AREA_PERM;
    if (surface && (process->affinity_cpu != 0U ||
        (riscv32_native_thread_current() && !riscv32_native_thread_cpu_allowed()))) return AREA_PERM;
    if (riscv32_copyin(user_arg, &arg, sizeof(arg))) return AREA_FAULT;
    if (arg.abi != CARIBE_AREA_ABI || arg.reserved[0] || arg.reserved[1] || arg.reserved[2]) return AREA_INVAL;
    if (surface) {
        if (arg.policy || arg.address) return AREA_INVAL;
        private_buffer = arg.operation == CARIBE_SURFACE_BACKBUFFER;
        if (private_buffer || arg.operation == CARIBE_SURFACE_BACKBUFFER_STATS) {
            if (!riscv32_boot_arg_has("native-desktop"))
                return AREA_NOTSUP;
            if (arg.source || arg.objects || arg.views || arg.pages || arg.allocations || arg.frees)
                return AREA_INVAL;
            if (private_buffer) {
                if (!arg.size || arg.size > CARIBE_AREA_MAX_PAGES * 4096U ||
                    (arg.size & 4095U) || arg.protection != (VM_PROT_READ | VM_PROT_WRITE))
                    return AREA_INVAL;
                channel = arg.id;
                if (!riscv32_native_ipc_surface_peers(channel, &creator, &recipient) ||
                    process->pid != creator) return AREA_PERM;
                recipient = 0; /* Server-owned storage is never cloned to an application. */
            } else if (arg.id || arg.size || arg.protection) return AREA_INVAL;
        } else if (arg.operation == CARIBE_AREA_CREATE || arg.operation == CARIBE_AREA_CLONE) {
            if (!arg.size || arg.size > CARIBE_SURFACE_MAX_BYTES || (arg.size & 4095U) ||
                arg.protection != (VM_PROT_READ | VM_PROT_WRITE)) return AREA_INVAL;
            channel = arg.id;
            if (!riscv32_native_ipc_surface_peers(channel, &creator, &recipient) ||
                process->pid != (arg.operation == CARIBE_AREA_CREATE ? creator : recipient)) return AREA_PERM;
        } else if (arg.operation == CARIBE_SURFACE_LOCAL_STATS) {
            if (arg.id || arg.source || arg.size || arg.protection) return AREA_INVAL;
        } else if (arg.operation != CARIBE_AREA_DELETE && arg.operation != CARIBE_AREA_STATS) return AREA_INVAL;
    }
    area_init();
    if (private_buffer) {
        pending = grab_buffer(arg.size / 4096U);
        if (!pending) return AREA_NOMEM;
    }
    lock_areas();
    if (surface && arg.operation == CARIBE_SURFACE_BACKBUFFER_STATS) {
        arg.id = CARIBE_BACKBUFFER_SLOTS;
        arg.source = CARIBE_AREA_MAX_PAGES;
        for (i = 0; i < object_limit; ++i) {
            if (!objects[i].buffer) continue;
            ++arg.objects;
            arg.views += objects[i].references;
            arg.pages += objects[i].count;
        }
        arg.allocations = buffer_allocations;
        arg.frees = buffer_frees;
        goto output;
    }
    if (surface && arg.operation == CARIBE_SURFACE_LOCAL_STATS) {
        uint8_t seen[CARIBE_AREA_DESKTOP_OBJECTS] = {0};
        arg.views = arg.pages = arg.objects = 0;
        arg.allocations = arg.frees = 0;
        for (i = 0; i < view_limit; ++i) {
            view = &views[i];
            if (view->owner != process->pid || view->pmap != process->pmap) continue;
            object = &objects[view->object];
            if (!object->channel) continue;
            ++arg.views;
            if (!seen[view->object]) {
                seen[view->object] = 1;
                ++arg.objects;
                arg.pages += object->count;
            }
        }
        goto output;
    }
    if (arg.operation == CARIBE_AREA_STATS) {
        arg.id = object_limit;
        arg.source = view_limit;
        arg.objects = arg.views = arg.pages = 0;
        for (i = 0; i < object_limit; i++) arg.objects += objects[i].references != 0;
        for (i = 0; i < view_limit; i++) arg.views += views[i].owner != 0;
        for (i = 0; i < CARIBE_AREA_POOL_PAGES; i++) arg.pages += page_used[i] != 0;
        arg.pages += buffer_allocations - buffer_frees;
        arg.allocations = allocations;
        arg.frees = frees;
        goto output;
    }
    if (arg.operation == CARIBE_AREA_INFO || arg.operation == CARIBE_AREA_DELETE) {
        view = find_view(arg.id, process->pid);
        if (!view) { error = find_view(arg.id, 0) ? AREA_PERM : AREA_NOENT; goto done; }
        if (surface != !!objects[view->object].channel) { error = AREA_PERM; goto done; }
        if (arg.operation == CARIBE_AREA_DELETE) { pending = delete_view(view); goto done; }
        arg.address = view->address;
        arg.size = view->size;
        arg.protection = view->protection;
        arg.views = objects[view->object].references;
        memcpy(arg.name, view->name, sizeof(arg.name));
        goto output;
    }
    creating = private_buffer || arg.operation == CARIBE_AREA_CREATE;
    if (!creating && arg.operation != CARIBE_AREA_CLONE) { error = AREA_INVAL; goto done; }
    for (i = 0; i < sizeof(arg.name) && arg.name[i]; i++) { }
    if (i == sizeof(arg.name) || !arg.name[0] ||
        (arg.protection != VM_PROT_READ && arg.protection != (VM_PROT_READ | VM_PROT_WRITE))) {
        error = AREA_INVAL; goto done;
    }
    source = 0;
    object_slot = object_limit;
    if (!creating) {
        source = find_view(arg.source, process->pid);
        if (!source) source = find_view(arg.source, 0);
        if (!source) { error = AREA_NOENT; goto done; }
        object = &objects[source->object];
        if (object->buffer || object->channel != channel || (surface &&
            (object->creator != source->owner || object->creator != creator ||
             object->recipient != process->pid || source->size != arg.size))) {
            error = AREA_PERM; goto done;
        }
        if (arg.protection & ~source->protection) { error = AREA_PERM; goto done; }
        arg.size = source->size;
        object_slot = source->object;
    } else {
        if (!arg.size || arg.size > CARIBE_AREA_MAX_PAGES * 4096U) { error = AREA_INVAL; goto done; }
        arg.size = (arg.size + 4095U) & ~4095U;
        for (i = 0; i < object_limit; i++) {
            if (!objects[i].references) { object_slot = i; break; }
        }
        if (object_slot == object_limit) { error = AREA_NOSPC; goto done; }
    }
    for (slot = 0; slot < view_limit; slot++) {
        if (!views[slot].owner && views[slot].generation < 0x00ffffffU) break;
    }
    if (slot == view_limit) { error = AREA_NOSPC; goto done; }
    /* Large private buffers use the ordinary 2 MiB VA stride, never the
     * dense bitmap slots. The channel still enforces surface-only access. */
    error = choose_address(process->pmap, &arg, surface && !private_buffer);
    if (error) goto done;
    object = &objects[object_slot];
    needed = arg.size / 4096U;
    if (creating) {
        if (private_buffer) {
            object->buffer = pending;
            object->count = needed;
            buffer_allocations += needed;
            allocations += needed;
        } else {
            error = resize_pages(object, needed);
            if (error) goto done;
        }
        object->channel = channel;
        object->creator = creator;
        object->recipient = recipient;
    }
    error = map_pages(process->pmap, object, 0, arg.address, arg.size, arg.protection);
    if (error) {
        if (creating) free_object(object_slot);
        goto done;
    }
    view = &views[slot];
    view->generation++;
    arg.id = (view->generation << 7) | (slot + 1U);
    if (riscv32_copyout(&arg, user_arg, sizeof(arg))) { error = AREA_FAULT; goto rollback; }
    view->handle = arg.id;
    if (surface && !creating) object->recipient = 0; /* Consume only after successful copyout. */
    view->owner = process->pid;
    view->pmap = process->pmap;
    view->object = object_slot;
    view->address = arg.address;
    view->size = arg.size;
    view->protection = arg.protection;
    memcpy(view->name, arg.name, sizeof(arg.name));
    object->references++;
    pending = 0; /* The published object owns the pages. */
    __sync_synchronize();
    goto done;
rollback:
    pmap_remove(process->pmap, arg.address, arg.address + arg.size);
    if (creating) free_object(object_slot);
    goto done;
output:
    error = riscv32_copyout(&arg, user_arg, sizeof(arg)) ? AREA_FAULT : 0;
done:
    unlock_areas();
    drop_buffer(pending);
    return error;
}
