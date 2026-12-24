#include <gtest/gtest.h>

#include "arch/riscv/pagetable_walker.hh"

namespace gem5
{
namespace RiscvISA
{
namespace
{

struct TestWalker : Walker
{
    using Walker::L2TlbState;
};

TEST(L2TlbHit, RetainsMappingWhenLeafSlotIsReused)
{
    TlbEntryTrie trie;
    TlbEntry slot;
    slot.vaddr = 0xa89000;
    slot.pte = 0x447090d7;
    slot.paddr = slot.pte.ppn;
    slot.logBytes = PGSHFT;
    slot.trieHandle = trie.insert(slot.vaddr, TlbEntryTrie::MaxBits, &slot);
    const Addr pa = (slot.paddr << PGSHFT) | 0x98;
    const TestWalker::L2TlbState hit{nullptr, nullptr, nullptr, BaseMMU::Read,
                                     pa, &slot, nullptr, nullptr};

    // Reuse the L2 slot before the L1 refill, as in pr_spmv_pokec_339.
    trie.remove(slot.trieHandle);
    slot.vaddr = 0xb89000;
    slot.pte = 0x446c90d7;
    slot.paddr = slot.pte.ppn;

    ASSERT_TRUE(hit.entry);
    EXPECT_EQ(hit.entry->vaddr, 0xa89000);
    EXPECT_EQ(hit.entry->paddr, 0x111c24);
    EXPECT_EQ((Addr(hit.entry->pte.ppn) << PGSHFT) | (pa & PGMASK), hit.Paddr);
    EXPECT_EQ(hit.entry->trieHandle, nullptr);
    EXPECT_FALSE(hit.entryVsstage);
    EXPECT_FALSE(hit.entryGstage);
}

TEST(L2TlbHit, RetainsBothStagesIndependently)
{
    TlbEntry vs, g;
    vs.trieHandle = g.trieHandle = nullptr;
    vs.vaddr = 0x4000;
    g.gpaddr = 0x7000;
    const TestWalker::L2TlbState hit{nullptr, nullptr, nullptr, BaseMMU::Read,
                                     0x9000, nullptr, &vs, &g};
    vs.vaddr = 0;
    g.gpaddr = 0;

    EXPECT_FALSE(hit.entry);
    ASSERT_TRUE(hit.entryVsstage);
    ASSERT_TRUE(hit.entryGstage);
    EXPECT_EQ(hit.entryVsstage->vaddr, 0x4000);
    EXPECT_EQ(hit.entryGstage->gpaddr, 0x7000);
}

} // anonymous namespace
} // namespace RiscvISA
} // namespace gem5
