#include <boot/boot_info.h>
#include <kernel/arch/x86_64/serial.h>
#include <kernel/debug.h>
#include <kernel/fs/vfs.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vma.h>
#include <kernel/mm/vmm.h>
#include <kernel/panic.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/sync/spinlock.h>
#include <libk/kstring.h>
#include <stddef.h>

STATIC_ASSERT(sizeof(FileDescriptor) == 16, "FileDescriptor size mismatch");
STATIC_ASSERT(offsetof(Process, fpu_state) == 64, "Process::fpu_state offset mismatch");
STATIC_ASSERT(offsetof(Process, pid) == 4160, "Process::pid offset mismatch");
STATIC_ASSERT(offsetof(Process, sp) == 4216, "Process::sp offset mismatch");
STATIC_ASSERT(offsetof(Process, page_table) == 4240, "Process::page_table offset mismatch");
STATIC_ASSERT(offsetof(Process, vmalist) == 4360, "Process::vmalist offset mismatch");

using kstring::memcpy;

#include <kernel/arch/x86_64/idt.h>
#include <kernel/cpu.h>
#include <kernel/irq.h>

static uint64_t *g_pml4 = nullptr;
static uint64_t g_hhdm_offset = 0;

static inline void vmm_flush_tlb_all()
{
    asm volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
}

// TLB shootdown design: every other CPU owns a small FIFO of invalidation
// requests. A sender publishes {addr, pages, seq} per target and sends one
// IPI; the target's handler drains its queue in order and acks each entry's
// sequence. Requests are NEVER cleared or overwritten before being acked, so
// a late-arriving IPI cannot be misread, skipped, or applied to the wrong
// range. The sender does not complete until every target acked, therefore an
// unmap/free can never finish while another core still caches the old
// translation. Senders wait for acks WITHOUT holding the publish lock, so a
// second invalidator queues behind the first instead of spinning with
// interrupts disabled. Preemption stays disabled across the whole operation,
// keeping the local flush, sender identity and self-drain on one CPU.
struct TlbShootdown
{
    Spinlock lock = SPINLOCK_INIT;
    volatile uint64_t sequence;
};

struct TlbRequest
{
    uint64_t addr;
    uint64_t pages;
    uint64_t seq;
};

constexpr size_t TLB_REQ_RING_SIZE = 16; // power of two
constexpr size_t TLB_REQ_RING_MASK = TLB_REQ_RING_SIZE - 1;

struct TlbCpuQueue
{
    TlbRequest ring[TLB_REQ_RING_SIZE];
    volatile uint64_t head; // entries published (sender side)
    volatile uint64_t tail; // entries processed (target side)
};

static TlbShootdown g_tlb_shootdown;
static TlbCpuQueue g_tlb_queues[CONFIG_SMP_MAX_CPUS];
static uint8_t g_tlb_shootdown_vector = 0;
#ifdef DEBUG
static uint64_t g_tlb_invalidation_calls = 0;

uint64_t vmm_debug_tlb_invalidation_count()
{
    return __atomic_load_n(&g_tlb_invalidation_calls, __ATOMIC_RELAXED);
}
#endif

static inline void tlb_flush_range_local(uint64_t addr, uint64_t pages)
{
    if (pages == 0)
        return;
    if (pages == 1) {
        asm volatile("invlpg (%0)" ::"r"(addr) : "memory");
    } else if (pages > 32) {
        vmm_flush_tlb_all();
    } else {
        for (uint64_t i = 0; i < pages; ++i) {
            asm volatile("invlpg (%0)" ::"r"(addr + i * 0x1000) : "memory");
        }
    }
}

// Drain this CPU's shootdown queue, flushing and acking each entry in order.
// Called both from the shootdown IPI handler AND by a sender while it spins
// waiting for other CPUs' acks: a sender must service its own queue too, or
// two CPUs that shoot each other down concurrently would each wait for the
// other's ack forever (both spin with interrupts disabled and neither can
// take the other's IPI).
static void tlb_drain_queue(PerCpu *cpu)
{
    if (!cpu || cpu->cpu_id >= CONFIG_SMP_MAX_CPUS)
        return;
#ifdef DEBUG
    // The flush instructions and queue acknowledgment must belong to the same
    // physical CPU. A migrated sender must never drain its old CPU's queue.
    ASSERT(cpu == cpu_get_local());
#endif

    // A sender calls this with interrupts enabled while waiting for remote
    // acks. Do not let a shootdown IPI nest another drain on this CPU: both
    // walkers could process the same tail and temporarily move tail/ack
    // backwards. The IPI handler already runs with IF clear, so this is a
    // no-op there and a short non-reentrant section for senders.
    const uint64_t irq_flags = interrupts_save_disable();
    TlbCpuQueue &q = g_tlb_queues[cpu->cpu_id];
    for (;;) {
        const uint64_t tail = q.tail;
        const uint64_t head = __atomic_load_n(&q.head, __ATOMIC_ACQUIRE);
        if (tail >= head)
            break;

        const TlbRequest req = q.ring[tail & TLB_REQ_RING_MASK];
        tlb_flush_range_local(req.addr, req.pages);

        q.tail = tail + 1;
        __atomic_store_n(&cpu->tlb_ack_sequence, req.seq, __ATOMIC_RELEASE);
    }
    interrupts_restore(irq_flags);
}

static inline void tlb_drain_local_queue()
{
    tlb_drain_queue(cpu_get_local());
}

static void tlb_shootdown_handler(uint8_t vector, void *ctx)
{
    (void)vector;
    (void)ctx;
    tlb_drain_local_queue();
}

static bool tlb_shootdown_acked(uint64_t sequence, uint32_t sender_id)
{
    for (uint32_t i = 0; i < CONFIG_SMP_MAX_CPUS; i++) {
        if (!__atomic_load_n(&g_cpus[i].online, __ATOMIC_ACQUIRE) || g_cpus[i].apic_id == sender_id)
            continue;
        if (__atomic_load_n(&g_cpus[i].tlb_ack_sequence, __ATOMIC_ACQUIRE) < sequence)
            return false;
    }
    return true;
}

static void send_tlb_shootdown_to_lagging_cpus(uint64_t sequence, uint32_t sender_id)
{
    for (uint32_t i = 0; i < CONFIG_SMP_MAX_CPUS; i++) {
        if (!__atomic_load_n(&g_cpus[i].online, __ATOMIC_ACQUIRE) || g_cpus[i].apic_id == sender_id)
            continue;
        if (__atomic_load_n(&g_cpus[i].tlb_ack_sequence, __ATOMIC_ACQUIRE) < sequence)
            apic_send_ipi_to(static_cast<uint8_t>(g_cpus[i].apic_id), g_tlb_shootdown_vector);
    }
}

// Publish one request into a target's ring. Caller holds the publish lock.
// Returns false only if the target never drains its queue within a generous
// budget, which means that CPU has interrupts disabled indefinitely.
[[nodiscard]] static bool tlb_enqueue(uint32_t slot, uint64_t addr, uint64_t pages, uint64_t seq)
{
    TlbCpuQueue &q = g_tlb_queues[slot];
    constexpr uint32_t kRingWaitBudget = 20000000u;
    for (uint32_t polls = 0;; polls++) {
        const uint64_t head = q.head;
        const uint64_t tail = __atomic_load_n(&q.tail, __ATOMIC_ACQUIRE);
        if (head - tail < TLB_REQ_RING_SIZE) {
            q.ring[head & TLB_REQ_RING_MASK] = {addr, pages, seq};
            __atomic_store_n(&q.head, head + 1, __ATOMIC_RELEASE);
            return true;
        }
        if (polls >= kRingWaitBudget)
            return false;
        asm volatile("pause");
    }
}

