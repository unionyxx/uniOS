#include <kernel/elf.h>
#include <kernel/fs/vfs.h>
#include <kernel/ktest.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vma.h>
#include <kernel/mm/vmm.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <libk/kstring.h>

namespace {

constexpr const char *k_image_path = "/bin/threadtest.elf";
constexpr uint64_t k_page = 4096;
constexpr uint64_t k_stack_top = 0x0000700000000000ULL;

uint8_t *read_header_prefix(VNode *node)
{
    Elf64_Ehdr ehdr = {};
    if (!elf_read_file(node, &ehdr, sizeof(ehdr), 0))
        return nullptr;
    uint64_t table_bytes = 0;
    uint64_t prefix_size = 0;
    if (__builtin_mul_overflow(ehdr.e_phnum, sizeof(Elf64_Phdr), &table_bytes) ||
        __builtin_add_overflow(ehdr.e_phoff, table_bytes, &prefix_size) || prefix_size > node->size)
        return nullptr;
    uint8_t *headers = static_cast<uint8_t *>(malloc(prefix_size ? prefix_size : 1));
    if (!headers)
        return nullptr;
    if (!elf_read_file(node, headers, prefix_size, 0)) {
        free(headers);
        return nullptr;
    }
    return headers;
}

Process *make_loader()
{
    Process *loader = static_cast<Process *>(aligned_alloc(64, sizeof(Process)));
    if (!loader)
        return nullptr;
    kstring::zero_memory(loader, sizeof(Process));
    loader->page_table = vmm_create_address_space();
    loader->vmalist = vma_list_alloc();
    spinlock_init(&loader->vma_lock);
    loader->vma_lock_ptr = &loader->vma_lock;
    if (!loader->page_table || !loader->vmalist) {
        vmm_free_address_space(loader->page_table);
        if (loader->vmalist)
            vma_list_free(loader->vmalist);
        aligned_free(loader);
        return nullptr;
    }
    return loader;
}

void destroy_loader(Process *loader)
{
    if (!loader)
        return;
    vmm_free_address_space(loader->page_table);
    if (loader->vmalist) {
        if (loader->vmalist->head)
            vma_free_all(loader->vmalist->head);
        vma_list_free(loader->vmalist);
    }
    aligned_free(loader);
}

#define ELF_FILE_CHECK(cond)                                                                                           \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            ktest_record_failure(#cond, __FILE__, __LINE__);                                                           \
            goto cleanup;                                                                                              \
        }                                                                                                              \
    } while (0)

} // namespace

KTEST(elf_file_loader_reserves_complete_pages_and_handles_edges)
{
    VNode *node = vfs_lookup_vnode(k_image_path);
    uint8_t *headers = nullptr;
    Process *loader = nullptr;
    bool found_file_page = false;
    bool found_edge_page = false;
    bool found_bss_page = false;
    ElfImageInfo info = {};
    const Elf64_Ehdr *ehdr = nullptr;
    const Elf64_Phdr *phdrs = nullptr;

    ELF_FILE_CHECK(node != nullptr);
    headers = read_header_prefix(node);
    ELF_FILE_CHECK(headers != nullptr);
    ELF_FILE_CHECK(elf_file_layout_supported(headers, node->size));
    loader = make_loader();
    ELF_FILE_CHECK(loader != nullptr);

    ELF_FILE_CHECK(elf_load_user_file(headers, node->size, node, loader, &info) != 0);
    ELF_FILE_CHECK(info.phdr_vaddr != 0);
    ELF_FILE_CHECK(elf_install_tls_file(loader, headers, node->size, node));
    ELF_FILE_CHECK(loader->fs_base != 0);

    ehdr = reinterpret_cast<const Elf64_Ehdr *>(headers);
    phdrs = reinterpret_cast<const Elf64_Phdr *>(headers + ehdr->e_phoff);
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        const Elf64_Phdr &phdr = phdrs[i];
        if (phdr.p_type != PT_LOAD || phdr.p_memsz == 0)
            continue;
        const uint64_t map_lo = phdr.p_vaddr & ~(k_page - 1);
        const uint64_t map_hi = (phdr.p_vaddr + phdr.p_memsz + k_page - 1) & ~(k_page - 1);
        const uint64_t full_lo = (phdr.p_vaddr + k_page - 1) & ~(k_page - 1);
        const uint64_t full_hi = (phdr.p_vaddr + phdr.p_filesz) & ~(k_page - 1);
        if (full_lo < full_hi) {
            VMA *vma = vma_find(loader->vmalist->head, full_lo);
            ELF_FILE_CHECK(vma != nullptr);
            ELF_FILE_CHECK(vma->type == VMAType::File);
            ELF_FILE_CHECK(vma->backing_node != nullptr);
            ELF_FILE_CHECK(vma->backing_offset == phdr.p_offset + full_lo - phdr.p_vaddr);
            ELF_FILE_CHECK(!vma->backing_shared);
            ELF_FILE_CHECK(vma->backing_text == ((phdr.p_flags & PF_X) != 0));
            ELF_FILE_CHECK(vmm_virt_to_phys_in(loader->page_table, full_lo) == 0);
            found_file_page = true;
        } else if (phdr.p_filesz != 0) {
            ELF_FILE_CHECK(vmm_virt_to_phys_in(loader->page_table, map_lo) != 0);
            found_edge_page = true;
        }
        if (phdr.p_filesz == 0 && map_hi > map_lo) {
            VMA *vma = vma_find(loader->vmalist->head, map_lo);
            ELF_FILE_CHECK(vma != nullptr && vma->type != VMAType::File);
            ELF_FILE_CHECK(vmm_virt_to_phys_in(loader->page_table, map_lo) == 0);
            found_bss_page = true;
        }
    }
    ELF_FILE_CHECK(found_file_page);
    ELF_FILE_CHECK(found_edge_page);
    ELF_FILE_CHECK(found_bss_page);

