#include <drivers/bus/pci/pci.h>
#include <drivers/net/e1000/e1000.h>
#include <kernel/arch/x86_64/io.h>
#include <kernel/debug.h>
#include <kernel/mm/vmm.h>
#include <libk/kstring.h>

static E1000Device g_e1000;

// This driver implements the legacy 8254x programming model only. Later
// silicon (I217/I218/I219/I225/I226) needs PHY firmware handling this code
// does not provide, so claiming those leaves a dead NIC that looks alive.
[[nodiscard]] static bool e1000_device_supported(uint16_t device_id)
{
    switch (device_id) {
        case E1000_DEV_ID_82540EM:
        case E1000_DEV_ID_82545EM:
        case E1000_DEV_ID_82546EB:
        case E1000_DEV_ID_82541GI:
        case E1000_DEV_ID_82543GC:
        case E1000_DEV_ID_82544EI:
        case E1000_DEV_ID_82574L:
        case E1000_DEV_ID_82583V:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] static inline uint32_t e1000_read_reg(uint32_t reg)
{
    return *reinterpret_cast<volatile uint32_t *>(g_e1000.mmio_base + reg);
}

static inline void e1000_write_reg(uint32_t reg, uint32_t value)
{
    *reinterpret_cast<volatile uint32_t *>(g_e1000.mmio_base + reg) = value;
    asm volatile("mfence" ::: "memory");
}

[[nodiscard]] static uint16_t e1000_eeprom_read(uint8_t addr)
{
    e1000_write_reg(E1000_REG_EERD, (static_cast<uint32_t>(addr) << E1000_EERD_ADDR_SHIFT) | E1000_EERD_START);
    for (int i = 0; i < 10000; i++) {
        const uint32_t val = e1000_read_reg(E1000_REG_EERD);
        if (val & E1000_EERD_DONE)
            return static_cast<uint16_t>(val >> E1000_EERD_DATA_SHIFT);
        for (volatile int j = 0; j < 100; j++)
            ;
    }
    KLOG(LogModule::Net, LogLevel::Warn, "e1000: EEPROM read timeout at %d", addr);
    return 0;
}

static void e1000_read_mac()
{
    const uint32_t ral = e1000_read_reg(E1000_REG_RAL0);
    const uint32_t rah = e1000_read_reg(E1000_REG_RAH0);

    if (ral != 0 || (rah & 0xFFFF) != 0) {
        g_e1000.mac[0] = ral & 0xFF;
        g_e1000.mac[1] = (ral >> 8) & 0xFF;
        g_e1000.mac[2] = (ral >> 16) & 0xFF;
        g_e1000.mac[3] = (ral >> 24) & 0xFF;
        g_e1000.mac[4] = rah & 0xFF;
        g_e1000.mac[5] = (rah >> 8) & 0xFF;
        KLOG(LogModule::Net, LogLevel::Trace, "e1000: MAC from RAL/rah: %02x:%02x:%02x:%02x:%02x:%02x", g_e1000.mac[0],
             g_e1000.mac[1], g_e1000.mac[2], g_e1000.mac[3], g_e1000.mac[4], g_e1000.mac[5]);
        return;
    }

    const uint16_t w0 = e1000_eeprom_read(0), w1 = e1000_eeprom_read(1), w2 = e1000_eeprom_read(2);
    g_e1000.mac[0] = w0 & 0xFF;
    g_e1000.mac[1] = (w0 >> 8) & 0xFF;
    g_e1000.mac[2] = w1 & 0xFF;
    g_e1000.mac[3] = (w1 >> 8) & 0xFF;
    g_e1000.mac[4] = w2 & 0xFF;
    g_e1000.mac[5] = (w2 >> 8) & 0xFF;

    KLOG(LogModule::Net, LogLevel::Trace, "e1000: MAC from eeprom: %02x:%02x:%02x:%02x:%02x:%02x", g_e1000.mac[0],
         g_e1000.mac[1], g_e1000.mac[2], g_e1000.mac[3], g_e1000.mac[4], g_e1000.mac[5]);
    e1000_write_reg(E1000_REG_RAL0,
                    static_cast<uint32_t>(g_e1000.mac[0]) | (static_cast<uint32_t>(g_e1000.mac[1]) << 8) |
                        (static_cast<uint32_t>(g_e1000.mac[2]) << 16) | (static_cast<uint32_t>(g_e1000.mac[3]) << 24));
    e1000_write_reg(E1000_REG_RAH0,
                    static_cast<uint32_t>(g_e1000.mac[4]) | (static_cast<uint32_t>(g_e1000.mac[5]) << 8) | (1u << 31));
}

[[nodiscard]] static bool e1000_init_rx()
{
    // Descriptors and buffers live in the DMA window: the NIC gets the
    // physical address, the driver dereferences the kernel VA.
    const DMAAllocation rx_ring = vmm_alloc_dma(1);
    if (!rx_ring.phys) {
        KLOG(LogModule::Net, LogLevel::Error, "e1000: failed to allocate RX ring");
        return false;
    }

    g_e1000.rx_descs = reinterpret_cast<e1000_rx_desc *>(rx_ring.virt);
    g_e1000.rx_descs_phys = rx_ring.phys;
    kstring::zero_memory(g_e1000.rx_descs, E1000_NUM_RX_DESC * sizeof(e1000_rx_desc));

    for (int i = 0; i < E1000_NUM_RX_DESC; i++) {
        const DMAAllocation buf = vmm_alloc_dma(1);
        if (!buf.phys) {
            KLOG(LogModule::Net, LogLevel::Error, "e1000: failed to allocate RX buffer %d", i);
            return false;
        }
        g_e1000.rx_buffers[i] = reinterpret_cast<uint8_t *>(buf.virt);
        g_e1000.rx_buffers_phys[i] = buf.phys;
        g_e1000.rx_descs[i].addr = g_e1000.rx_buffers_phys[i];
    }

    e1000_write_reg(E1000_REG_RDBAL, static_cast<uint32_t>(g_e1000.rx_descs_phys & 0xFFFFFFFF));
    e1000_write_reg(E1000_REG_RDBAH, static_cast<uint32_t>(g_e1000.rx_descs_phys >> 32));
    e1000_write_reg(E1000_REG_RDLEN, E1000_NUM_RX_DESC * sizeof(e1000_rx_desc));
    e1000_write_reg(E1000_REG_RDH, 0);
    e1000_write_reg(E1000_REG_RDT, E1000_NUM_RX_DESC - 1);
    g_e1000.rx_cur = 0;
    e1000_write_reg(E1000_REG_RCTL,
                    E1000_RCTL_EN | E1000_RCTL_BAM | E1000_RCTL_BSIZE_2048 | E1000_RCTL_SECRC | E1000_RCTL_LBM_NONE);
    KLOG(LogModule::Net, LogLevel::Trace, "e1000: RX initialized with %d descriptors", E1000_NUM_RX_DESC);
    return true;
}

[[nodiscard]] static bool e1000_init_tx()
{
    const DMAAllocation tx_ring = vmm_alloc_dma(1);
    if (!tx_ring.phys) {
        KLOG(LogModule::Net, LogLevel::Error, "e1000: failed to allocate TX ring");
        return false;
    }

    g_e1000.tx_descs = reinterpret_cast<e1000_tx_desc *>(tx_ring.virt);
    g_e1000.tx_descs_phys = tx_ring.phys;
    kstring::zero_memory(g_e1000.tx_descs, E1000_NUM_TX_DESC * sizeof(e1000_tx_desc));
    // Each descriptor owns its frame buffer for the driver's whole life.
    // Nothing is mapped or unmapped per packet: unmapping a DMA page is a
    // TLB shootdown, which must never run under a spinlock with interrupts
    // off, and every send holds the network's TX lock there.
    for (int i = 0; i < E1000_NUM_TX_DESC; i++) {
        const DMAAllocation buf = vmm_alloc_dma(1);
        if (!buf.phys) {
            KLOG(LogModule::Net, LogLevel::Error, "e1000: failed to allocate TX buffer %d", i);
            return false;
        }
        g_e1000.tx_buffers[i] = reinterpret_cast<uint8_t *>(buf.virt);
        g_e1000.tx_buffers_phys[i] = buf.phys;
        g_e1000.tx_descs[i].status = E1000_TXD_STAT_DD;
    }

    e1000_write_reg(E1000_REG_TDBAL, static_cast<uint32_t>(g_e1000.tx_descs_phys & 0xFFFFFFFF));
    e1000_write_reg(E1000_REG_TDBAH, static_cast<uint32_t>(g_e1000.tx_descs_phys >> 32));
    e1000_write_reg(E1000_REG_TDLEN, E1000_NUM_TX_DESC * sizeof(e1000_tx_desc));
    e1000_write_reg(E1000_REG_TDH, 0);
    e1000_write_reg(E1000_REG_TDT, 0);
    g_e1000.tx_cur = 0;
    e1000_write_reg(E1000_REG_TIPG, (10 << 0) | (10 << 10) | (10 << 20));
    e1000_write_reg(E1000_REG_TCTL,
                    E1000_TCTL_EN | E1000_TCTL_PSP | (15 << E1000_TCTL_CT_SHIFT) | (64 << E1000_TCTL_COLD_SHIFT));
    KLOG(LogModule::Net, LogLevel::Trace, "e1000: TX initialized with %d descriptors", E1000_NUM_TX_DESC);
    return true;
}

bool e1000_init()
{
    if (g_e1000.initialized)
        return true;
    KLOG(LogModule::Net, LogLevel::Trace, "e1000: scanning for Intel NIC");
    PciDevice nic;
    bool found = false;
    for (uint16_t b = 0; b < 256 && !found; b++) {
        for (uint8_t d = 0; d < 32 && !found; d++) {
            if (pci_config_read16(b, d, 0, PCI_VENDOR_ID) == 0xFFFF)
                continue;
            const uint8_t max_f = (pci_config_read8(b, d, 0, PCI_HEADER_TYPE) & 0x80) ? 8 : 1;
            for (uint8_t f = 0; f < max_f && !found; f++) {
                if (pci_config_read16(b, d, f, PCI_VENDOR_ID) != E1000_VENDOR_ID)
                    continue;
                if (pci_config_read8(b, d, f, PCI_CLASS) == 0x02 && pci_config_read8(b, d, f, PCI_SUBCLASS) == 0x00) {
                    const uint16_t device_id = pci_config_read16(b, d, f, PCI_DEVICE_ID);
                    if (!e1000_device_supported(device_id)) {
                        KLOG(LogModule::Net, LogLevel::Warn,
                             "e1000: Intel NIC %04x:%04x at %d:%d.%d is not supported by this legacy driver",
                             E1000_VENDOR_ID, device_id, b, d, f);
                        continue;
                    }
                    nic = {static_cast<uint8_t>(b),
                           d,
                           f,
                           E1000_VENDOR_ID,
                           device_id,
                           0x02,
                           0x00,
                           pci_config_read8(b, d, f, PCI_PROG_IF),
                           pci_config_read8(b, d, f, PCI_HEADER_TYPE),
                           pci_config_read8(b, d, f, PCI_INTERRUPT_LINE)};
                    found = true;
                    KLOG(LogModule::Net, LogLevel::Info, "e1000: found Intel NIC %04x:%04x at %d:%d.%d", nic.vendor_id,
                         nic.device_id, b, d, f);
                }
            }
        }
    }
    if (!found) {
        KLOG(LogModule::Net, LogLevel::Warn, "e1000: no Intel NIC found");
        return false;
    }
    pci_enable_bus_mastering(&nic);
    pci_enable_memory_space(&nic);
    uint64_t bar_sz;
    uint64_t bar0 = pci_get_bar(&nic, 0, &bar_sz);
    if (!pci_bar_is_mmio(&nic, 0)) {
        KLOG(LogModule::Net, LogLevel::Error, "e1000: BAR0 is not MMIO");
        return false;
    }
    g_e1000.mmio_base = vmm_map_mmio(bar0, bar_sz);
    if (!g_e1000.mmio_base) {
        KLOG(LogModule::Net, LogLevel::Error, "e1000: failed to map MMIO");
        return false;
    }
    KLOG(LogModule::Net, LogLevel::Trace, "e1000: MMIO base 0x%lx (phys 0x%lx), size %lu", g_e1000.mmio_base, bar0,
         bar_sz);
    e1000_write_reg(E1000_REG_CTRL, e1000_read_reg(E1000_REG_CTRL) | E1000_CTRL_RST);
    for (int i = 0; i < 100; i++) {
        for (volatile int j = 0; j < 10000; j++)
            ;
        if (!(e1000_read_reg(E1000_REG_CTRL) & E1000_CTRL_RST))
            break;
    }
    e1000_write_reg(E1000_REG_IMC, 0xFFFFFFFF);
    static_cast<void>(e1000_read_reg(E1000_REG_ICR));
    for (int i = 0; i < 128; i++)
        e1000_write_reg(E1000_REG_MTA + (i * 4), 0);
    e1000_read_mac();
    if (!e1000_init_rx() || !e1000_init_tx())
        return false;
    e1000_write_reg(E1000_REG_CTRL, e1000_read_reg(E1000_REG_CTRL) | E1000_CTRL_SLU | E1000_CTRL_ASDE);
    for (int i = 0; i < 100; i++) {
        for (volatile int j = 0; j < 50000; j++)
            ;
        if (e1000_read_reg(E1000_REG_STATUS) & E1000_STATUS_LU) {
            g_e1000.link_up = true;
            KLOG(LogModule::Net, LogLevel::Info, "e1000: link up");
            break;
        }
    }
    if (!g_e1000.link_up)
        KLOG(LogModule::Net, LogLevel::Warn, "e1000: link down");
    g_e1000.initialized = true;
    KLOG(LogModule::Net, LogLevel::Info, "e1000: initialized");
    return true;
}

bool e1000_send(const void *data, uint16_t length)
{
    // `length` includes the 14-byte Ethernet header: a full-MSS TCP segment
    // is a 1514-byte frame, so the old 1500 cap silently dropped every
    // full-size frame and broke bulk TCP.
    if (!g_e1000.initialized || !data || length == 0 || length > 1514)
        return false;
    const uint32_t slot = g_e1000.tx_cur;
    e1000_tx_desc *desc = &g_e1000.tx_descs[slot];
    int timeout = 10000;
    while (!(desc->status & E1000_TXD_STAT_DD) && timeout-- > 0)
        for (volatile int i = 0; i < 100; i++)
            ;
    if (timeout <= 0) {
        KLOG(LogModule::Net, LogLevel::Warn, "e1000: TX timeout");
        return false;
    }
    kstring::memcpy(g_e1000.tx_buffers[slot], data, length);
    desc->addr = g_e1000.tx_buffers_phys[slot];
    desc->length = length;
    desc->cmd = E1000_TXD_CMD_EOP | E1000_TXD_CMD_IFCS | E1000_TXD_CMD_RS;
    desc->status = 0;
    g_e1000.tx_cur = (slot + 1) % E1000_NUM_TX_DESC;
    e1000_write_reg(E1000_REG_TDT, g_e1000.tx_cur);
    timeout = 10000;
    while (!(desc->status & E1000_TXD_STAT_DD) && timeout-- > 0)
        for (volatile int i = 0; i < 100; i++)
            ;
    if (!(desc->status & E1000_TXD_STAT_DD)) {
        // The NIC may still be DMA-ing from this descriptor's buffer: the
        // buffer stays where it is either way. Retire the descriptor locally
        // so the ring slot is not wedged forever.
        desc->status = E1000_TXD_STAT_DD;
        KLOG(LogModule::Net, LogLevel::Warn, "e1000: TX completion timeout");
        return false;
    }
    return true;
}

int e1000_receive(void *buffer, uint16_t max_length)
{
    if (!g_e1000.initialized || !buffer)
        return 0;
    e1000_rx_desc *desc = &g_e1000.rx_descs[g_e1000.rx_cur];
    if (!(desc->status & E1000_RXD_STAT_DD))
        return 0;
    if (desc->errors) {
        KLOG(LogModule::Net, LogLevel::Warn, "e1000: RX error 0x%02x", desc->errors);
        desc->status = 0;
        g_e1000.rx_cur = (g_e1000.rx_cur + 1) % E1000_NUM_RX_DESC;
        e1000_write_reg(E1000_REG_RDT, (g_e1000.rx_cur + E1000_NUM_RX_DESC - 1) % E1000_NUM_RX_DESC);
        return 0;
    }
    uint16_t len = (desc->length < max_length) ? desc->length : max_length;
    kstring::memcpy(buffer, g_e1000.rx_buffers[g_e1000.rx_cur], len);
    desc->status = 0;
    const uint32_t old_cur = g_e1000.rx_cur;
    g_e1000.rx_cur = (g_e1000.rx_cur + 1) % E1000_NUM_RX_DESC;
    e1000_write_reg(E1000_REG_RDT, old_cur);
    return len;
}

void e1000_get_mac(uint8_t *out_mac)
{
    if (out_mac)
        for (int i = 0; i < 6; i++)
            out_mac[i] = g_e1000.mac[i];
}

bool e1000_link_up()
{
    if (!g_e1000.initialized)
        return false;
    g_e1000.link_up = (e1000_read_reg(E1000_REG_STATUS) & E1000_STATUS_LU) != 0;
    return g_e1000.link_up;
}

void e1000_poll()
{
    if (g_e1000.initialized)
        static_cast<void>(e1000_read_reg(E1000_REG_ICR));
}
E1000Device *e1000_get_device()
{
    return &g_e1000;
}