static void vmm_invalidate_tlb_range_pinned(uint64_t virt_start, size_t pages)
{
#ifdef DEBUG
    __atomic_add_fetch(&g_tlb_invalidation_calls, 1, __ATOMIC_RELAXED);
#endif

    tlb_flush_range_local(virt_start, pages);

    if (!apic_is_enabled() || g_tlb_shootdown_vector == 0)
        return;
    if (__atomic_load_n(&g_cpu_online_count, __ATOMIC_ACQUIRE) <= 1)
        return;

    const uint32_t sender_id = apic_get_current_id();
    bool any_target = false;

    const uint64_t sl_flags = spinlock_acquire_irqsave(&g_tlb_shootdown.lock);
    const uint64_t sequence = __atomic_add_fetch(&g_tlb_shootdown.sequence, 1, __ATOMIC_ACQ_REL);
    for (uint32_t i = 0; i < CONFIG_SMP_MAX_CPUS; i++) {
        if (!__atomic_load_n(&g_cpus[i].online, __ATOMIC_ACQUIRE) || g_cpus[i].apic_id == sender_id)
            continue;
        if (!tlb_enqueue(i, virt_start, pages, sequence)) {
            spinlock_release_irqrestore(&g_tlb_shootdown.lock, sl_flags);
            panic("vmm: TLB shootdown queue never drained");
        }
        any_target = true;
    }
    if (any_target) {
        for (uint32_t i = 0; i < CONFIG_SMP_MAX_CPUS; i++) {
            if (!__atomic_load_n(&g_cpus[i].online, __ATOMIC_ACQUIRE) || g_cpus[i].apic_id == sender_id)
                continue;
            apic_send_ipi_to(static_cast<uint8_t>(g_cpus[i].apic_id), g_tlb_shootdown_vector);
        }
    }
    spinlock_release_irqrestore(&g_tlb_shootdown.lock, sl_flags);

    if (!any_target)
        return;

    // Wait for every target WITHOUT holding the publish lock so concurrent
    // invalidators can queue behind us. The budget is generous: healthy
    // targets ack within microseconds. While spinning, keep draining our own
    // queue: if another CPU shot our ranges down at the same time, it is
    // waiting on OUR ack the same way we wait on theirs, and servicing our
    // queue here is what breaks that cycle.
    PerCpu *self = cpu_get_local();
    constexpr uint32_t kAckPollBudget = 2000000u;
    for (int attempt = 0; attempt < 40; attempt++) {
        for (uint32_t polls = 0; polls < kAckPollBudget; polls++) {
            if (tlb_shootdown_acked(sequence, sender_id))
                return;
            tlb_drain_queue(self);
            asm volatile("pause");
        }
        send_tlb_shootdown_to_lagging_cpus(sequence, sender_id);
    }
    if (tlb_shootdown_acked(sequence, sender_id))
        return;

    for (uint32_t i = 0; i < CONFIG_SMP_MAX_CPUS; i++) {
        if (!__atomic_load_n(&g_cpus[i].online, __ATOMIC_ACQUIRE) || g_cpus[i].apic_id == sender_id)
            continue;
        const uint64_t ack = __atomic_load_n(&g_cpus[i].tlb_ack_sequence, __ATOMIC_ACQUIRE);
        if (ack >= sequence)
            continue;
        const TlbCpuQueue &q = g_tlb_queues[i];
        KLOG(LogModule::Mem, LogLevel::Error,
             "vmm: shootdown lag cpu=%u apic=%u ack=%llu required=%llu head=%llu tail=%llu", i, g_cpus[i].apic_id,
             static_cast<unsigned long long>(ack), static_cast<unsigned long long>(sequence),
             static_cast<unsigned long long>(__atomic_load_n(&q.head, __ATOMIC_ACQUIRE)),
             static_cast<unsigned long long>(__atomic_load_n(&q.tail, __ATOMIC_ACQUIRE)));
    }

    // Continuing now would free/reuse pages another core still has cached:
    // guaranteed silent cross-process memory corruption. Halt diagnosably.
    panic("vmm: TLB shootdown timeout");
}

void vmm_invalidate_tlb_range(uint64_t virt_start, size_t pages)
{
    if (pages == 0)
        return;

    // The local flush, sender identity and queue drain all belong to one CPU.
    // Keep this task there through the acknowledgement wait: migrating and
    // then draining the old PerCpu queue would acknowledge a flush that was
    // actually executed on the new CPU and races the old CPU's IPI handler.
    preempt_disable();
    vmm_invalidate_tlb_range_pinned(virt_start, pages);
    preempt_enable();
}

// Called by a freshly onlined AP before it publishes its online flag: the AP
// has never run in any user address space, so nothing published before this
// moment can apply to it.
void vmm_tlb_mark_this_cpu_synced()
{
    PerCpu *cpu = cpu_get_local();
    if (!cpu)
        return;
    const uint64_t seq = __atomic_load_n(&g_tlb_shootdown.sequence, __ATOMIC_ACQUIRE);
    __atomic_store_n(&cpu->tlb_ack_sequence, seq, __ATOMIC_RELEASE);
}

void vmm_invalidate_tlb(uint64_t virt)
{
    vmm_invalidate_tlb_range(virt, 1);
}

