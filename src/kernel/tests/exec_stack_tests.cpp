#include <kernel/elf.h>
#include <kernel/ktest.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vmm.h>
#include <kernel/process.h>
#include <libk/kstring.h>
#include <uapi/auxv.h>

namespace {

constexpr uint64_t k_stack_top = 0x0000700000000000ULL;

// Reads a word of the freshly built stack through the direct map.
uint64_t peek(const uint64_t *pml4, uint64_t va)
{
    const uint64_t phys = vmm_virt_to_phys_in(pml4, va & ~0xFFFULL) & ~0xFFFULL;
    return *reinterpret_cast<const uint64_t *>(reinterpret_cast<uintptr_t>(vmm_phys_to_virt(phys)) + (va & 0xFFF));
}

bool points_into_stack(uint64_t address, uint64_t sp)
{
    return address >= sp && address < k_stack_top;
}

// A throwaway loader: a process struct on the heap (too large for a
// kernel stack) owning a fresh address space.
Process *new_loader(uint64_t *pml4)
{
    auto *loader = static_cast<Process *>(aligned_alloc(64, sizeof(Process)));
    if (loader)
        kstring::zero_memory(loader, sizeof(Process));
    loader->page_table = pml4;
    return loader;
}

// Releases the pages elf_setup_stack mapped, then the address space.
void release_loader(Process *loader, uint64_t sp)
{
    uint64_t *pml4 = loader->page_table;
    for (uint64_t va = sp & ~0xFFFULL; va < k_stack_top; va += 0x1000) {
        const uint64_t phys = vmm_virt_to_phys_in(pml4, va) & ~0xFFFULL;
        vmm_unmap_page_in(pml4, va);
        pmm_free_frame(reinterpret_cast<void *>(phys));
    }
    vmm_free_address_space(pml4);
    aligned_free(loader);
}

} // namespace

