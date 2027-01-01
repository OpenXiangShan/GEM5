#include "mem/cache/prefetch/icp.hh"

#include <gtest/gtest.h>

namespace gem5::prefetch::icp
{
namespace
{

Instruction
load(Word pc, unsigned dest, unsigned base)
{
    Instruction inst;
    inst.pc = pc;
    inst.dest = dest;
    inst.src[0] = base;
    inst.operation = {Op::Load, 16};
    inst.load = {8, false};
    return inst;
}

Engine
train(bool friendly = true, unsigned paths = 7, bool hitReplay = false,
      unsigned cdpPolicy = 0)
{
    Config cfg{8, 2, 8, 8, paths};
    cfg.hitReplay = hitReplay;
    cfg.cdpPolicy = cdpPolicy;
    Engine e(cfg);
    for (unsigned i = 0; i < 4; ++i) {
        e.demand(1, 10, 0, !friendly, friendly);
        e.demand(1, 30, 0, true, false);
    }
    e.commit(load(10, 1, 2));
    return e;
}

void
complete(Engine &e)
{
    e.commit(load(30, 4, 1));
    for (unsigned i = 0; i < 126; ++i)
        e.commit({});
}

TEST(Icp, LoadBoundsAndExtension)
{
    std::array<uint8_t, 64> line{};
    line[63] = 0xff;
    Load signed32{4, true}, unsigned32{4, false};
    EXPECT_EQ(signed32.extract(line.data(), 60), 0xffffffffff000000ULL);
    EXPECT_EQ(unsigned32.extract(line.data(), 60), 0xff000000U);
    EXPECT_FALSE(signed32.extract(line.data(), 61));
    EXPECT_FALSE(signed32.extract(nullptr, 0));
}

TEST(Icp, Arithmetic)
{
    Operation op{Op::Sub};
    op.external = op.reverse = true;
    EXPECT_EQ(op.apply(3, 10), 7);
    op = {Op::Shr, 32};
    op.word = true;
    EXPECT_EQ(op.apply(0x1234567880000000, 0), 0xffffffff80000000ULL);
    op = {Op::Sh3Add};
    op.external = op.unsignedWord = true;
    EXPECT_EQ(op.apply(0xffffffff00000001, 42), 50);
}

TEST(Icp, InvalidateOnOverwrite)
{
    Engine e = train();
    Instruction overwriter;
    overwriter.dest = 1;
    e.commit(overwriter);
    complete(e);
    EXPECT_EQ(e.counters[Correlations], 0);
}

TEST(Icp, DistinguishDemandAndPrefetch)
{
    Engine e = train(false);
    complete(e);
    std::array<uint8_t, 64> line{};
    line[9] = 0x10;
    e.demand(1, 10, 8, false, false);
    EXPECT_TRUE(e.response(1, 10, line.data(), 0, true).empty());
    EXPECT_TRUE(e.response(2, 10, line.data(), 8, false).empty());
    auto out = e.response(1, 10, line.data(), 8, false);
    ASSERT_EQ(out.size(), 1);
    EXPECT_EQ(out[0].level, 3);
    EXPECT_EQ(out[0].address, 0x1000);
}

TEST(Icp, TheLastInstructionInTheWindowIsIncluded)
{
    for (unsigned gap : {126, 127}) {
        Engine e = train(false);
        for (unsigned i = 0; i < gap; ++i)
            e.commit({});
        e.commit(load(30, 4, 1));
        EXPECT_EQ(e.counters[Correlations], gap == 126 ? 1 : 0);
    }
}

TEST(Icp, SameOperandAndInPlaceUpdate)
{
    Engine e = train(false);
    Instruction twice;
    twice.pc = 20;
    twice.operation.op = Op::Add;
    twice.dest = 1;
    twice.src = {1, 1};
    twice.binary = true;
    e.commit(twice);
    complete(e);
    EXPECT_FALSE(e.needsValues(20));
    std::array<uint8_t, 64> line{};
    line[0] = 40;
    auto out = e.response(1, 10, line.data(), 0, false);
    ASSERT_EQ(out.size(), 1);
    EXPECT_EQ(out[0].address, 64);
    EXPECT_EQ(out[0].offset, 32);
}

TEST(Icp, UnknownOperationBreaksChain)
{
    Engine e = train(false);
    Instruction unsupported;
    unsupported.pc = 20;
    unsupported.dest = 1;
    unsupported.src[0] = 1;
    e.commit(unsupported);
    complete(e);
    EXPECT_EQ(e.counters[Correlations], 0);
}

TEST(Icp, TreeWithTwoLeavesAndSharedPrefix)
{
    Config cfg{12, 2};
    Engine e(cfg);
    for (unsigned i = 0; i < 4; ++i) {
        e.demand(1, 10, 0, false, true);
        e.demand(1, 30, 0, true, false);
        e.demand(1, 40, 0, true, false);
    }
    e.commit(load(10, 1, 2));
    Instruction add;
    add.pc = 20;
    add.src[0] = 1;
    add.dest = 3;
    add.operation = {Op::Add, 64};
    e.commit(add);
    e.commit(load(30, 4, 3));
    auto other = load(40, 5, 3);
    other.operation.imm = 128;
    e.commit(other);
    for (unsigned i = 0; i < 124; ++i)
        e.commit({});
    EXPECT_EQ(e.counters[Correlations], 3);
    std::array<uint8_t, 64> line{};
    auto out = e.response(1, 10, line.data(), 0, false);
    ASSERT_EQ(out.size(), 2);
    EXPECT_EQ(out[0].address + out[1].address, 256);
    EXPECT_EQ(out[0].latency, 2);
    EXPECT_EQ(out[1].latency, 2);
}

TEST(Icp, SamplesMustMeetMissThreshold)
{
    Config cfg{8, 5};
    Engine e(cfg);
    for (unsigned i = 0; i < 4; ++i) {
        e.demand(1, 10, 0, true, false);
        e.demand(1, 30, 0, true, false);
    }
    e.commit(load(10, 1, 2));
    EXPECT_FALSE(e.detecting());
    EXPECT_EQ(e.counters[Trees], 0);
    EXPECT_EQ(e.counters[Epochs], 1);
}

TEST(Icp, OffsetAgingDoesNotLoseFrequentPosition)
{
    Engine e = train();
    complete(e);
    std::array<uint8_t, 64> line{};
    line[17] = 0x20;
    for (unsigned i = 0; i < 2000; ++i)
        e.demand(1, 10, i % 10 ? 16 : 0, false, false);
    auto out = e.response(1, 10, line.data(), 0, true);
    ASSERT_FALSE(out.empty());
    EXPECT_EQ(out.back().address, 0x2000);
}

TEST(Icp, HistogramAndDeduplication)
{
    Engine e = train();
    complete(e);
    std::array<uint8_t, 64> line{};
    line[1] = line[9] = 0x10;
    line[17] = 0x20;
    for (unsigned i = 0; i < 10; ++i)
        e.demand(1, 10, i < 5 ? 0 : i < 9 ? 8 : 16, false, false);
    auto out = e.response(1, 10, line.data(), 0, true);
    ASSERT_EQ(out.size(), 1);
    EXPECT_EQ(out[0].level, 1);
    EXPECT_EQ(out[0].address, 0x1000);
    EXPECT_EQ(e.counters[Extracted], 2);
    EXPECT_EQ(e.counters[Duplicate], 1);
}

TEST(Icp, StableExternalSource)
{
    Engine e = train();
    Instruction add;
    add.operation.op = Op::Sh3Add;
    add.binary = true;
    add.pc = 20;
    add.src = {1, 3};
    add.dest = 1;
    add.values[1] = 0x4000;
    e.commit(add);
    complete(e);
    ASSERT_EQ(e.counters[Correlations], 2);
    ASSERT_TRUE(e.needsValues(20));
    std::array<uint8_t, 64> line{};
    line[0] = 7;
    e.commit(add);
    EXPECT_TRUE(e.response(1, 10, line.data(), 0, false).empty());
    e.commit(add);
    auto out = e.response(1, 10, line.data(), 0, false);
    ASSERT_EQ(out.size(), 1);
    EXPECT_EQ(out[0].pc, 30);
    EXPECT_EQ(out[0].latency, 2);
    EXPECT_EQ(out[0].address, 0x4040);
    EXPECT_EQ(out[0].offset, 8);
    add.values[1] = 0x8000;
    e.commit(add);
    EXPECT_TRUE(e.response(1, 10, line.data(), 0, false).empty());
}

TEST(Icp, TriggerMaskLeavesTrainingIntact)
{
    std::array<uint8_t, 64> line{};
    for (unsigned mask = 1; mask <= 7; ++mask) {
        Engine e = train(true, mask);
        complete(e);
        e.demand(1, 10, 0, false, false);
        ASSERT_EQ(e.counters[Correlations], 1);
        EXPECT_EQ(e.response(1, 10, line.data(), 0, true).size(),
                  unsigned(bool(mask & 1)));
        EXPECT_EQ(e.response(1, 10, line.data(), 0, false).size(),
                  unsigned(bool(mask & 4)));
    }
}

TEST(Icp, FeedbackSuppressesAndRecovers)
{
    FeedbackFilter filter;
    Prediction p{100, 0, 1, 3};
    for (unsigned i = 0; i < 32; ++i) {
        p.address += 64;
        EXPECT_TRUE(filter.admit(p, 20));
        EXPECT_FALSE(filter.admit(p, 20));
    }
    p.address += 64;
    EXPECT_FALSE(filter.admit(p, 20));
    EXPECT_FALSE(filter.observe(102, p.address));
    EXPECT_TRUE(filter.observe(100, p.address));
    EXPECT_FALSE(filter.observe(100, p.address));
    for (unsigned i = 0; i < 16; ++i) {
        p.address += 64;
        filter.admit(p, 20);
        ASSERT_TRUE(filter.observe(100, p.address));
    }
    p.address += 64;
    EXPECT_TRUE(filter.admit(p, 20));
}

TEST(Icp, ReplayOnlyExactWidthHits)
{
    std::array<uint8_t, 64> line{};
    for (bool enabled : {false, true}) {
        auto e = train(false, 4, enabled);
        complete(e);
        EXPECT_TRUE(e.response(1, 10, line.data(), 8, false, 4).empty());
        EXPECT_EQ(e.response(1, 10, line.data(), 8, false, 8).size(),
                  unsigned(enabled));
        EXPECT_EQ(e.counters[HitMatches], unsigned(enabled));
    }
}

TEST(Icp, DenseIndexToFloatingLeaf)
{
    for (bool dense : {false, true}) {
        Config cfg{8, 2, 8, 8, 7};
        cfg.floatLeaves = true;
        cfg.denseIndices = dense;
        Engine e(cfg);
        std::array<uint8_t, 64> line{};
        for (unsigned i = 0; i < 4; ++i) {
            e.demand(1, 10, 0, false, true);
            e.demand(1, 30, 8, true, false);
        }
        auto root = load(10, 1, 2);
        root.load = {4, true};
        e.commit(root);
        auto leaf = load(30, 0, 1);
        leaf.floatLeaf = true;
        e.commit(leaf);
        for (unsigned i = 0; i < 126; ++i)
            e.commit({});
        EXPECT_EQ(e.counters[FloatLeaves], 1);
        for (unsigned i = 0; i < 32; ++i) {
            e.demand(1, 10, 4 * (i % 16), false, false);
            line[4 * (i % 16) + 1] = i;
        }
        auto out = e.response(1, 10, line.data(), 0, true);
        EXPECT_EQ(out.size(), dense ? 8 : 0);
        EXPECT_EQ(e.counters[DenseOffsets], dense ? 8 : 0);
    }
}

TEST(Icp, DensityGateCanCloseAndReopen)
{
    DensityGate gate;
    for (unsigned count : {819, 820, 0, 8192}) {
        gate.admit(count);
        for (unsigned i = 0; i < 8192; ++i)
            gate.sample(10);
        EXPECT_EQ(gate.admit(0), count >= 820);
    }
}

TEST(Icp, DemandLevelMask)
{
    for (unsigned mask = 1; mask <= 3; ++mask) {
        Config cfg{8, 2, 8, 8, 4};
        cfg.demandLevels = mask;
        Engine e(cfg);
        std::array<uint8_t, 64> line{};
        for (unsigned level = 1; level <= 2; ++level) {
            Word root = 10 + level;
            for (unsigned i = 0; i < 4; ++i) {
                e.demand(level, root, 0, true, false);
                e.demand(level, 30, 8, true, false);
            }
            e.commit(load(root, 1, 2));
            complete(e);
            EXPECT_EQ(e.response(level, root, line.data(), 0, false).size(),
                      unsigned(bool(mask & level)));
        }
    }
}

TEST(Icp, PointerMaskOnlyAppliesToEightWordLines)
{
    Scan scan{0x82, false};
    for (unsigned words : {4U, 8U, 16U, 32U, 64U}) {
        for (unsigned i = 0; i < words; ++i) {
            EXPECT_TRUE(Scan{}.allows(i, words));
            EXPECT_EQ(scan.allows(i, words), words != 8 || i == 1 || i == 7);
        }
        EXPECT_FALSE(scan.allows(words, words));
    }
}

TEST(Icp, PointerScanFallsBackUntilTrained)
{
    for (unsigned policy = 0; policy < 4; ++policy) {
        auto e = train(true, 4, false, policy);
        EXPECT_TRUE(e.pointerScan(10, 8, false).extend);
        complete(e);
        EXPECT_EQ(e.pointerScan(10, 8, false).mask, policy & 2 ? 2 : 255);
        EXPECT_EQ(e.pointerScan(10, 8, false).extend, !(policy & 1));
        EXPECT_EQ(e.pointerScan(11, 8, false).mask, 255);
        EXPECT_EQ(e.pointerScan(10, 1, false).mask, 255);
        EXPECT_EQ(e.pointerScan(10, 8, true).mask, 255);
        for (unsigned i = 0; i < 16; ++i)
            e.demand(1, 10, i < 8 ? 8 : 56, false, false);
        EXPECT_EQ(e.pointerScan(10, 8, true).mask, policy & 2 ? 130 : 255);
    }
}

TEST(Icp, ContinuationMatchesLevelPcAndLineOnce)
{
    ContinuationTable table;
    table.track({12, 0x4000, 1, 2, 40, 1});
    EXPECT_FALSE(table.take(12, 0x4000, 1));
    EXPECT_FALSE(table.take(14, 0x4000, 2));
    EXPECT_FALSE(table.take(12, 0x4040, 2));
    auto p = table.take(12, 0x4000, 2);
    ASSERT_TRUE(p);
    EXPECT_EQ(p->offset, 40);
    EXPECT_EQ(p->hops, 1);
    EXPECT_FALSE(table.take(12, 0x4000, 2));
}

} // namespace
} // namespace gem5::prefetch::icp