[[nodiscard]] static bool split_huge_page(uint64_t *table, uint64_t index, int level, uint64_t virt)
{
    uint64_t entry = __atomic_load_n(&table[index], __ATOMIC_ACQUIRE);
    if (!(entry & PTE_PRESENT) || !(entry & (1ULL << 7)))
        return false;

    void *next_table_frame = pmm_alloc_frame();
    if (!next_table_frame)
        return false;

    uint64_t next_table_phys = reinterpret_cast<uint64_t>(next_table_frame);
    uint64_t *next_table_virt = reinterpret_cast<uint64_t *>(next_table_phys + g_hhdm_offset);
    kstring::zero_memory(next_table_virt, 512 * sizeof(uint64_t));

    uint64_t flags = (entry & 0xFFF) | (entry & (1ULL << 63));
    if (entry & (1ULL << 12)) {
        flags |= (1ULL << 7); // Move PAT bit from 12 (Huge) to 7 (4KB)
    } else {
        flags &= ~(1ULL << 7); // Strip Huge Page flag safely
    }

    uint64_t flush_base = 0;
    uint64_t flush_pages = 0;
    if (level == 3) {
        uint64_t base_phys = entry & 0x000FFFFFC0000000ULL;
        for (int i = 0; i < 512; i++) {
            next_table_virt[i] = (base_phys + (static_cast<uint64_t>(i) * 0x200000ULL)) | flags | (1ULL << 7);
        }
        flush_base = virt & ~0x3FFFFFFFULL;
        flush_pages = 512ULL * 512ULL;
    } else if (level == 2) {
        uint64_t base_phys = entry & 0x000FFFFFFFE00000ULL;
        for (int i = 0; i < 512; i++) {
            next_table_virt[i] = (base_phys + (static_cast<uint64_t>(i) * 0x1000ULL)) | flags;
        }
        flush_base = virt & ~0x1FFFFFULL;
        flush_pages = 512;
    } else {
        pmm_free_frame(next_table_frame);
        return false;
    }

    asm volatile("sfence" ::: "memory");
    uint64_t expected = entry;
    const uint64_t desired = next_table_phys | (flags & ~0x80ULL);
    if (!__atomic_compare_exchange_n(&table[index], &expected, desired, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        // Another core split this entry concurrently; use its table.
        pmm_free_frame(next_table_frame);
    }

    // Other cores may still cache the huge translation; drop it everywhere
    // before anyone relies on the finer-grained entries.
    vmm_invalidate_tlb_range(flush_base, static_cast<size_t>(flush_pages));
    return true;
}

[[nodiscard]] static uint64_t *get_next_level(uint64_t *current_level, uint64_t index, int level, bool alloc,
                                              uint64_t virt)
{
    if (current_level[index] & PTE_PRESENT) {
        if (current_level[index] & (1ULL << 7)) {
            if (!split_huge_page(current_level, index, level, virt))
                return nullptr;
        }
        uint64_t phys = current_level[index] & 0x000FFFFFFFFFF000ULL;
        return reinterpret_cast<uint64_t *>(phys + g_hhdm_offset);
    }

    if (!alloc)
        return nullptr;

    void *frame = pmm_alloc_frame();
    if (!frame)
        return nullptr;

    uint64_t phys = reinterpret_cast<uint64_t>(frame);
    uint64_t flags = PTE_PRESENT | PTE_WRITABLE;
    if (virt < 0x0000800000000000ULL)
        flags |= PTE_USER;

    uint64_t *next_level = reinterpret_cast<uint64_t *>(phys + g_hhdm_offset);
    kstring::zero_memory(next_level, 512 * sizeof(uint64_t));
    asm volatile("sfence" ::: "memory");

    uint64_t expected = 0;
    uint64_t desired = phys | flags;
    if (!__atomic_compare_exchange_n(&current_level[index], &expected, desired, false, __ATOMIC_SEQ_CST,
                                     __ATOMIC_SEQ_CST)) {
        pmm_free_frame(frame); // Another thread beat us to it
        return reinterpret_cast<uint64_t *>((expected & 0x000FFFFFFFFFF000ULL) + g_hhdm_offset);
    }
    return next_level;
}

void vmm_early_init()
{
    const BootInfo *boot_info = boot_get_info();
    if (boot_info) {
        g_hhdm_offset = boot_info->hhdm_offset;
    }
}

void vmm_init()
{
    uint64_t cr3;
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    g_pml4 = reinterpret_cast<uint64_t *>(cr3 + g_hhdm_offset);

    // Meridian identity-maps physical RAM for its handoff. Once the kernel is
    // running in the higher half, aliases at or above the 4 GiB mmap floor
    // would make a fresh user mapping collide with physical memory on hosts
    // with enough RAM. Drop those aliases but keep low RAM for boot code and
    // kernel tests. The HHDM remains intact, and SMP uses its own low map.
    if (g_pml4[0] & PTE_PRESENT) {
        uint64_t *identity_pdpt = reinterpret_cast<uint64_t *>((g_pml4[0] & 0x000FFFFFFFFFF000ULL) + g_hhdm_offset);
        for (size_t i = 4; i < 512; i++) // one PDPT entry per GiB
            identity_pdpt[i] = 0;
    }
    for (size_t i = 1; i < 256; i++)
        g_pml4[i] = 0;
    asm volatile("mov %0, %%cr3" ::"r"(cr3) : "memory");

    // Materialize the kernel PML4 entries for the MMIO/DMA window now, while
    // no process address space exists. Address spaces snapshot the kernel half
    // of g_pml4 at creation; a window entry created later would be invisible
    // to every existing process and a driver dereference of its DMA mapping
    // would then fatal-fault in process context.
    for (uint64_t probe = 0xFFFFFE0000000000ULL; probe < 0xFFFFFF8000000000ULL; probe += 0x8000000000ULL) {
        if (!get_next_level(g_pml4, (probe >> 39) & 0x1FF, 4, true, probe))
            panic("vmm: failed to pre-create MMIO window page tables");
    }

    // Same constraint for the kernel-stack guard region (PML4 slot 507, one
    // entry below the MMIO window's slot 508): pre-create the PML4 entry and
    // its PDPT before the first address space can snapshot the kernel half.
    // The PD/PT tables inside the region appear on demand as stacks are
    // mapped.
    if (!get_next_level(g_pml4, (VMM_KSTACK_REGION_START >> 39) & 0x1FF, 4, true, VMM_KSTACK_REGION_START))
        panic("vmm: failed to pre-create kernel-stack region page tables");

    // Initialize TLB shootdown interrupt handler
    g_tlb_shootdown_vector = idt_allocate_free_vector();
    if (g_tlb_shootdown_vector != 0) {
        irq_register_vector_handler(g_tlb_shootdown_vector, tlb_shootdown_handler, nullptr);
    }
}

uint64_t vmm_phys_to_virt(uint64_t phys)
{
    return phys + g_hhdm_offset;
}

enum class MapSlotMode
{
    Fresh,  // slot must be empty; a present entry is an error
    Replace // overwrite a present entry (COW, mprotect, cache-type remap)
};

// Walks to the leaf PTE and installs phys|flags atomically. In Fresh mode a
// present slot fails instead of silently leaking the previously mapped frame;
// in Replace mode the entry is overwritten in place.
[[nodiscard]] static Result<void> map_page_core(uint64_t *target_pml4, uint64_t virt, uint64_t phys, uint64_t flags,
                                                MapSlotMode mode)
{
    if (virt >= KERNEL_STACK_TOP && (flags & PTE_USER))
        panic("vmm: kernel address with PTE_USER");
    if (virt < 0x0000800000000000ULL && !(flags & PTE_USER))
        panic("vmm: userspace address without PTE_USER");

    uint64_t *pdpt = get_next_level(target_pml4, (virt >> 39) & 0x1FF, 4, true, virt);
    if (!pdpt)
        return Error::NoMemory;

    uint64_t *pd = get_next_level(pdpt, (virt >> 30) & 0x1FF, 3, true, virt);
    if (!pd)
        return Error::NoMemory;

    uint64_t *pt = get_next_level(pd, (virt >> 21) & 0x1FF, 2, true, virt);
    if (!pt)
        return Error::NoMemory;

    uint64_t *slot = &pt[(virt >> 12) & 0x1FF];
    const uint64_t desired = phys | flags;

    if (mode == MapSlotMode::Replace) {
        __atomic_store_n(slot, desired, __ATOMIC_RELEASE);
        asm volatile("sfence" ::: "memory");
        return Result<void>::success();
    }

    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n(slot, &expected, desired, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if ((expected & PTE_PRESENT) == 0)
            return Error::NoMemory; // raced with an intermediate state
        return Error::Exists;       // already mapped: refuse to clobber/leak
    }
    asm volatile("sfence" ::: "memory");
    return Result<void>::success();
}

Result<void> vmm_map_page_in(uint64_t *target_pml4, uint64_t virt, uint64_t phys, uint64_t flags)
{
    return map_page_core(target_pml4, virt, phys, flags, MapSlotMode::Fresh);
}

Result<void> vmm_replace_page_in(uint64_t *pml4, uint64_t virt, uint64_t phys, uint64_t flags)
{
    return map_page_core(pml4, virt, phys, flags, MapSlotMode::Replace);
}

Result<void> vmm_map_page(uint64_t virt, uint64_t phys, uint64_t flags)
{
    uint64_t *pml4 = g_pml4;
    Process *curr = process_get_current();
    if (curr && curr->page_table)
        pml4 = curr->page_table;

    Result<void> res = vmm_map_page_in(pml4, virt, phys, flags);
    if (res.ok()) {
        vmm_invalidate_tlb(virt);
    }
    return res;
}

Result<void> vmm_replace_page(uint64_t virt, uint64_t phys, uint64_t flags)
{
    uint64_t *pml4 = g_pml4;
    Process *curr = process_get_current();
    if (curr && curr->page_table)
        pml4 = curr->page_table;

    Result<void> res = vmm_replace_page_in(pml4, virt, phys, flags);
    if (res.ok()) {
        vmm_invalidate_tlb(virt);
    }
    return res;
}

[[nodiscard]] static bool vmm_map_page_no_flush_in(uint64_t *pml4, uint64_t virt, uint64_t phys, uint64_t flags)
{
    return map_page_core(pml4, virt, phys, flags, MapSlotMode::Fresh).ok();
}

[[nodiscard]] static bool vmm_replace_page_no_flush_in(uint64_t *pml4, uint64_t virt, uint64_t phys, uint64_t flags)
{
    return map_page_core(pml4, virt, phys, flags, MapSlotMode::Replace).ok();
}

uint64_t vmm_virt_to_phys_in(const uint64_t *pml4, uint64_t virt)
{
    if (!pml4)
        return 0;

    uint64_t pml4_index = (virt >> 39) & 0x1FF;
    if (!(pml4[pml4_index] & PTE_PRESENT))
        return 0;

    const uint64_t *pdpt =
        reinterpret_cast<const uint64_t *>((pml4[pml4_index] & 0x000FFFFFFFFFF000ULL) + g_hhdm_offset);
    uint64_t pdpt_index = (virt >> 30) & 0x1FF;
    if (!(pdpt[pdpt_index] & PTE_PRESENT))
        return 0;
    if (pdpt[pdpt_index] & (1ULL << 7)) {
        return (pdpt[pdpt_index] & 0x000FFFFFC0000000ULL) + (virt & 0x3FFFFFFFULL);
    }

    const uint64_t *pd = reinterpret_cast<const uint64_t *>((pdpt[pdpt_index] & 0x000FFFFFFFFFF000ULL) + g_hhdm_offset);
    uint64_t pd_index = (virt >> 21) & 0x1FF;
    if (!(pd[pd_index] & PTE_PRESENT))
        return 0;
    if (pd[pd_index] & (1ULL << 7)) {
        return (pd[pd_index] & 0x000FFFFFFFE00000ULL) + (virt & 0x1FFFFFULL);
    }

    const uint64_t *pt = reinterpret_cast<const uint64_t *>((pd[pd_index] & 0x000FFFFFFFFFF000ULL) + g_hhdm_offset);
    uint64_t pt_index = (virt >> 12) & 0x1FF;
    if (!(pt[pt_index] & PTE_PRESENT))
        return 0;

    return (pt[pt_index] & 0x000FFFFFFFFFF000ULL) + (virt & 0xFFFULL);
}

uint64_t vmm_virt_to_phys(uint64_t virt)
{
    const uint64_t *pml4 = g_pml4;
    const Process *curr = process_get_current();
    if (curr && curr->page_table)
        pml4 = curr->page_table;
    return vmm_virt_to_phys_in(pml4, virt);
}

uint64_t vmm_get_page_flags_in(const uint64_t *pml4, uint64_t virt)
{
    if (!pml4)
        return 0;

    uint64_t pml4_index = (virt >> 39) & 0x1FF;
    if (!(pml4[pml4_index] & PTE_PRESENT))
        return 0;

    const uint64_t *pdpt =
        reinterpret_cast<const uint64_t *>((pml4[pml4_index] & 0x000FFFFFFFFFF000ULL) + g_hhdm_offset);
    uint64_t pdpt_index = (virt >> 30) & 0x1FF;
    if (!(pdpt[pdpt_index] & PTE_PRESENT) || (pdpt[pdpt_index] & (1ULL << 7)))
        return 0;

    const uint64_t *pd = reinterpret_cast<const uint64_t *>((pdpt[pdpt_index] & 0x000FFFFFFFFFF000ULL) + g_hhdm_offset);
    uint64_t pd_index = (virt >> 21) & 0x1FF;
    if (!(pd[pd_index] & PTE_PRESENT) || (pd[pd_index] & (1ULL << 7)))
        return 0;

    const uint64_t *pt = reinterpret_cast<const uint64_t *>((pd[pd_index] & 0x000FFFFFFFFFF000ULL) + g_hhdm_offset);
    uint64_t pt_index = (virt >> 12) & 0x1FF;
    if (!(pt[pt_index] & PTE_PRESENT))
        return 0;

    return pt[pt_index] & (0xFFFULL | PTE_NX | PTE_SHARED | PTE_EXTERNAL);
}

uint64_t *vmm_get_kernel_pml4()
{
    return g_pml4;
}

static void vmm_unmap_page_no_flush_in(uint64_t *target_pml4, uint64_t virt)
{
    uint64_t *pdpt = get_next_level(target_pml4, (virt >> 39) & 0x1FF, 4, false, virt);
    if (!pdpt)
        return;

    uint64_t *pd = get_next_level(pdpt, (virt >> 30) & 0x1FF, 3, false, virt);
    if (!pd)
        return;

    uint64_t *pt = get_next_level(pd, (virt >> 21) & 0x1FF, 2, false, virt);
    if (!pt)
        return;

    pt[(virt >> 12) & 0x1FF] = 0;
}

void vmm_unmap_page_in(uint64_t *target_pml4, uint64_t virt)
{
    vmm_unmap_page_no_flush_in(target_pml4, virt);
    vmm_invalidate_tlb(virt);
}

void vmm_unmap_page_no_flush(uint64_t *pml4, uint64_t virt)
{
    vmm_unmap_page_no_flush_in(pml4, virt);
}

uint64_t *vmm_create_address_space()
{
    void *frame = pmm_alloc_frame();
    if (!frame)
        return nullptr;

    uint64_t *new_pml4 = reinterpret_cast<uint64_t *>(reinterpret_cast<uint64_t>(frame) + g_hhdm_offset);
    kstring::zero_memory(new_pml4, 512 * sizeof(uint64_t));

    for (int i = 256; i < 512; i++) {
        new_pml4[i] = g_pml4[i];
    }

    return new_pml4;
}

uint64_t vmm_get_hhdm_offset()
{
    return g_hhdm_offset;
}

static void free_page_table_level(uint64_t *table, int level);

[[nodiscard]] static bool clone_page_table_level(uint64_t *src, uint64_t *dst, int level, bool *downgraded)
{
    for (int i = 0; i < 512; i++) {
        if (!(src[i] & PTE_PRESENT)) {
            dst[i] = 0;
            continue;
        }

        uint64_t src_phys = src[i] & 0x000FFFFFFFFFF000ULL;
        uint64_t flags = src[i] & (0xFFFULL | PTE_NX | PTE_SHARED | PTE_EXTERNAL);

        if (level == 1) {
            if (flags & PTE_EXTERNAL) {
                // Framebuffer and other device mappings are shared by the
                // address spaces, but their physical pages are not PMM-owned.
                dst[i] = src_phys | flags;
            } else if (flags & PTE_SHARED) {
                pmm_refcount_inc(reinterpret_cast<void *>(src_phys));
                dst[i] = src_phys | flags;
            } else {
                pmm_refcount_inc(reinterpret_cast<void *>(src_phys));
                if (flags & PTE_WRITABLE) {
                    flags &= ~PTE_WRITABLE;
                    src[i] &= ~PTE_WRITABLE;
                    if (downgraded)
                        *downgraded = true;
                }
                dst[i] = src_phys | flags;
            }
        } else {
            if (src[i] & (1ULL << 7)) {
                panic("vmm_clone: huge pages in userspace are not supported");
            }

            void *next_level_frame = pmm_alloc_frame();
            if (!next_level_frame) {
                KLOG(LogModule::Mem, LogLevel::Error, "clone_page_table_level: pmm_alloc_frame failed at level %d",
                     level);
                free_page_table_level(dst, level);
                return false;
            }

            uint64_t *next_level_virt =
                reinterpret_cast<uint64_t *>(reinterpret_cast<uint64_t>(next_level_frame) + g_hhdm_offset);
            uint64_t *src_table = reinterpret_cast<uint64_t *>(src_phys + g_hhdm_offset);
            kstring::zero_memory(next_level_virt, 512 * sizeof(uint64_t));

            if (!clone_page_table_level(src_table, next_level_virt, level - 1, downgraded)) {
                pmm_free_frame(next_level_frame);
                free_page_table_level(dst, level);
                return false;
            }
            dst[i] = reinterpret_cast<uint64_t>(next_level_frame) | flags;
        }
    }
    return true;
}

uint64_t *vmm_clone_address_space(const uint64_t *src_pml4, bool *downgrade_out)
{
    if (!src_pml4)
        return nullptr;
    bool downgraded = false;
    if (downgrade_out)
        *downgrade_out = false;

    void *frame = pmm_alloc_frame();
    if (!frame)
        return nullptr;

    uint64_t *new_pml4 = reinterpret_cast<uint64_t *>(reinterpret_cast<uint64_t>(frame) + g_hhdm_offset);
    kstring::zero_memory(new_pml4, 512 * sizeof(uint64_t));

    for (int i = 256; i < 512; i++) {
        new_pml4[i] = src_pml4[i];
    }

    for (int i = 0; i < 256; i++) {
        if (!(src_pml4[i] & PTE_PRESENT)) {
            new_pml4[i] = 0;
            continue;
        }

        uint64_t src_phys = src_pml4[i] & 0x000FFFFFFFFFF000ULL;
        uint64_t flags = src_pml4[i] & (0xFFFULL | PTE_NX);

        void *new_pdpt = pmm_alloc_frame();
        if (!new_pdpt) {
            KLOG(LogModule::Mem, LogLevel::Error, "vmm_clone_address_space: failed to allocate PDPT for index %d", i);
            vmm_free_address_space(new_pml4);
            if (downgrade_out)
                *downgrade_out = downgraded;
            return nullptr;
        }

        uint64_t *new_pdpt_virt = reinterpret_cast<uint64_t *>(reinterpret_cast<uint64_t>(new_pdpt) + g_hhdm_offset);
        uint64_t *src_pdpt = reinterpret_cast<uint64_t *>(src_phys + g_hhdm_offset);
        kstring::zero_memory(new_pdpt_virt, 512 * sizeof(uint64_t));

        if (!clone_page_table_level(src_pdpt, new_pdpt_virt, 3, &downgraded)) {
            pmm_free_frame(new_pdpt);
            vmm_free_address_space(new_pml4);
            if (downgrade_out)
                *downgrade_out = downgraded;
            return nullptr;
        }
        new_pml4[i] = reinterpret_cast<uint64_t>(new_pdpt) | flags;
    }

    asm volatile("sfence" ::: "memory");

    if (downgrade_out) {
        *downgrade_out = downgraded;
    } else if (downgraded) {
        uint64_t current_cr3;
        asm volatile("mov %%cr3, %0" : "=r"(current_cr3));
        if ((current_cr3 & ~0xFFFULL) == (reinterpret_cast<uint64_t>(src_pml4) - g_hhdm_offset))
            asm volatile("mov %0, %%cr3" ::"r"(current_cr3) : "memory");
    }

    return new_pml4;
}

static void free_page_table_level(uint64_t *table, int level)
{
    for (int i = 0; i < 512; i++) {
        if (!(table[i] & PTE_PRESENT))
            continue;

        uint64_t phys = table[i] & 0x000FFFFFFFFFF000ULL;
        if (level == 1) {
            if (!(table[i] & PTE_EXTERNAL) && pmm_is_managed(reinterpret_cast<void *>(phys))) {
                pmm_refcount_dec(reinterpret_cast<void *>(phys));
            }
        } else {
            uint64_t *sub_table = reinterpret_cast<uint64_t *>(phys + g_hhdm_offset);
            free_page_table_level(sub_table, level - 1);
            pmm_free_frame(reinterpret_cast<void *>(phys));
        }
    }
}

void vmm_free_address_space(const uint64_t *target_pml4)
{
    if (!target_pml4 || target_pml4 == g_pml4)
        return;

    for (int i = 0; i < 256; i++) {
        if (!(target_pml4[i] & PTE_PRESENT))
            continue;

        uint64_t phys = target_pml4[i] & 0x000FFFFFFFFFF000ULL;
        uint64_t *pdpt = reinterpret_cast<uint64_t *>(phys + g_hhdm_offset);
        free_page_table_level(pdpt, 3);
        pmm_free_frame(reinterpret_cast<void *>(phys));
    }

    pmm_free_frame(reinterpret_cast<void *>(reinterpret_cast<uint64_t>(target_pml4) - g_hhdm_offset));
}

void vmm_switch_address_space(const uint64_t *new_pml4_phys)
{
    asm volatile("mov %0, %%cr3" ::"r"(new_pml4_phys) : "memory");
    PerCpu *cpu = cpu_get_local();
    if (cpu)
        cpu->current_cr3_phys = reinterpret_cast<uint64_t>(new_pml4_phys);
}

void vmm_set_page_flags(uint64_t virt, uint64_t flags)
{
    uint64_t *pml4 = g_pml4;
    Process *curr = process_get_current();
    if (curr && curr->page_table)
        pml4 = curr->page_table;

    uint64_t *pdpt = get_next_level(pml4, (virt >> 39) & 0x1FF, 4, false, virt);
    if (!pdpt)
        return;

    uint64_t *pd = get_next_level(pdpt, (virt >> 30) & 0x1FF, 3, false, virt);
    if (!pd)
        return;

    uint64_t *pt = get_next_level(pd, (virt >> 21) & 0x1FF, 2, false, virt);
    if (!pt)
        return;

    uint64_t index = (virt >> 12) & 0x1FF;
    if (!(pt[index] & PTE_PRESENT))
        return;

    uint64_t old_entry = pt[index];
    uint64_t phys = old_entry & 0x000FFFFFFFFFF000ULL;
    uint64_t preserved = old_entry & (PTE_PRESENT | PTE_USER | PTE_SHARED | PTE_EXTERNAL);

    pt[index] = phys | flags | preserved;
    vmm_invalidate_tlb(virt);
}

void vmm_protect_kernel()
{
    const BootInfo *boot_info = boot_get_info();
    if (!boot_info)
        return;

    extern char __text_start[], __text_end[];
    extern char __rodata_start[], __rodata_end[];
    extern char __requests_start[], __requests_end[];
    extern char __data_start[], __kernel_end[];

    auto protect_range = [](uintptr_t start, uintptr_t end, uint64_t flags) {
        uintptr_t start_aligned = start & ~0xFFFULL;
        uintptr_t end_aligned = (end + 0xFFF) & ~0xFFFULL;
        for (uintptr_t virt = start_aligned; virt < end_aligned; virt += 0x1000) {
            vmm_set_page_flags(virt, flags);
        }
    };

    KLOG(LogModule::Mem, LogLevel::Info, "protecting kernel sections");
    protect_range(reinterpret_cast<uintptr_t>(__text_start), reinterpret_cast<uintptr_t>(__text_end), PTE_PRESENT);
    protect_range(reinterpret_cast<uintptr_t>(__rodata_start), reinterpret_cast<uintptr_t>(__rodata_end),
                  PTE_PRESENT | PTE_NX);
    protect_range(reinterpret_cast<uintptr_t>(__requests_start), reinterpret_cast<uintptr_t>(__requests_end),
                  PTE_PRESENT | PTE_NX);
    protect_range(reinterpret_cast<uintptr_t>(__data_start), reinterpret_cast<uintptr_t>(__kernel_end),
                  PTE_PRESENT | PTE_WRITABLE | PTE_NX);
    KLOG(LogModule::Mem, LogLevel::Info, "kernel sections protected");
}

static uint64_t g_mmio_next_virt = 0xFFFFFE0000000000ULL;
static const uint64_t g_mmio_limit_virt = 0xFFFFFF8000000000ULL;
static Spinlock g_dma_lock = SPINLOCK_INIT;
static constexpr uint64_t MASSIVE_MAPPING_THRESHOLD = 16ULL * 1024ULL * 1024ULL * 1024ULL;

struct DMAVirtRange
{
    uint64_t virt;
    uint64_t size;
};

static constexpr size_t MAX_DMA_FREE_RANGES = 64;
static DMAVirtRange g_dma_free_ranges[MAX_DMA_FREE_RANGES] = {};

static uint64_t dma_alloc_virt_range(uint64_t size)
{
    uint64_t sl_flags = spinlock_acquire_irqsave(&g_dma_lock);
    for (size_t i = 0; i < MAX_DMA_FREE_RANGES; i++) {
        if (g_dma_free_ranges[i].size < size)
            continue;

        uint64_t virt = g_dma_free_ranges[i].virt;
        g_dma_free_ranges[i].virt += size;
        g_dma_free_ranges[i].size -= size;
        if (g_dma_free_ranges[i].size == 0)
            g_dma_free_ranges[i] = {};
        spinlock_release_irqrestore(&g_dma_lock, sl_flags);
        return virt;
    }

    if (size == 0 || size > MASSIVE_MAPPING_THRESHOLD) {
        spinlock_release_irqrestore(&g_dma_lock, sl_flags);
        panic("vmm: sanity check failed: massive/invalid dma allocation requested");
    }

    if (g_mmio_next_virt > g_mmio_limit_virt || (g_mmio_limit_virt - g_mmio_next_virt) < size) {
        spinlock_release_irqrestore(&g_dma_lock, sl_flags);
        panic("vmm: mmio/dma virtual address space exhausted");
    }

    uint64_t virt = g_mmio_next_virt;
    g_mmio_next_virt += size;
    spinlock_release_irqrestore(&g_dma_lock, sl_flags);
    return virt;
}

static void dma_free_virt_range(uint64_t virt, uint64_t size)
{
    if (virt == 0 || size == 0)
        return;

    uint64_t sl_flags = spinlock_acquire_irqsave(&g_dma_lock);
    bool inserted = false;

    for (size_t i = 0; i < MAX_DMA_FREE_RANGES; i++) {
        if (g_dma_free_ranges[i].size == 0)
            continue;
        if (g_dma_free_ranges[i].virt + g_dma_free_ranges[i].size == virt) {
            g_dma_free_ranges[i].size += size;
            inserted = true;
            break;
        }
        if (virt + size == g_dma_free_ranges[i].virt) {
            g_dma_free_ranges[i].virt = virt;
            g_dma_free_ranges[i].size += size;
            inserted = true;
            break;
        }
    }

    if (!inserted) {
        for (size_t i = 0; i < MAX_DMA_FREE_RANGES; i++) {
            if (g_dma_free_ranges[i].size == 0) {
                g_dma_free_ranges[i] = {virt, size};
                inserted = true;
                break;
            }
        }
    }

    if (!inserted) {
        KLOG(LogModule::Mem, LogLevel::Error, "vmm: DMA free range list exhausted, leaking %llu bytes", size);
    }

    for (size_t i = 0; i < MAX_DMA_FREE_RANGES; i++) {
        if (g_dma_free_ranges[i].size == 0)
            continue;
        for (size_t j = i + 1; j < MAX_DMA_FREE_RANGES; j++) {
            if (g_dma_free_ranges[j].size == 0)
                continue;

            if (g_dma_free_ranges[i].virt + g_dma_free_ranges[i].size == g_dma_free_ranges[j].virt) {
                g_dma_free_ranges[i].size += g_dma_free_ranges[j].size;
                g_dma_free_ranges[j] = {};
                j = i;
                continue;
            }
            if (g_dma_free_ranges[j].virt + g_dma_free_ranges[j].size == g_dma_free_ranges[i].virt) {
                g_dma_free_ranges[i].virt = g_dma_free_ranges[j].virt;
                g_dma_free_ranges[i].size += g_dma_free_ranges[j].size;
                g_dma_free_ranges[j] = {};
                j = i;
            }
        }
    }
    spinlock_release_irqrestore(&g_dma_lock, sl_flags);
}

uint64_t vmm_map_mmio(uint64_t phys_addr, uint64_t size)
{
    if (size == 0)
        return 0;

    uint64_t phys_page = phys_addr & ~0xFFFULL;
    uint64_t offset = phys_addr & 0xFFF;
    if (size > UINT64_MAX - offset || size + offset > UINT64_MAX - 0xFFFULL)
        return 0;

    uint64_t pages = (size + offset + 0xFFFULL) / 0x1000ULL;
    if (pages == 0 || pages > UINT64_MAX / 0x1000ULL)
        return 0;

    uint64_t map_size = pages * 0x1000ULL;
    if (map_size > MASSIVE_MAPPING_THRESHOLD)
        panic("vmm: sanity check failed: massive mmio mapping requested");

    if (g_mmio_next_virt > g_mmio_limit_virt || (g_mmio_limit_virt - g_mmio_next_virt) < map_size)
        panic("vmm: mmio virtual address space exhausted");

    uint64_t virt_base = dma_alloc_virt_range(map_size);

    if (pages > 1024) {
        BOOT_LOG("vmm: mapping large MMIO region: %llu pages (0x%lx -> 0x%lx)", pages, phys_page, virt_base);
    }

    for (uint64_t i = 0; i < pages; i++) {
        if (pages > 16384 && (i % 8192 == 0)) {
            BOOT_LOG("vmm: mapping progress: %llu/%llu pages", i, pages);
        }
        if (!vmm_map_page_no_flush_in(g_pml4, virt_base + i * 0x1000, phys_page + i * 0x1000, PTE_MMIO)) {
            for (uint64_t j = 0; j < i; j++) {
                vmm_unmap_page_no_flush_in(g_pml4, virt_base + j * 0x1000);
            }
            vmm_invalidate_tlb_range(virt_base, i);
            dma_free_virt_range(virt_base, map_size);
            return 0;
        }
    }

    vmm_invalidate_tlb_range(virt_base, pages);
    return virt_base + offset;
}

DMAAllocation vmm_alloc_dma_with_flags(size_t pages, uint64_t flags)
{
    DMAAllocation alloc = {0, 0, 0};
    if (pages == 0)
        return alloc;

    // VMM_DMA_32BIT is an allocation policy bit, never part of a PTE entry.
    const bool dma32 = (flags & VMM_DMA_32BIT) != 0;
    const uint64_t pte_flags = flags & ~VMM_DMA_32BIT;

    void *phys_ptr = dma32 ? pmm_alloc_frames_dma32(pages) : pmm_alloc_frames(pages);
    if (!phys_ptr)
        return alloc;

    if (pages > UINT64_MAX / 0x1000ULL) {
        pmm_free_frames(phys_ptr, pages);
        return alloc;
    }

    uint64_t phys = reinterpret_cast<uint64_t>(phys_ptr);
    uint64_t size = static_cast<uint64_t>(pages) * 0x1000ULL;
    uint64_t virt_base = dma_alloc_virt_range(size);

    for (size_t i = 0; i < pages; i++) {
        if (!vmm_map_page_no_flush_in(g_pml4, virt_base + i * 0x1000, phys + i * 0x1000, pte_flags)) {
            for (size_t j = 0; j < i; j++) {
                vmm_unmap_page_no_flush_in(g_pml4, virt_base + j * 0x1000);
            }
            vmm_invalidate_tlb_range(virt_base, i);
            pmm_free_frames(reinterpret_cast<void *>(phys), pages);
            dma_free_virt_range(virt_base, size);
            return alloc;
        }
    }

    vmm_invalidate_tlb_range(virt_base, pages);

    alloc.virt = virt_base;
    alloc.phys = phys;
    alloc.size = size;
    return alloc;
}

DMAAllocation vmm_alloc_dma(size_t pages)
{
    return vmm_alloc_dma_with_flags(pages, PTE_UC);
}

void vmm_remap_framebuffer(uint64_t virt_addr, uint64_t size)
{
    if (size == 0)
        return;
    if (virt_addr > UINT64_MAX - size || virt_addr + size > UINT64_MAX - 0xFFFULL)
        return;

    uint64_t virt_start = virt_addr & ~0xFFFULL;
    uint64_t virt_end = (virt_addr + size + 0xFFFULL) & ~0xFFFULL;
    if (virt_end < virt_start)
        return;

    uint64_t pages = (virt_end - virt_start) / 0x1000ULL;

    uint64_t *pml4 = g_pml4;
    Process *curr = process_get_current();
    if (curr && curr->page_table)
        pml4 = curr->page_table;

    for (uint64_t i = 0; i < pages; i++) {
        uint64_t v = virt_start + i * 0x1000;
        uint64_t phys = vmm_virt_to_phys(v);
        if (phys == 0) {
            KLOG(LogModule::Mem, LogLevel::Warn, "vmm: framebuffer hole at virt 0x%lx, page stays uncached", v);
            continue;
        }

        uint64_t pml4_index = (v >> 39) & 0x1FF;
        // NX: a writable framebuffer must never be executable.
        uint64_t flags = PTE_PRESENT | PTE_WRITABLE | PTE_WC | PTE_SHARED | PTE_NX;
        if (g_pml4[pml4_index] & PTE_USER)
            flags |= PTE_USER;

        // The bootloader identity-mapped these pages WB; replace in place.
        (void)vmm_replace_page_no_flush_in(pml4, v, phys & ~0xFFFULL, flags);
    }
    vmm_invalidate_tlb_range(virt_start, pages);
}

void vmm_free_dma(const DMAAllocation &alloc)
{
    if (alloc.size == 0)
        return;
    size_t pages = (alloc.size + 4095) / 4096;
    for (size_t i = 0; i < pages; i++) {
        vmm_unmap_page_no_flush_in(g_pml4, alloc.virt + i * 4096);
    }
    // Every core must drop the translation BEFORE the frames return to the
    // pool, or a stale remote TLB entry can keep DMAing/writing into a frame
    // that another subsystem now owns.
    vmm_invalidate_tlb_range(alloc.virt, pages);
    pmm_free_frames(reinterpret_cast<void *>(alloc.phys), pages);
    dma_free_virt_range(alloc.virt, alloc.size);
}

// ---------------------------------------------------------------------------
// Kernel-stack guard region
// ---------------------------------------------------------------------------

static_assert(VMM_KSTACK_REGION_START < VMM_KSTACK_REGION_END, "stack region must be non-empty");
static_assert((VMM_KSTACK_REGION_START & 0x3FFFFFFFULL) == 0, "stack region must be 1 GiB-aligned (one PDPT entry)");
static_assert(VMM_KSTACK_REGION_END == 0xFFFFFE0000000000ULL, "stack region must end where the MMIO window begins");
static_assert(VMM_KSTACK_PAGES == 17, "16 stack pages plus one guard page per slot");
static_assert(VMM_KSTACK_REGION_CAPACITY >= 4096, "stack region must hold at least the design's 4096 stacks");

// Slot registry for the kernel-stack region. A leaf lock exactly like the
// DMA window's g_dma_lock: taken only from task context (the scheduler's
// stack create/free paths), never under g_sched_lock — creation paths take
// the scheduler lock strictly after a stack is mapped, and every free path
// (process_free_now, thread_create_unwind) runs strictly after it is
// released.
static Spinlock g_kstack_lock = SPINLOCK_INIT;
static uint64_t g_kstack_next_slot = 0; // bump cursor, in slots
// LIFO of freed slot indices. A push implies that slot is currently live,
// so the count can never exceed VMM_KSTACK_REGION_CAPACITY: free slots +
// live slots + un-bumped slots == capacity at all times.
static uint32_t g_kstack_free_count = 0;
static uint32_t g_kstack_free_list[VMM_KSTACK_REGION_CAPACITY];

// Returns a slot to the registry (caller must have cleared the slot's PTEs
// and completed the range flush first).
static void vmm_kstack_slot_release(uint64_t slot)
{
    const uint64_t sl_flags = spinlock_acquire_irqsave(&g_kstack_lock);
    g_kstack_free_list[g_kstack_free_count++] = static_cast<uint32_t>(slot);
    spinlock_release_irqrestore(&g_kstack_lock, sl_flags);
}

bool vmm_is_kernel_stack_region(uint64_t addr)
{
    return addr >= VMM_KSTACK_REGION_START && addr < VMM_KSTACK_REGION_END;
}

uint64_t vmm_map_kernel_stack(uint64_t stack_phys)
{
    if (!stack_phys)
        return 0;

    const uint64_t sl_flags = spinlock_acquire_irqsave(&g_kstack_lock);
    uint64_t slot;
    if (g_kstack_free_count != 0) {
        slot = g_kstack_free_list[--g_kstack_free_count];
    } else if (g_kstack_next_slot < VMM_KSTACK_REGION_CAPACITY) {
        slot = g_kstack_next_slot++;
    } else {
        spinlock_release_irqrestore(&g_kstack_lock, sl_flags);
        KLOG(LogModule::Mem, LogLevel::Error, "vmm: kernel-stack region exhausted (%llu stacks live)",
             (unsigned long long)VMM_KSTACK_REGION_CAPACITY);
        return 0;
    }
    spinlock_release_irqrestore(&g_kstack_lock, sl_flags);

    const uint64_t guard_va = VMM_KSTACK_REGION_START + slot * VMM_KSTACK_SLOT_SIZE;
    const uint64_t stack_base = guard_va + 0x1000;
    const uint64_t stack_pages = KERNEL_STACK_SIZE / 4096;

    // Guard first: the slot's lowest page is deliberately non-present, so a
    // kernel-mode access below a mapped stack's base faults into
    // vmm_handle_page_fault's overflow panic instead of silently corrupting
    // whatever lives below the stack.
    if (!vmm_map_page_no_flush_in(g_pml4, guard_va, 0, PTE_KSTACK_GUARD)) {
        vmm_kstack_slot_release(slot);
        return 0;
    }
    for (uint64_t i = 0; i < stack_pages; i++) {
        if (!vmm_map_page_no_flush_in(g_pml4, stack_base + i * 0x1000, stack_phys + i * 0x1000,
                                      PTE_PRESENT | PTE_WRITABLE)) {
            vmm_unmap_page_no_flush_in(g_pml4, guard_va);
            for (uint64_t j = 0; j < i; j++) {
                vmm_unmap_page_no_flush_in(g_pml4, stack_base + j * 0x1000);
            }
            vmm_invalidate_tlb_range(guard_va, i + 1);
            vmm_kstack_slot_release(slot);
            return 0;
        }
    }

    // Fresh translations, but a remote core may have cached a non-present
    // paging-structure entry for this range (a failed walk of the region),
    // so complete the flush like the DMA map path before any task switch
    // can touch the new VAs.
    vmm_invalidate_tlb_range(guard_va, VMM_KSTACK_PAGES);
    return stack_base;
}

void vmm_unmap_kernel_stack(uint64_t stack_base)
{
    if (!vmm_is_kernel_stack_region(stack_base) ||
        ((stack_base - VMM_KSTACK_REGION_START - 0x1000) % VMM_KSTACK_SLOT_SIZE) != 0) {
        KLOG(LogModule::Mem, LogLevel::Error, "vmm: kernel stack unmap of non-region base 0x%lx", stack_base);
        return;
    }

    const uint64_t slot = (stack_base - VMM_KSTACK_REGION_START - 0x1000) / VMM_KSTACK_SLOT_SIZE;
    const uint64_t guard_va = stack_base - 0x1000;
    const uint64_t stack_pages = KERNEL_STACK_SIZE / 4096;

    for (uint64_t i = 0; i < stack_pages; i++) {
        vmm_unmap_page_no_flush_in(g_pml4, stack_base + i * 0x1000);
    }
    vmm_unmap_page_no_flush_in(g_pml4, guard_va);

    // Flush-before-free invariant (mirrors vmm_free_dma): every core must
    // drop the translations BEFORE the caller returns the frames to the PMM,
    // or a stale remote entry can write into a frame another subsystem now
    // owns. The VA range is private to one dead task, so nothing faults on
    // it meanwhile.
    vmm_invalidate_tlb_range(guard_va, VMM_KSTACK_PAGES);

    vmm_kstack_slot_release(slot);
}

uint64_t vmm_get_pte_in(const uint64_t *pml4, uint64_t virt)
{
    if (!pml4)
        return 0;

    uint64_t pml4_index = (virt >> 39) & 0x1FF;
    if (!(pml4[pml4_index] & PTE_PRESENT))
        return 0;

    const uint64_t *pdpt =
        reinterpret_cast<const uint64_t *>((pml4[pml4_index] & 0x000FFFFFFFFFF000ULL) + g_hhdm_offset);
    uint64_t pdpt_index = (virt >> 30) & 0x1FF;
    if (!(pdpt[pdpt_index] & PTE_PRESENT) || (pdpt[pdpt_index] & (1ULL << 7)))
        return 0;

    const uint64_t *pd = reinterpret_cast<const uint64_t *>((pdpt[pdpt_index] & 0x000FFFFFFFFFF000ULL) + g_hhdm_offset);
    uint64_t pd_index = (virt >> 21) & 0x1FF;
    if (!(pd[pd_index] & PTE_PRESENT) || (pd[pd_index] & (1ULL << 7)))
        return 0;

    const uint64_t *pt = reinterpret_cast<const uint64_t *>((pd[pd_index] & 0x000FFFFFFFFFF000ULL) + g_hhdm_offset);
    return pt[(virt >> 12) & 0x1FF];
}

#ifdef DEBUG
static void (*g_file_populate_test_hook)(uint64_t) = nullptr;
static void (*g_file_dirty_test_hook)(uint64_t) = nullptr;

void vmm_debug_set_populate_hook(void (*hook)(uint64_t))
{
    g_file_populate_test_hook = hook;
}

void vmm_debug_set_dirty_hook(void (*hook)(uint64_t))
{
    g_file_dirty_test_hook = hook;
}
#endif

static bool vmm_vma_allows_access(const VMA *vma, bool write_access, bool execute_access)
{
    return vma && (!write_access || (vma->flags & PTE_WRITABLE)) && (!execute_access || !(vma->flags & PTE_NX));
}

// Populate one file-backed page without holding the VMA lock across VFS I/O.
// The caller has already validated the VMA and dropped fault_depth so this
// thread may wait and another task may fault on the same CPU in the meantime.
static bool vmm_map_file_fault(Process *curr, VMA *vma, uint64_t page_vaddr, uint64_t sl_flags, bool write_access,
                               bool execute_access)
{
    VNode *node = vma->backing_node;
    const uint64_t file_offset = vma->backing_offset + (page_vaddr - vma->start);
    const bool shared = vma->backing_shared;
    vfs_mapping_ref(node);
    spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);

    const uint64_t new_phys = vfs_mmap_page(node, file_offset);
    if (!new_phys) {
        vfs_mapping_close(node);
        return false;
    }

#ifdef DEBUG
    if (g_file_populate_test_hook) {
        void (*hook)(uint64_t) = g_file_populate_test_hook;
        g_file_populate_test_hook = nullptr;
        hook(page_vaddr);
    }
#endif

    const uint64_t install_flags = spinlock_acquire_irqsave(curr->vma_lock_ptr);
    VMA *current = vma_find(curr->vmalist->head, page_vaddr);
    const bool same_mapping = current && current->type == VMAType::File && current->backing_node == node &&
                              current->backing_shared == shared &&
                              current->backing_offset + (page_vaddr - current->start) == file_offset;
    bool installed = false;
    bool success = vmm_vma_allows_access(current, write_access, execute_access);
    if (success && same_mapping) {
        const uint64_t existing = vmm_virt_to_phys_in(curr->page_table, page_vaddr);
        if (existing == 0) {
            // Private mappings need a write fault for COW. Shared mappings
            // need one to mark the cache dirty before any user store.
            uint64_t current_flags = current->flags | PTE_PRESENT | PTE_USER;
            current_flags &= ~PTE_WRITABLE;
            installed = vmm_map_page_in(curr->page_table, page_vaddr, new_phys, current_flags).ok();
            // A sibling may have installed the same page between the PTE
            // check and the atomic map. Its installation already invalidated.
            success = installed || vmm_virt_to_phys_in(curr->page_table, page_vaddr) != 0;
        }
    }
    spinlock_release_irqrestore(curr->vma_lock_ptr, install_flags);

    // Protection or mapping changes that still permit the access retry with
    // current metadata instead of reporting a spurious SIGSEGV.
    if (installed)
        vmm_invalidate_tlb(page_vaddr);
    if (!installed)
        pmm_free_frame(reinterpret_cast<void *>(new_phys));
    vfs_mapping_close(node);
    return success;
}

