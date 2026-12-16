#include <drivers/bus/usb/xhci/xhci.h>
#include <kernel/ktest.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vmm.h>

KTEST(xhci_raw_dma_allocation_roundtrip)
{
    constexpr size_t kPages = 2;
    DMAAllocation dma = vmm_alloc_dma(kPages);
    KTEST_EXPECT(dma.virt != 0);
    KTEST_EXPECT(dma.phys != 0);
    KTEST_EXPECT_EQ(dma.size, kPages * 4096);
    if (dma.virt == 0 || dma.phys == 0)
        return;

    // Slot cleanup stores virtual and physical addresses separately. Rebuilding
    // the allocation must preserve both directions and the byte-unit size, or
    // vmm_free_dma unmaps the wrong range and frees a virtual address as RAM.
    const DMAAllocation raw = xhci_dma_from_raw(reinterpret_cast<const void *>(dma.virt), dma.phys, kPages);
    KTEST_EXPECT_EQ(raw.virt, dma.virt);
    KTEST_EXPECT_EQ(raw.phys, dma.phys);
    KTEST_EXPECT_EQ(raw.size, dma.size);

    const uint64_t virt = raw.virt;
    const uint64_t phys = raw.phys;
    vmm_free_dma(raw);

    uint64_t *kernel_pml4 = vmm_get_kernel_pml4();
    for (size_t i = 0; i < kPages; i++) {
        KTEST_EXPECT_EQ(vmm_virt_to_phys_in(kernel_pml4, virt + i * 4096), 0);
        KTEST_EXPECT_EQ(pmm_get_refcount(reinterpret_cast<const void *>(phys + i * 4096)), 0);
    }
}
