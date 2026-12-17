#include <kernel/cpu.h>
#include <kernel/debug.h>
#include <kernel/elf.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vma.h>
#include <kernel/mm/vmm.h>
#include <kernel/panic.h>
#include <kernel/process.h>
#include <kernel/time/timekeeping.h>
#include <kernel/tls.h>
#include <libk/kstring.h>
#include <stddef.h>
#include <stdint.h>
#include <uapi/auxv.h>
#include <uapi/time.h>

static constexpr uint64_t k_user_stack_top = 0x0000700000000000ULL;
static constexpr uint64_t k_page_size = 0x1000ULL;
// Everything loadable must stay in the user half of the address space; a
// segment reaching into the kernel half could remap kernel pages through
// load_segment's flag-merge path.
static constexpr uint64_t k_user_address_limit = 0x0000800000000000ULL;

[[nodiscard]] static bool add_overflow_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    return __builtin_add_overflow(a, b, out);
}

[[nodiscard]] static bool mul_overflow_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    return __builtin_mul_overflow(a, b, out);
}

[[nodiscard]] bool elf_validate(const uint8_t *data, uint64_t size)
{
    if (!data || size < sizeof(Elf64_Ehdr))
        return false;
    const auto *ehdr = reinterpret_cast<const Elf64_Ehdr *>(data);
    if (*reinterpret_cast<const uint32_t *>(ehdr->e_ident) != ELF_MAGIC)
        return false;
    if (ehdr->e_ident[4] != ELFCLASS64)
        return false;
    if (ehdr->e_ident[5] != ELFDATA2LSB)
        return false;
    if (ehdr->e_type != ET_EXEC && ehdr->e_type != ET_DYN)
        return false;
    if (ehdr->e_machine != EM_X86_64)
        return false;
    if (ehdr->e_phentsize != sizeof(Elf64_Phdr) || ehdr->e_phnum == 0)
        return false;
    if (ehdr->e_entry >= k_user_address_limit)
        return false;

    uint64_t phdr_bytes = 0;
    if (mul_overflow_u64(ehdr->e_phnum, sizeof(Elf64_Phdr), &phdr_bytes))
        return false;

    uint64_t phdr_end = 0;
    if (add_overflow_u64(ehdr->e_phoff, phdr_bytes, &phdr_end))
        return false;
    if (ehdr->e_phoff > size || phdr_end > size)
        return false;

    const auto *phdr = reinterpret_cast<const Elf64_Phdr *>(data + ehdr->e_phoff);
    bool entry_covered = false;
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type != PT_LOAD)
            continue;
        if (phdr[i].p_filesz > phdr[i].p_memsz)
            return false;
        uint64_t file_end = 0;
        if (add_overflow_u64(phdr[i].p_offset, phdr[i].p_filesz, &file_end) || file_end > size)
            return false;
        uint64_t mem_end = 0;
        if (add_overflow_u64(phdr[i].p_vaddr, phdr[i].p_memsz, &mem_end))
            return false;
        if (phdr[i].p_vaddr >= k_user_address_limit || mem_end > k_user_address_limit)
            return false;
        if (phdr[i].p_memsz > 0 && ehdr->e_entry >= phdr[i].p_vaddr && ehdr->e_entry < mem_end)
            entry_covered = true;

        // Overlapping PT_LOAD segments would merge their page permissions
        // (writable AND executable) and double-map physical frames. uniOS
        // binaries are single-segment; reject anything overlapping outright.
        for (uint16_t j = 0; j < i; j++) {
            if (phdr[j].p_type != PT_LOAD || phdr[j].p_memsz == 0 || phdr[i].p_memsz == 0)
                continue;
            uint64_t other_end = 0;
            if (add_overflow_u64(phdr[j].p_vaddr, phdr[j].p_memsz, &other_end))
                return false;
            if (phdr[i].p_vaddr < other_end && phdr[j].p_vaddr < mem_end)
                return false;
        }
    }

    // The entry point must land inside an actual segment; a dangling entry
    // would fault before the first instruction and is indistinguishable from
    // loader failure further up the stack.
    return entry_covered;
}

