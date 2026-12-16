#include <kernel/cpu.h>
#include <kernel/debug.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vma.h>
#include <kernel/process.h>

static bool vma_file_backed(const VMA *vma)
{
    return vma && vma->type == VMAType::File && vma->backing_node != nullptr;
}

[[nodiscard]] VMA *vma_find(VMA *list, uint64_t addr)
{
    for (VMA *current = list; current; current = current->next) {
        if (addr >= current->start && addr < current->end) {
            return current;
        }
    }
    return nullptr;
}

[[nodiscard]] VMA *vma_add(VMA **list_ptr, uint64_t start, uint64_t end, uint64_t flags, VMAType type)
{
    if (start >= end || !list_ptr)
        return nullptr;

    if (!*list_ptr) {
        VMA *sentinel = static_cast<VMA *>(malloc(sizeof(VMA)));
        if (!sentinel)
            return nullptr;
        sentinel->start = 0;
        sentinel->end = 0;
        sentinel->flags = 0;
        sentinel->type = VMAType::Generic;
        sentinel->is_cow = false;
        sentinel->backing_node = nullptr;
        sentinel->backing_offset = 0;
        sentinel->backing_shared = false;
        sentinel->backing_shared_write = false;
        sentinel->backing_text = false;
        sentinel->next = nullptr;
        *list_ptr = sentinel;
    }

    VMA **link = list_ptr;

    while (*link && (*link)->start < start) {
        if (start < (*link)->end)
            return nullptr;
        link = &(*link)->next;
    }

    if (*link && end > (*link)->start)
        return nullptr;

    VMA *new_vma = static_cast<VMA *>(malloc(sizeof(VMA)));
    if (!new_vma)
        return nullptr;

    new_vma->start = start;
    new_vma->end = end;
    new_vma->flags = flags;
    new_vma->type = type;
    new_vma->is_cow = false;
    new_vma->backing_node = nullptr;
    new_vma->backing_offset = 0;
    new_vma->backing_shared = false;
    new_vma->backing_shared_write = false;
    new_vma->backing_text = false;
    new_vma->next = *link;

    *link = new_vma;
    return new_vma;
}

[[nodiscard]] VMA *vma_add_file(VMA **list_ptr, uint64_t start, uint64_t end, uint64_t flags, VMAType type, VNode *node,
                                uint64_t file_offset, bool shared_write)
{
    VNode *canonical = vfs_mapping_add(node);
    if (!canonical)
        return nullptr;
    VMA *vma = vma_add(list_ptr, start, end, flags, type);
    if (!vma) {
        vfs_mapping_close(canonical);
        return nullptr;
    }
    vma->type = VMAType::File;
    vma->backing_node = canonical;
    vma->backing_offset = file_offset;
    vma->backing_shared = type == VMAType::Shared;
    vma->backing_shared_write = shared_write;
    vma->backing_text = type == VMAType::Text;
    return vma;
}

void vma_destroy(VMA *vma)
{
    if (!vma)
        return;
    if (vma_file_backed(vma))
        vfs_mapping_close(vma->backing_node);
    free(vma);
}

static void vma_retire(VMA *vma, VMA **retired)
{
    if (!retired) {
        vma_destroy(vma);
        return;
    }
    vma->next = *retired;
    *retired = vma;
}

void vma_remove(VMA **list_ptr, uint64_t start, uint64_t end, VMA **retired)
{
    if (!list_ptr)
        return;

    for (VMA **link = list_ptr; *link; link = &(*link)->next) {
        if ((*link)->start == start && (*link)->end == end) {
            VMA *target = *link;
            *link = target->next;
            vma_retire(target, retired);
            return;
        }
    }
}