cleanup:
    destroy_loader(loader);
    if (headers)
        free(headers);
    if (node) {
        if (vfs_file_has_mappings(node))
            ktest_record_failure("loader teardown released every file registration", __FILE__, __LINE__);
        vfs_close_vnode(node);
    }
}

KTEST(elf_file_loader_failure_releases_backing_registrations)
{
    VNode *node = vfs_lookup_vnode(k_image_path);
    uint8_t *headers = nullptr;
    Process *loader = nullptr;
    const uint64_t stack_base = k_stack_top - USER_STACK_SIZE;

    ELF_FILE_CHECK(node != nullptr);
    headers = read_header_prefix(node);
    ELF_FILE_CHECK(headers != nullptr);
    loader = make_loader();
    ELF_FILE_CHECK(loader != nullptr);
    ELF_FILE_CHECK(vma_add(&loader->vmalist->head, stack_base, k_stack_top,
                           PTE_PRESENT | PTE_USER | PTE_WRITABLE | PTE_NX, VMAType::Stack) != nullptr);

    // Segment construction succeeds, then the duplicate stack reservation
    // fails. Normal loader teardown must drop every file registration.
    ELF_FILE_CHECK(elf_load_user_file(headers, node->size, node, loader, nullptr) == 0);
    ELF_FILE_CHECK(vfs_file_has_mappings(node));

cleanup:
    destroy_loader(loader);
    if (headers)
        free(headers);
    if (node) {
        if (vfs_file_has_mappings(node))
            ktest_record_failure("loader teardown released every file registration", __FILE__, __LINE__);
        vfs_close_vnode(node);
    }
}

KTEST(elf_file_noncongruent_layout_selects_eager_fallback)
{
    VNode *node = vfs_lookup_vnode(k_image_path);
    uint8_t *headers = nullptr;
    bool adjusted = false;
    Elf64_Ehdr *ehdr = nullptr;
    Elf64_Phdr *phdrs = nullptr;

    ELF_FILE_CHECK(node != nullptr);
    headers = read_header_prefix(node);
    ELF_FILE_CHECK(headers != nullptr);
    ehdr = reinterpret_cast<Elf64_Ehdr *>(headers);
    phdrs = reinterpret_cast<Elf64_Phdr *>(headers + ehdr->e_phoff);
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        Elf64_Phdr &phdr = phdrs[i];
        if (phdr.p_type != PT_LOAD || phdr.p_memsz == 0)
            continue;
        const uint64_t full_lo = (phdr.p_vaddr + k_page - 1) & ~(k_page - 1);
        const uint64_t full_hi = (phdr.p_vaddr + phdr.p_filesz) & ~(k_page - 1);
        if (full_lo >= full_hi)
            continue;
        phdr.p_offset++;
        adjusted = true;
        break;
    }
    ELF_FILE_CHECK(adjusted);
    ELF_FILE_CHECK(elf_validate(headers, node->size));
    ELF_FILE_CHECK(!elf_file_layout_supported(headers, node->size));

cleanup:
    if (headers)
        free(headers);
    if (node)
        vfs_close_vnode(node);
}

#undef ELF_FILE_CHECK
