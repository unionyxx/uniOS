#pragma once
#include <stddef.h>
#include <stdint.h>

struct VNode;

enum class VMAType
{
    Generic,
    Text,
    Data,
    Stack,
    Heap,
    Mmio,
    Anonymous,
    Shared,
    File
};

struct VMA
{
    uint64_t start;
    uint64_t end;
    uint64_t flags;
    VMAType type;
    bool is_cow;
    // Present only for file-backed mappings. The VMA owns one canonical
    // mapped-file reference; backing_offset corresponds to start. Text keeps
    // the exec image's unmap protection independently of mprotect NX changes.
    VNode *backing_node;
    uint64_t backing_offset;
    bool backing_shared;
    bool backing_shared_write;
    bool backing_text;
    VMA *next;
};

[[nodiscard]] VMA *vma_find(VMA *list, uint64_t addr);
[[nodiscard]] VMA *vma_add(VMA **list_ptr, uint64_t start, uint64_t end, uint64_t flags, VMAType type);
[[nodiscard]] VMA *vma_add_file(VMA **list_ptr, uint64_t start, uint64_t end, uint64_t flags, VMAType type, VNode *node,
                                uint64_t file_offset, bool shared_write = false);
void vma_destroy(VMA *vma);

// When retired is non-null, removed nodes keep their backing references and
// are appended to that list for vma_free_all after the caller drops its VMA
// lock and completes invalidation. Otherwise destruction is immediate.
void vma_remove(VMA **list_ptr, uint64_t start, uint64_t end, VMA **retired = nullptr);
[[nodiscard]] bool vma_unmap(VMA **list_ptr, uint64_t start, uint64_t end, VMA **retired = nullptr);
// Cut the list at the range boundaries so that afterwards every VMA
// overlapping [start, end) lies fully inside it (sub-range mprotect needs
// this to reprotect only the covered pages). Returns false only when an
// allocation fails; the list is then left semantically unchanged.
[[nodiscard]] bool vma_split_range(VMA **list_ptr, uint64_t start, uint64_t end);
[[nodiscard]] VMA *vma_clone(const VMA *src_list, VMA **retired = nullptr);
void vma_free_all(VMA *list);
void vma_dump_list(VMA *list);