[[nodiscard]] bool elf_tls_info(const uint8_t *data, uint64_t size, uint64_t *template_offset, uint64_t *memsz,
                                uint64_t *align, uint64_t *template_vaddr, uint64_t *filesz, ElfTlsMalform *malformed)
{
    if (template_offset)
        *template_offset = 0;
    if (memsz)
        *memsz = 0;
    if (align)
        *align = 0;
    if (template_vaddr)
        *template_vaddr = 0;
    if (filesz)
        *filesz = 0;
    if (malformed)
        *malformed = ElfTlsMalform::None;
    if (!data || !template_offset || !memsz || !align)
        return false;

    if (size < sizeof(Elf64_Ehdr))
        return false;
    const auto *ehdr = reinterpret_cast<const Elf64_Ehdr *>(data);
    if (*reinterpret_cast<const uint32_t *>(ehdr->e_ident) != ELF_MAGIC)
        return false;
    if (ehdr->e_ident[4] != ELFCLASS64)
        return false;
    if (ehdr->e_ident[5] != ELFDATA2LSB)
        return false;
    if (ehdr->e_phentsize != sizeof(Elf64_Phdr) || ehdr->e_phnum == 0)
        return false;

    uint64_t phdr_bytes = 0;
    if (mul_overflow_u64(ehdr->e_phnum, sizeof(Elf64_Phdr), &phdr_bytes))
        return false;
    uint64_t phdr_end = 0;
    if (add_overflow_u64(ehdr->e_phoff, phdr_bytes, &phdr_end))
        return false;
    if (ehdr->e_phoff > size || phdr_end > size)
        return false;

    const auto *phdr = reinterpret_cast<const Elf64_Phdr *>(data + ehdr->e_phoff);
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type != PT_TLS)
            continue;
        // Same sanity rules elf_validate applies to PT_LOAD: the file bytes
        // must stay inside the image and filesz must not exceed memsz —
        // the exec path memcpy's filesz bytes out of the image and sizes
        // its bounce buffer by memsz. A violation of a PRESENT PT_TLS is
        // reported through the malformed out so the exec refusal can name
        // the field; image-level failures (truncated table, bad identity)
        // stay None — elf_validate owns those.
        if (phdr[i].p_filesz > phdr[i].p_memsz) {
            if (malformed)
                *malformed = ElfTlsMalform::FileszOverMemsz;
            return false;
        }
        uint64_t file_end = 0;
        if (add_overflow_u64(phdr[i].p_offset, phdr[i].p_filesz, &file_end) || file_end > size) {
            if (malformed)
                *malformed = ElfTlsMalform::OffsetBounds;
            return false;
        }
        // The recorded vaddr becomes the clone source for sys_thread_create
        // (safe_copy_from_user, a fault-fixup walk): without a user-half
        // bound a crafted header points the clone at the kernel's mapped
        // half and copies kernel memory into a user TLS block.
        constexpr uint64_t kKernelHalfFloor = 0xFFFF800000000000ULL;
        uint64_t template_end = 0;
        if (add_overflow_u64(phdr[i].p_vaddr, phdr[i].p_memsz, &template_end) || template_end > kKernelHalfFloor) {
            if (malformed)
                *malformed = ElfTlsMalform::VaddrBounds;
            return false;
        }
        // A non-power-of-two p_align cannot position the block under the
        // thread pointer; report it here so the refusal names the field
        // instead of failing deep inside tls_install.
        if (phdr[i].p_align != 0 && (phdr[i].p_align & (phdr[i].p_align - 1)) != 0) {
            if (malformed)
                *malformed = ElfTlsMalform::AlignNotPowerOfTwo;
            return false;
        }
        *template_offset = phdr[i].p_offset;
        *memsz = phdr[i].p_memsz;
        *align = phdr[i].p_align;
        if (template_vaddr)
            *template_vaddr = phdr[i].p_vaddr;
        if (filesz)
            *filesz = phdr[i].p_filesz;
        return true;
    }
    return false;
}

[[nodiscard]] static const char *elf_tls_malform_field(ElfTlsMalform malform)
{
    switch (malform) {
        case ElfTlsMalform::FileszOverMemsz:
            return "p_filesz exceeds p_memsz";
        case ElfTlsMalform::OffsetBounds:
            return "p_offset + p_filesz leaves the image";
        case ElfTlsMalform::VaddrBounds:
            return "p_vaddr + p_memsz leaves the user half";
        case ElfTlsMalform::AlignNotPowerOfTwo:
            return "p_align is not a power of two";
        case ElfTlsMalform::None:
            break;
    }
    return "none";
}

