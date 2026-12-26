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
typedef struct {
    uint32_t count, references, channel, creator, recipient;
    uint32_t pages[CARIBE_AREA_MAX_PAGES];
} caribe_area_object_t;
typedef struct {
    uint32_t owner, generation, handle, object, address, size, protection;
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
        if (views[i].owner && views[i].handle == id &&
            (!owner || views[i].owner == owner)) return &views[i];
    }
    return 0;
}
static void free_object(uint32_t slot)
{
    caribe_area_object_t *object = &objects[slot];
    uint32_t i;
    if (object->references) panic("riscv32: shared area freed with live views");
    for (i = 0; i < object->count; i++) {
        uint32_t page = object->pages[i];
        if (!page_used[page]) panic("riscv32: shared area double free");
        memset(backing[page], 0, sizeof(backing[page]));
        page_used[page] = 0;
        frees++;
    }
    memset(object, 0, sizeof(*object));
}
static void delete_view(caribe_area_view_t *view)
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
    if (!object->references) free_object(object_slot);
}
void riscv32_native_area_release_owner(uint32_t pid)
{
    uint32_t i;
    if (!pid || __sync_fetch_and_add(&initialized, 0U) != 2U) return;
    lock_areas();
    for (i = 0; i < view_limit; i++)
        if (views[i].owner == pid) delete_view(&views[i]);
    unlock_areas();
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
            uint32_t page = objects[view->object].pages[(vaddr - view->address) >> PAGE_SHIFT];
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
int riscv32_native_area_ioctl(uint32_t request, uint32_t user_arg)
{
    struct caribe_area_request arg;
    riscv32_linux_process_t *process = riscv32_linux_process_current();
    caribe_area_view_t *view, *source;
    caribe_area_object_t *object;
    uint32_t i, j, slot, object_slot, needed, available;
    int error = 0, creating, surface = request == CARIBE_SURFACE_ECALL;
    uint32_t creator = 0, recipient = 0, channel = 0;
    if (surface && !riscv32_boot_arg_has("native-surfaces")) return AREA_NOTSUP;
    if (!surface && request != CARIBE_AREA_CALL) return AREA_NOTTY;
    if (!process || process->pmap == PMAP_NULL) return AREA_PERM;
    if (surface && (process->affinity_cpu != 0U ||
        (riscv32_native_thread_current() && !riscv32_native_thread_cpu_allowed()))) return AREA_PERM;
    if (riscv32_copyin(user_arg, &arg, sizeof(arg))) return AREA_FAULT;
    if (arg.abi != CARIBE_AREA_ABI || arg.reserved[0] || arg.reserved[1] || arg.reserved[2]) return AREA_INVAL;
    if (surface) {
        if (arg.policy || arg.address) return AREA_INVAL;
        if (arg.operation == CARIBE_AREA_CREATE || arg.operation == CARIBE_AREA_CLONE) {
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
    lock_areas();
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
        arg.allocations = allocations;
        arg.frees = frees;
        goto output;
    }
    if (arg.operation == CARIBE_AREA_INFO || arg.operation == CARIBE_AREA_DELETE) {
        view = find_view(arg.id, process->pid);
        if (!view) { error = find_view(arg.id, 0) ? AREA_PERM : AREA_NOENT; goto done; }
        if (surface != !!objects[view->object].channel) { error = AREA_PERM; goto done; }
        if (arg.operation == CARIBE_AREA_DELETE) { delete_view(view); goto done; }
        arg.address = view->address;
        arg.size = view->size;
        arg.protection = view->protection;
        arg.views = objects[view->object].references;
        memcpy(arg.name, view->name, sizeof(arg.name));
        goto output;
    }
    creating = arg.operation == CARIBE_AREA_CREATE;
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
        if (object->channel != channel || (surface &&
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
            if (!objects[i].count) { object_slot = i; break; }
        }
        if (object_slot == object_limit) { error = AREA_NOSPC; goto done; }
        available = 0;
        for (i = 0; i < CARIBE_AREA_POOL_PAGES; i++) available += !page_used[i];
        if (available < arg.size / 4096U) { error = AREA_NOMEM; goto done; }
    }
    for (slot = 0; slot < view_limit; slot++) {
        if (!views[slot].owner && views[slot].generation < 0x00ffffffU) break;
    }
    if (slot == view_limit) { error = AREA_NOSPC; goto done; }
    error = choose_address(process->pmap, &arg, surface);
    if (error) goto done;
    object = &objects[object_slot];
    needed = arg.size / 4096U;
    if (creating) {
        for (i = 0, j = 0; i < CARIBE_AREA_POOL_PAGES && j < needed; i++) {
            if (page_used[i]) continue;
            memset(backing[i], 0, sizeof(backing[i]));
            page_used[i] = 1;
            object->pages[j++] = i;
            allocations++;
        }
        object->count = needed;
        object->channel = channel;
        object->creator = creator;
        object->recipient = recipient;
    }
    for (i = 0; i < needed; i++) {
        uint32_t address = arg.address + i * 4096U;
        ppnum_t physical = area_ppnum(object->pages[i]);
        pmap_enter(process->pmap, address, physical, arg.protection, arg.protection, 0, TRUE);
        if ((pmap_extract(process->pmap, address) >> PAGE_SHIFT) != physical) {
            error = AREA_NOMEM;
            goto rollback;
        }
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
    return error;
}
