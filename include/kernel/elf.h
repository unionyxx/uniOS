#pragma once
#include <uapi/elf.h>

struct Process;
struct VNode;

// What exec needs to know about a loaded image besides its entry point.
struct ElfImageInfo
{
    uint64_t entry;
    uint64_t phdr_vaddr; // the program headers at their mapped address
    uint64_t phentsize;
    uint64_t phnum;
};

[[nodiscard]] bool elf_validate(const uint8_t *data, uint64_t size);
[[nodiscard]] uint64_t elf_load(const uint8_t *data, uint64_t size, Process *proc);
// Loads the segments and reserves the main stack. `info`, when given,
// receives the image facts for the initial stack's auxiliary vector.
[[nodiscard]] uint64_t elf_load_user(const uint8_t *data, uint64_t size, Process *proc, ElfImageInfo *info = nullptr);

// A file-backed image uses only the ELF/program-header prefix while segment
// bounds refer to file_size. Complete file-owned pages are demand mapped;
// non-congruent layouts use the eager loader instead.
[[nodiscard]] bool elf_read_file(VNode *node, void *buffer, uint64_t size, uint64_t offset);
[[nodiscard]] bool elf_file_layout_supported(const uint8_t *headers, uint64_t file_size);
[[nodiscard]] uint64_t elf_load_user_file(const uint8_t *headers, uint64_t file_size, VNode *node, Process *proc,
                                          ElfImageInfo *info = nullptr);

// Size of the main stack of every user process.
constexpr uint64_t USER_STACK_SIZE = 8ULL * 1024 * 1024;

// Writes the initial stack of a freshly loaded image into the top of its
// stack VMA: argc, the argv and envp pointer arrays, the auxiliary vector
// and the strings they point at, laid out per the System V x86-64 ABI with
// a 16-byte aligned stack pointer. argv and envp are kernel arrays ending
// in a null pointer (either may itself be null). Returns the stack
// pointer, or 0 when a page could not be mapped (nothing is left mapped).
[[nodiscard]] uint64_t elf_setup_stack(Process *proc, const ElfImageInfo &info, const char *const argv[],
                                       const char *const envp[], const char *execfn);

/* Why a present-but-invalid PT_TLS was rejected; the exec refusal's serial
 * line names the field from this. None covers both a usable PT_TLS and an
 * absent one — absence is not malformation. */
enum class ElfTlsMalform
{
    None,
    FileszOverMemsz,
    OffsetBounds,
    VaddrBounds,
    AlignNotPowerOfTwo,
};

/* Walk a 64-bit little-endian ELF image's program headers for PT_TLS. On a
 * hit whose file bytes ([p_offset, p_offset + p_filesz)) stay inside the
 * image, return true with the segment's p_offset/p_memsz/p_align; the two
 * optional outs additionally yield p_vaddr (the template's landing address
 * inside a mapped PT_LOAD) and p_filesz (the file-carried prefix of the
 * block; [filesz, memsz) is the zero-filled .tbss tail). Return false —
 * with every output zeroed — when the image has no PT_TLS or is truncated
 * or malformed (same identity and phdr-table rules as elf_validate); the
 * optional malformed out says WHICH field of a present PT_TLS was invalid
 * (image-level failures report None — elf_validate owns those). */
[[nodiscard]] bool elf_tls_info(const uint8_t *image, uint64_t size, uint64_t *template_offset, uint64_t *memsz,
                                uint64_t *align, uint64_t *template_vaddr = nullptr, uint64_t *filesz = nullptr,
                                ElfTlsMalform *malformed = nullptr);

/* Install a freshly loaded image's TLS into the loader's brand-new address
 * space (its pml4 need not be on CR3 — the copy goes through the kernel
 * direct map). The template bytes are bounced through the kernel heap off
 * the image buffer, with the file-less .tbss tail zero-filled. An image
 * without PT_TLS still installs a TCB-only mapping: every user thread must
 * end up with a valid fs:0. tls_install writes the TCB tid from
 * proc->pid — the exec path's loader copy already carries the exec'ing
 * leader's pid; the boot launcher patches the tid afterwards. Returns
 * false (nothing mapped, nothing to roll back beyond the caller's loader
 * teardown) when an allocation or the install fails. */
[[nodiscard]] bool elf_install_tls(Process *proc, const uint8_t *image, uint64_t image_size);
[[nodiscard]] bool elf_install_tls_file(Process *proc, const uint8_t *headers, uint64_t file_size, VNode *node);