[[nodiscard]] bool elf_install_tls(Process *proc, const uint8_t *image, uint64_t image_size)
{
    uint64_t offset = 0, memsz = 0, align = 0, vaddr = 0, filesz = 0;
    ElfTlsMalform malform = ElfTlsMalform::None;
    if (!elf_tls_info(image, image_size, &offset, &memsz, &align, &vaddr, &filesz, &malform)) {
        if (malform != ElfTlsMalform::None) {
            // One policy for every malformed PT_TLS: refuse the exec and
            // name the field on serial. The old split silently degraded
            // filesz/offset/vaddr violations to a TCB-only install (an app
            // mysteriously without __thread storage) while a bad p_align
            // hard-failed inside tls_install with no field named.
            KLOG(LogModule::Kernel, LogLevel::Error, "exec: refusing image with malformed PT_TLS: %s",
                 elf_tls_malform_field(malform));
            return false;
        }
        // No usable PT_TLS: outputs are zeroed, so this is the TCB-only
        // install of the always-TCB invariant.
        memsz = 0;
        align = 0;
    }

    // Bounce the template through the kernel heap: tls_install reads its
    // source as a plain kernel pointer, and the image's file bytes stop at
    // filesz — the .tbss tail ([filesz, memsz)) must be zeroed here, the
    // file never carries it.
    uint8_t *template_src = nullptr;
    if (memsz > 0) {
        template_src = static_cast<uint8_t *>(malloc(memsz));
        if (!template_src)
            return false;
        kstring::copy_memory(template_src, image + offset, filesz);
        kstring::zero_memory(template_src + filesz, memsz - filesz);
    }

    const uint64_t start = tls_install(proc, template_src, memsz, align);
    free(template_src);
    return start != 0;
}

[[nodiscard]] bool elf_install_tls_file(Process *proc, const uint8_t *headers, uint64_t file_size, VNode *node)
{
    uint64_t offset = 0, memsz = 0, align = 0, vaddr = 0, filesz = 0;
    ElfTlsMalform malform = ElfTlsMalform::None;
    if (!elf_tls_info(headers, file_size, &offset, &memsz, &align, &vaddr, &filesz, &malform)) {
        if (malform != ElfTlsMalform::None) {
            KLOG(LogModule::Kernel, LogLevel::Error, "exec: refusing image with malformed PT_TLS: %s",
                 elf_tls_malform_field(malform));
            return false;
        }
        memsz = 0;
        align = 0;
    }

    uint8_t *template_src = nullptr;
    if (memsz > 0) {
        template_src = static_cast<uint8_t *>(malloc(memsz));
        if (!template_src)
            return false;
        if (!elf_read_file(node, template_src, filesz, offset)) {
            free(template_src);
            return false;
        }
        kstring::zero_memory(template_src + filesz, memsz - filesz);
    }

    const uint64_t start = tls_install(proc, template_src, memsz, align);
    free(template_src);
    return start != 0;
}

[[nodiscard]] static bool ensure_segment_vma(Process *proc, uint64_t start, uint64_t end, uint64_t flags, VMAType type)
{
    if (!proc)
        return true;

    for (const VMA *existing = proc->vmalist->head; existing; existing = existing->next) {
        if (existing->type == VMAType::File && start < existing->end && end > existing->start)
            return false;
    }

    VMA *prev = nullptr;
    VMA *curr = proc->vmalist->head;
    while (curr && (curr->end < start || (curr->type == VMAType::File && curr->end <= start))) {
        prev = curr;
        curr = curr->next;
    }

    if (!curr || end < curr->start || (curr->type == VMAType::File && end <= curr->start))
        return vma_add(&proc->vmalist->head, start, end, flags, type) != nullptr;

    curr->start = curr->start < start ? curr->start : start;
    curr->end = curr->end > end ? curr->end : end;
    curr->flags |= flags;
    if (type == VMAType::Data)
        curr->type = VMAType::Data;

    while (curr->next && curr->next->type != VMAType::File && curr->next->start <= curr->end) {
        VMA *next = curr->next;
        curr->end = curr->end > next->end ? curr->end : next->end;
        curr->flags |= next->flags;
        if (next->type == VMAType::Data)
            curr->type = VMAType::Data;
        curr->next = next->next;
        vma_destroy(next);
    }

    if (prev && prev->type != VMAType::File && prev->end >= curr->start) {
        prev->end = prev->end > curr->end ? prev->end : curr->end;
        prev->flags |= curr->flags;
        if (curr->type == VMAType::Data)
            prev->type = VMAType::Data;
        prev->next = curr->next;
        vma_destroy(curr);
    }

    return true;
}

