#include <drivers/storage/ahci.h>
#include <kernel/ktest.h>

KTEST(ahci_signature_skip_rules)
{
    KTEST_EXPECT(!ahci_signature_requires_immediate_skip(0x00000101u));
    KTEST_EXPECT(!ahci_signature_requires_immediate_skip(0x00000000u));
    KTEST_EXPECT(!ahci_signature_requires_immediate_skip(0xFFFFFFFFu));
    KTEST_EXPECT(ahci_signature_requires_immediate_skip(0xEB140101u));
    KTEST_EXPECT(ahci_signature_requires_immediate_skip(0xC33C0101u));
    KTEST_EXPECT(ahci_signature_requires_immediate_skip(0x96690101u));
}

#ifdef DEBUG
KTEST(ahci_engine_stop_ordering)
{
    constexpr uint32_t st = 1u << 0;
    constexpr uint32_t fre = 1u << 4;
    constexpr uint32_t fr = 1u << 14;
    constexpr uint32_t cr = 1u << 15;

    // While command processing is still running, FRE must remain enabled.
    uint32_t cmd = st | fre | cr | fr;
    KTEST_EXPECT(!ahci_test_stop_engine(&cmd));
    KTEST_EXPECT_EQ(cmd & st, 0u);
    KTEST_EXPECT_EQ(cmd & fre, fre);
    KTEST_EXPECT_EQ(cmd & (cr | fr), cr | fr);

    // Once CR is clear, FRE is disabled before waiting for FR to drain.
    cmd = st | fre | fr;
    KTEST_EXPECT(!ahci_test_stop_engine(&cmd));
    KTEST_EXPECT_EQ(cmd & (st | fre), 0u);
    KTEST_EXPECT_EQ(cmd & fr, fr);

    // An idle engine shuts both sides down completely.
    cmd = st | fre;
    KTEST_EXPECT(ahci_test_stop_engine(&cmd));
    KTEST_EXPECT_EQ(cmd & (st | fre), 0u);
}
#endif