// The initial stack an exec'd program finds: argc, argv and envp (each
// null-terminated) and the auxiliary vector, all pointing at strings that
// live inside the same block, with a 16-byte aligned stack pointer.
KTEST(exec_stack_layout)
{
    uint64_t *pml4 = vmm_create_address_space();
    KTEST_EXPECT(pml4 != nullptr);
    if (!pml4)
        return;

    Process *loader = new_loader(pml4);
    KTEST_EXPECT(loader != nullptr);
    if (!loader) {
        vmm_free_address_space(pml4);
        return;
    }
    loader->uid = 7;
    loader->gid = 9;

    const ElfImageInfo info = {0x401000, 0x400040, 56, 3};
    const char *argv[] = {"prog", "a b", "", nullptr};
    const char *envp[] = {"PATH=/bin", nullptr};

    const uint64_t sp = elf_setup_stack(loader, info, argv, envp, "/usr/bin/prog");
    KTEST_EXPECT(sp != 0);
    if (sp == 0) {
        vmm_free_address_space(pml4);
        aligned_free(loader);
        return;
    }

    KTEST_EXPECT_EQ(sp % 16, 0u);
    KTEST_EXPECT(sp > k_stack_top - USER_STACK_SIZE);

    KTEST_EXPECT_EQ(peek(pml4, sp), 3u); // argc
    const uint64_t *user_argv = reinterpret_cast<const uint64_t *>(sp + 8);
    const char *expected_argv[] = {"prog", "a b", ""};
    for (size_t i = 0; i < 3; i++) {
        const uint64_t address = peek(pml4, reinterpret_cast<uint64_t>(user_argv + i));
        KTEST_EXPECT(points_into_stack(address, sp));
        if (!points_into_stack(address, sp))
            break;
        const uint64_t page = vmm_virt_to_phys_in(pml4, address & ~0xFFFULL) & ~0xFFFULL;
        KTEST_EXPECT(kstring::strcmp(reinterpret_cast<const char *>(vmm_phys_to_virt(page)) + (address & 0xFFF),
                                     expected_argv[i]) == 0);
    }
    KTEST_EXPECT_EQ(peek(pml4, reinterpret_cast<uint64_t>(user_argv + 3)), 0u);

    // envp directly follows argv's terminator.
    const uint64_t *user_envp = user_argv + 4;
    const uint64_t env_address = peek(pml4, reinterpret_cast<uint64_t>(user_envp));
    KTEST_EXPECT(points_into_stack(env_address, sp));
    if (points_into_stack(env_address, sp)) {
        const uint64_t page = vmm_virt_to_phys_in(pml4, env_address & ~0xFFFULL) & ~0xFFFULL;
        KTEST_EXPECT(kstring::strcmp(reinterpret_cast<const char *>(vmm_phys_to_virt(page)) + (env_address & 0xFFF),
                                     "PATH=/bin") == 0);
    }
    KTEST_EXPECT_EQ(peek(pml4, reinterpret_cast<uint64_t>(user_envp + 1)), 0u);

    // The auxiliary vector follows envp's terminator and ends with AT_NULL.
    const uint64_t *aux = user_envp + 2;
    uint64_t seen[64] = {};
    size_t seen_count = 0;
    for (size_t i = 0; i < 32; i++) {
        const uint64_t type = peek(pml4, reinterpret_cast<uint64_t>(aux + i * 2));
        if (type == AT_NULL)
            break;
        seen[seen_count++] = type;
        KTEST_EXPECT(seen_count < sizeof(seen) / sizeof(seen[0]));
    }
    bool have[64] = {};
    for (size_t i = 0; i < seen_count; i++)
        have[seen[i] % 64] = true;
    KTEST_EXPECT(have[AT_PHDR] && have[AT_ENTRY] && have[AT_PAGESZ] && have[AT_RANDOM] && have[AT_EXECFN] &&
                 have[AT_UID] && have[AT_GID]);
    for (size_t i = 0; i < seen_count; i++) {
        const uint64_t type = peek(pml4, reinterpret_cast<uint64_t>(aux + i * 2));
        const uint64_t value = peek(pml4, reinterpret_cast<uint64_t>(aux + i * 2 + 1));
        switch (type) {
            case AT_PHDR:
                KTEST_EXPECT_EQ(value, info.phdr_vaddr);
                break;
            case AT_PHENT:
                KTEST_EXPECT_EQ(value, 56u);
                break;
            case AT_PHNUM:
                KTEST_EXPECT_EQ(value, 3u);
                break;
            case AT_PAGESZ:
                KTEST_EXPECT_EQ(value, 0x1000u);
                break;
            case AT_ENTRY:
                KTEST_EXPECT_EQ(value, info.entry);
                break;
            case AT_UID:
            case AT_EUID:
                KTEST_EXPECT_EQ(value, 7u);
                break;
            case AT_GID:
            case AT_EGID:
                KTEST_EXPECT_EQ(value, 9u);
                break;
            case AT_EXECFN: {
                // The bare file name, as Linux passes it.
                KTEST_EXPECT(points_into_stack(value, sp));
                if (points_into_stack(value, sp)) {
                    const uint64_t page = vmm_virt_to_phys_in(pml4, value & ~0xFFFULL) & ~0xFFFULL;
                    KTEST_EXPECT(
                        kstring::strcmp(reinterpret_cast<const char *>(vmm_phys_to_virt(page)) + (value & 0xFFF),
                                        "prog") == 0);
                }
                break;
            }
            default:
                break;
        }
    }

    release_loader(loader, sp);
}

// Null vectors are empty ones: the program starts with argc 0 and no
// environment.
KTEST(exec_stack_empty_vectors)
{
    uint64_t *pml4 = vmm_create_address_space();
    KTEST_EXPECT(pml4 != nullptr);
    if (!pml4)
        return;

    Process *loader = new_loader(pml4);
    KTEST_EXPECT(loader != nullptr);
    if (!loader) {
        vmm_free_address_space(pml4);
        return;
    }
    const ElfImageInfo info = {0x401000, 0x400040, 56, 1};

    const uint64_t sp = elf_setup_stack(loader, info, nullptr, nullptr, "init");
    KTEST_EXPECT(sp != 0);
    if (sp == 0) {
        vmm_free_address_space(pml4);
        aligned_free(loader);
        return;
    }
    KTEST_EXPECT_EQ(peek(pml4, sp), 0u);
    KTEST_EXPECT_EQ(peek(pml4, sp + 8), 0u);  // argv[0]
    KTEST_EXPECT_EQ(peek(pml4, sp + 16), 0u); // envp[0]

    // The auxiliary vector still follows, complete and terminated.
    size_t entries = 0;
    for (; entries < 64; entries++) {
        const uint64_t type = peek(pml4, sp + 24 + entries * 16);
        if (type == AT_NULL)
            break;
    }
    KTEST_EXPECT_EQ(entries, 17u);

    release_loader(loader, sp);
}