[[nodiscard]] bool elf_read_file(VNode *node, void *buffer, uint64_t size, uint64_t offset)
{
    if (size == 0)
        return true;
    if (!node || !node->ops || !node->ops->read || !buffer)
        return false;

    File file = {};
    file.vnode = node;
    file.flags = O_RDONLY;
    uint8_t *dest = static_cast<uint8_t *>(buffer);
    uint64_t total = 0;
    while (total < size) {
        uint64_t positioned = 0;
        if (add_overflow_u64(offset, total, &positioned) || positioned > static_cast<uint64_t>(INT64_MAX))
            return false;
        const int64_t got = vfs_file_pread(&file, dest + total, size - total, static_cast<int64_t>(positioned));
        if (got <= 0 || static_cast<uint64_t>(got) > size - total)
            return false;
        total += static_cast<uint64_t>(got);
    }
    return true;
}

[[nodiscard]] static bool materialize_segment_page(const uint8_t *data, VNode *node, const Elf64_Phdr &phdr,
                                                   uint64_t page_vaddr, uint64_t flags, uint64_t *target_pml4)
{
    const uint64_t vaddr = phdr.p_vaddr;
    const uint64_t filesz = phdr.p_filesz;
    const uint64_t memsz = phdr.p_memsz;
    uint64_t phys = target_pml4 ? vmm_virt_to_phys_in(target_pml4, page_vaddr) : vmm_virt_to_phys(page_vaddr);
    if (phys != 0 && !pmm_is_managed(reinterpret_cast<void *>(phys & ~(k_page_size - 1)))) {
        KLOG(LogModule::Kernel, LogLevel::Error,
             "load_segment: corrupt phys 0x%llx for vaddr 0x%llx (segment vaddr 0x%llx memsz 0x%llx)",
             (unsigned long long)phys, (unsigned long long)page_vaddr, (unsigned long long)vaddr,
             (unsigned long long)memsz);
        panic("load_segment: corrupt physical address in page tables");
    }
    if (phys == 0) {
        void *frame = pmm_alloc_frame();
        if (!frame)
            return false;
        phys = reinterpret_cast<uint64_t>(frame);
        const bool mapped = target_pml4 ? vmm_map_page_in(target_pml4, page_vaddr, phys, flags).ok()
                                        : vmm_map_page(page_vaddr, phys, flags).ok();
        if (!mapped) {
            pmm_free_frame(frame);
            return false;
        }
        kstring::zero_memory(reinterpret_cast<void *>(vmm_phys_to_virt(phys)), k_page_size);
    } else if (target_pml4) {
        // Boundary pages can be shared by adjacent PT_LOAD segments. Keep
        // the frame and union permissions exactly as the eager loader did.
        const uint64_t existing_flags = vmm_get_page_flags_in(target_pml4, page_vaddr);
        uint64_t merged_flags = existing_flags | flags;
        if (((existing_flags & PTE_NX) == 0) || ((flags & PTE_NX) == 0))
            merged_flags &= ~PTE_NX;
        if (!vmm_replace_page_in(target_pml4, page_vaddr, phys & ~0xFFFULL, merged_flags).ok())
            return false;
    } else {
        uint64_t merged_flags = flags;
        if (!(phdr.p_flags & PF_X))
            merged_flags |= PTE_NX;
        else
            merged_flags &= ~PTE_NX;
        if (!vmm_replace_page(page_vaddr, phys & ~0xFFFULL, merged_flags).ok())
            return false;
    }

    uint8_t *dest = reinterpret_cast<uint8_t *>(vmm_phys_to_virt(phys & ~0xFFFULL));
    const uint64_t page_end = page_vaddr + k_page_size;
    const uint64_t copy_lo = page_vaddr > vaddr ? page_vaddr : vaddr;
    const uint64_t file_end = vaddr + filesz;
    const uint64_t copy_hi = page_end < file_end ? page_end : file_end;
    if (copy_hi > copy_lo) {
        const uint64_t source_offset = phdr.p_offset + (copy_lo - vaddr);
        uint8_t *output = dest + (copy_lo - page_vaddr);
        const uint64_t bytes = copy_hi - copy_lo;
        if (data)
            kstring::memcpy(output, data + source_offset, bytes);
        else if (!elf_read_file(node, output, bytes, source_offset))
            return false;
    }

    // Zero only this segment's BSS interval. A shared edge page can contain
    // another segment's bytes outside that interval and must preserve them.
    const uint64_t segment_end = vaddr + memsz;
    const uint64_t seg_hi = page_end < segment_end ? page_end : segment_end;
    const uint64_t file_hi = seg_hi < file_end ? seg_hi : file_end;
    const uint64_t zero_start = file_hi > page_vaddr ? file_hi : page_vaddr;
    if (seg_hi > zero_start)
        kstring::zero_memory(dest + (zero_start - page_vaddr), seg_hi - zero_start);
    return true;
}