bool vmm_handle_page_fault(uint64_t fault_addr, uint64_t error_code)
{
    // A fault taken while already handling one (bad IST reuse, allocation
    // failure recursion) must not re-enter: report it as unhandleable so the
    // exception path prints and halts instead of looping into a double fault.
    PerCpu *fault_cpu = cpu_get_local();
    if (!fault_cpu || fault_cpu->fault_depth > 0)
        return false;
    fault_cpu->fault_depth++;

    const bool present_fault = (error_code & 0x1) != 0;
    const bool write_fault = (error_code & 0x2) != 0;
    // U/S (bit 2): the faulting access originated from CPL3.
    const bool user_mode = (error_code & 0x4) != 0;

    // Kernel-stack guard region: the only deliberately non-present pages in
    // there are stack guards, and the faulting task is the one running on
    // the stack it just pushed below. A kernel-mode non-present fault inside
    // the region is fatal either way — report it as the overflow it almost
    // certainly is, with the task identity, instead of returning into the
    // generic kernel-fault print (which has no task context).
    if (!user_mode && !present_fault && vmm_is_kernel_stack_region(fault_addr)) {
        Process *overflowing = process_get_current();
        if (overflowing) {
            KLOG(LogModule::Mem, LogLevel::Fatal, "kernel stack overflow: pid %llu (%s), fault 0x%lx, stack base 0x%lx",
                 (unsigned long long)overflowing->pid, overflowing->name, fault_addr,
                 reinterpret_cast<uint64_t>(overflowing->stack_base));
        } else {
            KLOG(LogModule::Mem, LogLevel::Fatal, "kernel stack overflow: fault 0x%lx (no current task)", fault_addr);
        }
        panic("kernel stack overflow");
    }

    Process *curr = process_get_current();
    if (!curr || !curr->vmalist->head || !curr->page_table) {
        fault_cpu->fault_depth--;
        return false;
    }

    uint64_t sl_flags = spinlock_acquire_irqsave(curr->vma_lock_ptr);

    if (present_fault && !write_fault) {
        spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);
        fault_cpu->fault_depth--;
        return false;
    }
    if (fault_addr >= 0x0000800000000000ULL) {
        spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);
        fault_cpu->fault_depth--;
        return false;
    }

    VMA *vma = vma_find(curr->vmalist->head, fault_addr);
    if (!vma) {
        spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);
        fault_cpu->fault_depth--;
        return false;
    }

    uint64_t vma_flags = vma->flags;
    VMAType vma_type = vma->type;
    const bool file_backed = vma->type == VMAType::File;
    uint64_t page_vaddr = fault_addr & ~0xFFFULL;
    uint64_t map_flags = vma_flags | PTE_PRESENT;
    if (page_vaddr < 0x0000800000000000ULL)
        map_flags |= PTE_USER;

    if (write_fault && !(vma_flags & PTE_WRITABLE)) {
        spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);
        fault_cpu->fault_depth--;
        return false;
    }

    uint64_t phys = vmm_virt_to_phys_in(curr->page_table, page_vaddr);

    if (phys == 0 && file_backed) {
        fault_cpu->fault_depth--;
        return vmm_map_file_fault(curr, vma, page_vaddr, sl_flags, write_fault, (error_code & 0x10) != 0);
    }

    if (phys == 0) {
        void *new_frame = pmm_alloc_frame();
        if (!new_frame) {
            spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);
            fault_cpu->fault_depth--;
            return false;
        }

        kstring::zero_memory(reinterpret_cast<void *>(vmm_phys_to_virt(reinterpret_cast<uint64_t>(new_frame))), 4096);

        if (!vmm_map_page_in(curr->page_table, page_vaddr, reinterpret_cast<uint64_t>(new_frame), map_flags).ok()) {
            pmm_free_frame(new_frame);
            spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);
            fault_cpu->fault_depth--;
            return false;
        }
        // Flush AFTER releasing the vma lock: vmm_invalidate_tlb waits for
        // every core to ack the shootdown, and a sibling faulting on this
        // address spins on vma_lock with interrupts disabled - it could
        // never take the shootdown IPI, so flushing under the lock
        // deadlocks into the timeout panic.
        spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);
        vmm_invalidate_tlb(page_vaddr);
        fault_cpu->fault_depth--;
        return true;
    }

    if (vma_type == VMAType::Shared || (vma_type == VMAType::File && vma->backing_shared)) {
        VNode *node = file_backed ? vma->backing_node : nullptr;
        const uint64_t file_offset = file_backed ? vma->backing_offset + (page_vaddr - vma->start) : 0;
        if (file_backed)
            vfs_mapping_ref(node);
        spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);

        // Mark file data dirty before granting the first shared write. Other
        // shared objects (memfd, display, MMIO) have no VFS dirty state.
        const bool dirty = !file_backed || vfs_mmap_mark_dirty(node, file_offset, phys);