[[nodiscard]] bool vma_unmap(VMA **list_ptr, uint64_t start, uint64_t end, VMA **retired)
{
    if (!list_ptr || start >= end)
        return false;

    // One range can bisect at most one VMA. Allocate and reference its tail
    // before changing any links so allocation failure is atomic.
    VMA *split_tail = nullptr;
    for (VMA *curr = *list_ptr; curr; curr = curr->next) {
        if (start > curr->start && end < curr->end) {
            split_tail = static_cast<VMA *>(malloc(sizeof(VMA)));
            if (!split_tail)
                return false;
            *split_tail = *curr;
            split_tail->start = end;
            if (vma_file_backed(split_tail)) {
                split_tail->backing_offset += end - curr->start;
                vfs_mapping_ref(split_tail->backing_node);
            }
            break;
        }
    }

    VMA **link = list_ptr;
    while (*link) {
        VMA *curr = *link;
        if (end <= curr->start || start >= curr->end) {
            // Case 1: No overlap
            link = &curr->next;
        } else if (start <= curr->start && end >= curr->end) {
            // Case 2: Complete overlap -> delete
            *link = curr->next;
            vma_retire(curr, retired);
        } else if (start <= curr->start && end < curr->end) {
            // Case 3: Trim left
            if (vma_file_backed(curr))
                curr->backing_offset += end - curr->start;
            curr->start = end;
            link = &curr->next;
        } else if (start > curr->start && end >= curr->end) {
            // Case 4: Trim right
            curr->end = start;
            link = &curr->next;
        } else {
            // Case 5: Split inside, using the preallocated tail.
            split_tail->next = curr->next;
            curr->end = start;
            curr->next = split_tail;

            link = &split_tail->next;
            split_tail = nullptr;
        }
    }
    if (split_tail)
        vma_destroy(split_tail);
    return true;
}

[[nodiscard]] bool vma_split_range(VMA **list_ptr, uint64_t start, uint64_t end)
{
    if (!list_ptr || start >= end)
        return true;

    // Cut at both boundaries so that afterwards every VMA overlapping
    // [start, end) lies fully inside it (VMAs never overlap, so at most
    // one VMA can strictly contain a boundary address). A failed
    // allocation aborts with the list semantically unchanged: a cut that
    // did land only split a VMA into two with identical flags.
    for (int boundary = 0; boundary < 2; boundary++) {
        const uint64_t addr = (boundary == 0) ? start : end;
        for (VMA **link = list_ptr; *link; link = &(*link)->next) {
            VMA *curr = *link;
            if (curr->start < addr && addr < curr->end) {
                VMA *tail = static_cast<VMA *>(malloc(sizeof(VMA)));
                if (!tail)
                    return false;
                *tail = *curr;
                tail->start = addr;
                if (vma_file_backed(tail)) {
                    tail->backing_offset += addr - curr->start;
                    vfs_mapping_ref(tail->backing_node);
                }
                curr->end = addr;
                curr->next = tail;
                break;
            }
        }
    }
    return true;
}

[[nodiscard]] VMA *vma_clone(const VMA *src_list, VMA **retired)
{
    VMA *new_list = nullptr;
    VMA **link = &new_list;

    for (const VMA *current = src_list; current; current = current->next) {
        VMA *new_vma = static_cast<VMA *>(malloc(sizeof(VMA)));
        if (!new_vma) {
            if (retired) {
                VMA *tail = new_list;
                while (tail && tail->next)
                    tail = tail->next;
                if (tail) {
                    tail->next = *retired;
                    *retired = new_list;
                }
            } else {
                vma_free_all(new_list);
            }
            return nullptr;
        }

        *new_vma = *current;
        new_vma->next = nullptr;
        if (vma_file_backed(new_vma))
            vfs_mapping_ref(new_vma->backing_node);

        *link = new_vma;
        link = &new_vma->next;
    }

    return new_list;
}

#define STAC()                                                                                                         \
    do {                                                                                                               \
        if (g_cpu_features.has_smap)                                                                                   \
            asm volatile("stac" ::: "memory");                                                                         \
    } while (0)
#define CLAC()                                                                                                         \
    do {                                                                                                               \
        if (g_cpu_features.has_smap)                                                                                   \
            asm volatile("clac" ::: "memory");                                                                         \
    } while (0)

void vma_dump_list(VMA *list)
{
    if (!list)
        return;

    STAC();
    int count = 0;
    for (VMA *curr = list; curr && count < 100; curr = curr->next, ++count) {
        KLOG(LogModule::Mem, LogLevel::Info, "  vma #%d: [0x%llx, 0x%llx) flags=0x%llx type=%d cow=%d", count,
             curr->start, curr->end, curr->flags, static_cast<int>(curr->type), static_cast<int>(curr->is_cow));
    }
    CLAC();
}

void vma_free_all(VMA *list)
{
    while (list) {
        VMA *next = list->next;
        vma_destroy(list);
        list = next;
    }
}