[[nodiscard]] static bool load_segment(const uint8_t *data, uint64_t data_size, const Elf64_Phdr &phdr,
                                       uint64_t *target_pml4, Process *proc, bool is_user)
{
    const uint64_t vaddr = phdr.p_vaddr;
    const uint64_t filesz = phdr.p_filesz;
    const uint64_t memsz = phdr.p_memsz;
    const uint64_t offset = phdr.p_offset;
    if (memsz == 0)
        return true;
    if (filesz > memsz)
        return false;

    uint64_t file_end = 0;
    if (add_overflow_u64(offset, filesz, &file_end) || file_end > data_size)
        return false;

    uint64_t segment_end = 0;
    uint64_t rounded_segment_end = 0;
    if (add_overflow_u64(vaddr, memsz, &segment_end) ||
        add_overflow_u64(segment_end, k_page_size - 1, &rounded_segment_end)) {
        return false;
    }

    const uint64_t page_base = vaddr & ~(k_page_size - 1);
    const uint64_t page_end = rounded_segment_end & ~(k_page_size - 1);
    if (page_end < page_base)
        return false;
    const uint64_t num_pages = (page_end - page_base) / k_page_size;

    uint64_t flags = PTE_PRESENT | (is_user ? PTE_USER : 0);
    if (phdr.p_flags & PF_W)
        flags |= PTE_WRITABLE;
    if (!(phdr.p_flags & PF_X))
        flags |= PTE_NX;

    if (proc) {
        VMAType type = (phdr.p_flags & PF_X) ? VMAType::Text : VMAType::Data;
        if (!ensure_segment_vma(proc, page_base, page_end, flags, type)) {
            KLOG(LogModule::Kernel, LogLevel::Error, "load_segment: failed to add VMA");
            return false;
        }
    }

    for (uint64_t p = 0; p < num_pages; p++) {
        const uint64_t page_vaddr = page_base + (p * k_page_size);
        if (!materialize_segment_page(data, nullptr, phdr, page_vaddr, flags, target_pml4))
            return false;
    }
    return true;
}

[[nodiscard]] uint64_t elf_load(const uint8_t *data, uint64_t size, Process *proc)
{
    if (!elf_validate(data, size))
        return 0;
    const auto *ehdr = reinterpret_cast<const Elf64_Ehdr *>(data);
    const auto *phdr = reinterpret_cast<const Elf64_Phdr *>(data + ehdr->e_phoff);
    uint64_t *target_pml4 = proc ? proc->page_table : nullptr;
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD && !load_segment(data, size, phdr[i], target_pml4, proc, false))
            return 0;
    }
    return ehdr->e_entry;
}

struct ElfFileSegmentLayout
{
    uint64_t map_lo;
    uint64_t map_hi;
    uint64_t full_lo;
    uint64_t full_hi;
};

[[nodiscard]] static bool file_segment_layout(const Elf64_Phdr &phdr, ElfFileSegmentLayout *layout)
{
    uint64_t mem_end = 0;
    uint64_t rounded_mem_end = 0;
    uint64_t rounded_start = 0;
    uint64_t file_end = 0;
    if (add_overflow_u64(phdr.p_vaddr, phdr.p_memsz, &mem_end) ||
        add_overflow_u64(mem_end, k_page_size - 1, &rounded_mem_end) ||
        add_overflow_u64(phdr.p_vaddr, k_page_size - 1, &rounded_start) ||
        add_overflow_u64(phdr.p_vaddr, phdr.p_filesz, &file_end)) {
        return false;
    }
    layout->map_lo = phdr.p_vaddr & ~(k_page_size - 1);
    layout->map_hi = rounded_mem_end & ~(k_page_size - 1);
    layout->full_lo = rounded_start & ~(k_page_size - 1);
    layout->full_hi = file_end & ~(k_page_size - 1);
    return layout->map_hi >= layout->map_lo;
}

[[nodiscard]] bool elf_file_layout_supported(const uint8_t *headers, uint64_t file_size)
{
    if (!elf_validate(headers, file_size))
        return false;
    const auto *ehdr = reinterpret_cast<const Elf64_Ehdr *>(headers);
    const auto *phdr = reinterpret_cast<const Elf64_Phdr *>(headers + ehdr->e_phoff);
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type != PT_LOAD || phdr[i].p_memsz == 0)
            continue;
        ElfFileSegmentLayout layout = {};
        if (!file_segment_layout(phdr[i], &layout))
            return false;
        if (layout.full_lo < layout.full_hi && ((phdr[i].p_vaddr ^ phdr[i].p_offset) & (k_page_size - 1)) != 0)
            return false;
    }
    return true;
}