#ifdef DEBUG
        if (file_backed && g_file_dirty_test_hook) {
            void (*hook)(uint64_t) = g_file_dirty_test_hook;
            g_file_dirty_test_hook = nullptr;
            hook(page_vaddr);
        }
#endif
        const uint64_t upgrade_flags = spinlock_acquire_irqsave(curr->vma_lock_ptr);
        VMA *current = vma_find(curr->vmalist->head, page_vaddr);
        const bool same_mapping =
            current &&
            ((file_backed && current->type == VMAType::File && current->backing_node == node &&
              current->backing_shared && current->backing_offset + (page_vaddr - current->start) == file_offset) ||
             (!file_backed && current->type == vma_type));
        bool installed = false;
        bool success = vmm_vma_allows_access(current, true, false) && (!same_mapping || dirty);
        if (success && same_mapping && vmm_virt_to_phys_in(curr->page_table, page_vaddr) == phys) {
            const uint64_t current_flags = current->flags | PTE_PRESENT | PTE_USER;
            installed = vmm_replace_page_in(curr->page_table, page_vaddr, phys, current_flags).ok();
            success = installed;
        }
        spinlock_release_irqrestore(curr->vma_lock_ptr, upgrade_flags);

        if (file_backed)
            vfs_mapping_close(node);
        if (installed)
            vmm_invalidate_tlb(page_vaddr);
        fault_cpu->fault_depth--;
        return success;
    }

    uint16_t refcount = pmm_get_refcount(reinterpret_cast<void *>(phys));

    if (refcount > 1) {
        void *new_frame = pmm_alloc_frame();
        if (!new_frame) {
            spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);
            fault_cpu->fault_depth--;
            return false;
        }

        uint8_t *src_virt = reinterpret_cast<uint8_t *>(vmm_phys_to_virt(phys));
        uint8_t *dst_virt = reinterpret_cast<uint8_t *>(vmm_phys_to_virt(reinterpret_cast<uint64_t>(new_frame)));
        kstring::memcpy(dst_virt, src_virt, 4096);

        // COW: overwrite the read-only mapping with the private copy.
        if (!vmm_replace_page_in(curr->page_table, page_vaddr, reinterpret_cast<uint64_t>(new_frame), map_flags).ok()) {
            pmm_free_frame(new_frame);
            spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);
            fault_cpu->fault_depth--;
            return false;
        }
        pmm_refcount_dec(reinterpret_cast<void *>(phys));
    } else {
        // Permission upgrade on the same frame (e.g. write fault after COW
        // downgrade left us as the only owner).
        if (!vmm_replace_page_in(curr->page_table, page_vaddr, phys, map_flags).ok()) {
            spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);
            fault_cpu->fault_depth--;
            return false;
        }
    }

    // Same reasoning as the fresh-map path: the TLB flush must happen with
    // the vma lock released.
    spinlock_release_irqrestore(curr->vma_lock_ptr, sl_flags);
    vmm_invalidate_tlb(page_vaddr);
    fault_cpu->fault_depth--;
    return true;
}