[[nodiscard]] static bool load_file_edges(VNode *node, const Elf64_Phdr &phdr, uint64_t start, uint64_t end,
                                          uint64_t flags, VMAType type, uint64_t *target_pml4, Process *proc)
{
    if (start >= end)
        return true;
    if (!ensure_segment_vma(proc, start, end, flags, type))
        return false;

    // Fresh BSS pages stay nonpresent. Only pages carrying file bytes need
    // eager handling because they cannot be mapped without copying a prefix.
    if (phdr.p_filesz == 0)
        return true;
    const uint64_t file_end = phdr.p_vaddr + phdr.p_filesz;
    for (uint64_t page = start; page < end; page += k_page_size) {
        if (page < file_end && page + k_page_size > phdr.p_vaddr &&
            !materialize_segment_page(nullptr, node, phdr, page, flags, target_pml4))
            return false;
    }
    return true;
}

[[nodiscard]] static bool load_file_segment(VNode *node, const Elf64_Phdr &phdr, uint64_t *target_pml4, Process *proc)
{
    if (phdr.p_memsz == 0)
        return true;
    ElfFileSegmentLayout layout = {};
    if (!file_segment_layout(phdr, &layout))
        return false;

    uint64_t flags = PTE_PRESENT | PTE_USER;
    if (phdr.p_flags & PF_W)
        flags |= PTE_WRITABLE;
    if (!(phdr.p_flags & PF_X))
        flags |= PTE_NX;
    const VMAType type = (phdr.p_flags & PF_X) ? VMAType::Text : VMAType::Data;

    if (layout.full_lo >= layout.full_hi)
        return load_file_edges(node, phdr, layout.map_lo, layout.map_hi, flags, type, target_pml4, proc);

    if (!load_file_edges(node, phdr, layout.map_lo, layout.full_lo, flags, type, target_pml4, proc) ||
        !load_file_edges(node, phdr, layout.full_hi, layout.map_hi, flags, type, target_pml4, proc))
        return false;

    const uint64_t backing_offset = phdr.p_offset + (layout.full_lo - phdr.p_vaddr);
    return vma_add_file(&proc->vmalist->head, layout.full_lo, layout.full_hi, flags, type, node, backing_offset) !=
           nullptr;
}

[[nodiscard]] static uint64_t finish_user_load(const uint8_t *data, uint64_t size, Process *proc, ElfImageInfo *info)
{
    const auto *ehdr = reinterpret_cast<const Elf64_Ehdr *>(data);
    const auto *phdr = reinterpret_cast<const Elf64_Phdr *>(data + ehdr->e_phoff);

    // Later thread creation reads only the live file-backed template prefix.
    // The .tbss tail is supplied as zero by the thread-creation path.
    if (proc) {
        uint64_t t_offset = 0, t_memsz = 0, t_align = 0, t_vaddr = 0, t_filesz = 0;
        if (elf_tls_info(data, size, &t_offset, &t_memsz, &t_align, &t_vaddr, &t_filesz)) {
            proc->tls_template_va = t_vaddr;
            proc->tls_template_size = t_memsz;
            proc->tls_template_filesz = t_filesz;
            proc->tls_align = t_align;
        } else {
            proc->tls_template_va = 0;
            proc->tls_template_size = 0;
            proc->tls_template_filesz = 0;
            proc->tls_align = 0;
        }
    }

    const uint64_t stack_base = k_user_stack_top - USER_STACK_SIZE;
    if (proc) {
        if (!vma_add(&proc->vmalist->head, stack_base, k_user_stack_top, PTE_PRESENT | PTE_USER | PTE_WRITABLE | PTE_NX,
                     VMAType::Stack)) {
            KLOG(LogModule::Kernel, LogLevel::Error, "elf_load_user: failed to add stack VMA");
            return 0;
        }
    }

    if (info) {
        info->entry = ehdr->e_entry;
        info->phentsize = ehdr->e_phentsize;
        info->phnum = ehdr->e_phnum;
        info->phdr_vaddr = 0;
        const uint64_t phdr_end = ehdr->e_phoff + static_cast<uint64_t>(ehdr->e_phnum) * sizeof(Elf64_Phdr);
        for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
            const bool covers = ehdr->e_phoff >= phdr[i].p_offset && phdr_end <= phdr[i].p_offset + phdr[i].p_filesz;
            if (phdr[i].p_type == PT_LOAD && covers) {
                info->phdr_vaddr = phdr[i].p_vaddr + (ehdr->e_phoff - phdr[i].p_offset);
                break;
            }
        }
    }
    return ehdr->e_entry;
}

[[nodiscard]] uint64_t elf_load_user(const uint8_t *data, uint64_t size, Process *proc, ElfImageInfo *info)
{
    if (!elf_validate(data, size))
        return 0;
    const auto *ehdr = reinterpret_cast<const Elf64_Ehdr *>(data);
    const auto *phdr = reinterpret_cast<const Elf64_Phdr *>(data + ehdr->e_phoff);
    uint64_t *target_pml4 = proc ? proc->page_table : nullptr;
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD && !load_segment(data, size, phdr[i], target_pml4, proc, true))
            return 0;
    }
    return finish_user_load(data, size, proc, info);
}

[[nodiscard]] uint64_t elf_load_user_file(const uint8_t *headers, uint64_t file_size, VNode *node, Process *proc,
                                          ElfImageInfo *info)
{
    if (!proc || !elf_file_layout_supported(headers, file_size))
        return 0;
    const auto *ehdr = reinterpret_cast<const Elf64_Ehdr *>(headers);
    const auto *phdr = reinterpret_cast<const Elf64_Phdr *>(headers + ehdr->e_phoff);
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        if (phdr[i].p_type == PT_LOAD && !load_file_segment(node, phdr[i], proc->page_table, proc))
            return 0;
    }
    return finish_user_load(headers, file_size, proc, info);
}

[[nodiscard]] static size_t count_strings(const char *const *vec)
{
    size_t count = 0;
    if (vec) {
        while (vec[count])
            count++;
    }
    return count;
}

// 16 bytes for the stack canary seed (AT_RANDOM): rdrand when the CPU has
// it, otherwise a time and pid mixed counter. Only differing between
// processes matters here.
static void exec_random_bytes(uint8_t out[16])
{
    const Process *self = process_get_current();
    uint64_t mix = timekeeping_monotonic_ns() ^ (static_cast<uint64_t>(self ? self->pid : 0) << 48);
    for (size_t i = 0; i < 16; i += sizeof(uint64_t)) {
        uint64_t value = 0;
        if (g_cpu_features.has_rdrand) {
            uint8_t ok = 0;
            asm volatile("rdrand %0; setc %1" : "=r"(value), "=qm"(ok));
            if (!ok)
                value = 0;
        }
        if (value == 0) {
            // splitmix64 finalizer
            mix += 0x9E3779B97F4A7C15ULL;
            value = (mix ^ (mix >> 30)) * 0xBF58476D1CE4E5B9ULL;
            value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
            value ^= value >> 31;
        }
        kstring::memcpy(out + i, &value, sizeof(value));
    }
}

[[nodiscard]] uint64_t elf_setup_stack(Process *proc, const ElfImageInfo &info, const char *const argv[],
                                       const char *const envp[], const char *execfn)
{
    static constexpr char k_platform[] = "x86_64";
    constexpr size_t aux_entries = 17; // (type, value) pairs before AT_NULL
    constexpr uint64_t pointer_size = sizeof(uint64_t);
    constexpr uint64_t random_bytes = 16;

    const size_t argc = count_strings(argv);
    const size_t envc = count_strings(envp);
    const char *slash = kstring::strrchr(execfn, '/');
    const char *execfn_base = slash ? slash + 1 : execfn; // AT_EXECFN is the bare name

    // From the stack pointer up: argc, the argv and envp arrays, the
    // auxiliary vector, padding, then the strings (arguments lowest, the
    // canary bytes highest). Sizes first, so the block is filled in one go.
    size_t string_bytes = argc + envc; // the terminators
    for (size_t i = 0; i < argc; i++)
        string_bytes += kstring::strlen(argv[i]);
    for (size_t i = 0; i < envc; i++)
        string_bytes += kstring::strlen(envp[i]);
    string_bytes += sizeof(k_platform) + kstring::strlen(execfn_base) + 1 + random_bytes;

    const size_t pointer_bytes = (argc + envc + 2) * pointer_size;
    const size_t aux_bytes = (aux_entries + 1) * 2 * pointer_size;
    const size_t total = pointer_size + pointer_bytes + aux_bytes + string_bytes;

    auto *block = static_cast<uint8_t *>(malloc(total));
    if (!block)
        return 0;
    kstring::zero_memory(block, total);

    // Aligning the pointer down leaves 0..15 padding bytes between the
    // auxiliary vector and the strings.
    const uint64_t sp = (k_user_stack_top - total) & ~static_cast<uint64_t>(15);
    uint64_t *argv_out = reinterpret_cast<uint64_t *>(block + pointer_size);
    uint64_t *envp_out = reinterpret_cast<uint64_t *>(block + pointer_size + (argc + 1) * pointer_size);
    uint64_t *aux = reinterpret_cast<uint64_t *>(block + pointer_size + pointer_bytes);
    size_t str = total - string_bytes; // write cursor in the string area

    // One pass, in address order: arguments, environment, platform, name.
    *reinterpret_cast<uint64_t *>(block) = argc;
    for (size_t i = 0; i < argc; i++) {
        argv_out[i] = sp + str;
        const size_t len = kstring::strlen(argv[i]) + 1;
        kstring::memcpy(block + str, argv[i], len);
        str += len;
    }
    for (size_t i = 0; i < envc; i++) {
        envp_out[i] = sp + str;
        const size_t len = kstring::strlen(envp[i]) + 1;
        kstring::memcpy(block + str, envp[i], len);
        str += len;
    }
    argv_out[argc] = 0;
    envp_out[envc] = 0;

    const uint64_t platform_addr = sp + str;
    kstring::memcpy(block + str, k_platform, sizeof(k_platform));
    str += sizeof(k_platform);
    const uint64_t execfn_addr = sp + str;
    kstring::memcpy(block + str, execfn_base, kstring::strlen(execfn_base) + 1);
    str += kstring::strlen(execfn_base) + 1;
    const uint64_t random_addr = sp + str;
    exec_random_bytes(block + str);

    const uint64_t uid = proc->uid;
    const uint64_t gid = proc->gid;
    const uint64_t pairs[aux_entries][2] = {
        {AT_PHDR, info.phdr_vaddr},
        {AT_PHENT, info.phentsize},
        {AT_PHNUM, info.phnum},
        {AT_PAGESZ, k_page_size},
        {AT_BASE, 0},
        {AT_FLAGS, 0},
        {AT_ENTRY, info.entry},
        {AT_UID, uid},
        {AT_EUID, uid},
        {AT_GID, gid},
        {AT_EGID, gid},
        {AT_SECURE, 0},
        {AT_RANDOM, random_addr},
        {AT_HWCAP, 0},
        {AT_CLKTCK, CLK_TCK},
        {AT_PLATFORM, platform_addr},
        {AT_EXECFN, execfn_addr},
    };
    kstring::memcpy(aux, pairs, sizeof(pairs));
    aux[aux_entries * 2] = AT_NULL;

    // Map the pages the block covers. The loader's address space is not
    // current and not published, so no locking and no TLB work is needed;
    // the bytes go through the direct map.
    const uint64_t page_flags = PTE_PRESENT | PTE_USER | PTE_WRITABLE | PTE_NX;
    const uint64_t first_page = sp & ~(k_page_size - 1);
    uint64_t mapped_upto = first_page;
    bool mapped = true;
    for (uint64_t vaddr = first_page; vaddr < k_user_stack_top; vaddr += k_page_size) {
        void *frame = pmm_alloc_frame();
        if (frame && vmm_map_page_in(proc->page_table, vaddr, reinterpret_cast<uint64_t>(frame), page_flags).ok()) {
            mapped_upto += k_page_size;
            continue;
        }
        if (frame)
            pmm_free_frame(frame);
        mapped = false;
        break;
    }
    if (!mapped) {
        for (uint64_t vaddr = first_page; vaddr < mapped_upto; vaddr += k_page_size) {
            const uint64_t phys = vmm_virt_to_phys_in(proc->page_table, vaddr) & ~(k_page_size - 1);
            vmm_unmap_page_in(proc->page_table, vaddr);
            pmm_free_frame(reinterpret_cast<void *>(phys));
        }
        free(block);
        return 0;
    }

    const uint64_t dest_phys = vmm_virt_to_phys_in(proc->page_table, first_page) & ~(k_page_size - 1);
    auto *dest = reinterpret_cast<uint8_t *>(vmm_phys_to_virt(dest_phys)) + (sp & (k_page_size - 1));
    kstring::memcpy(dest, block, total);
    free(block);
    return sp;
}
