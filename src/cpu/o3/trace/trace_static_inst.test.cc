// Anchored unit tests for TraceRegMap and TraceStaticInst (Option B).
//
// Verifies:
//   - Collision-free mapping for ChampSim cvp2champsim (32..63 -> f0..f31,
//     64 -> x26, 65..67 -> v0..v2, 1/5/6/25 kept distinct without x0 drops).
//   - Collision-free mapping for CBP2025 AArch64 (0=X0 -> v0, 1..31 -> x1..x31,
//     32..63 -> f0..f31, 64=NZCV -> v1, 65=XZR -> nullopt).
//   - TraceStaticInst preserves all 4+ sources and 2+ destinations, deduplicates
//     duplicate destinations, increments _numTypedDestRegs accurately, clamps
//     memAccessBytes to [1, VLENB] (default 8B), sets OpClass/flags cleanly,
//     and supports arbitrary variable-length instruction sizes (1..15B).

#include <set>
#include <utility>

#include "arch/riscv/pcstate.hh"
#include "cpu/o3/trace/TraceRegMap.hh"
#include "cpu/o3/trace/TraceStaticInst.hh"
#include "gtest/gtest.h"

// StaticInst::printFlags() references StaticInstFlags::FlagsStrings, which
// normally lives in the pybind11-bound generated enum file. Provide a minimal
// standalone table so this unit test links without pulling in libpython.
namespace gem5
{
const char *StaticInstFlags::FlagsStrings[StaticInstFlags::Num_Flags] = {};
} // namespace gem5

namespace
{

using gem5::FloatRegClass;
using gem5::IntRegClass;
using gem5::RegId;
using gem5::VecRegClass;
using gem5::o3::TraceInstruction;
using gem5::o3::TraceStaticInst;
using gem5::o3::TraceStaticInstCache;
using gem5::o3::TraceRegMap::mapRawReg;
using gem5::o3::TraceRegMap::packMappedReg;
using gem5::o3::TraceRegMap::unpackMappedReg;

} // anonymous namespace

TEST(TraceRegMap, ChampSimBijectionZeroCollisionsForAllArchRegs)
{
    // 0 (none) and 26 (IP) are skipped.
    EXPECT_FALSE(mapRawReg(TraceInstruction::RegAbi::ChampSim, 0).has_value());
    EXPECT_FALSE(mapRawReg(TraceInstruction::RegAbi::ChampSim, 26).has_value());

    // 1..25, 27..31, 32..63 (FP), 64 (X26), 65..96 (X6/X25/X0/x86 ext) must
    // map to 95 completely distinct writable RegIds.
    std::set<std::pair<int, int>> seen;
    for (uint8_t r = 1; r <= 96; ++r) {
        if (r == 26) continue;
        auto mapped = mapRawReg(TraceInstruction::RegAbi::ChampSim, r);
        ASSERT_TRUE(mapped.has_value()) << "raw reg " << int(r) << " dropped";
        EXPECT_FALSE(mapped->is(IntRegClass) && mapped->index() == 0)
            << "raw reg " << int(r) << " mapped to x0";
        const auto pair = std::make_pair(
            static_cast<int>(mapped->classValue()),
            static_cast<int>(mapped->index()));
        EXPECT_TRUE(seen.insert(pair).second)
            << "collision on raw reg " << int(r);
        // Pack/unpack round-trip must be exact.
        EXPECT_EQ(unpackMappedReg(packMappedReg(*mapped)), *mapped);
    }
    EXPECT_EQ(seen.size(), 95u);

    // Check specific cvp2champsim semantic anchors.
    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::ChampSim, 6),
              RegId(IntRegClass, 6));    // SP stays distinct from x2
    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::ChampSim, 25),
              RegId(IntRegClass, 25));   // FLAGS preserved
    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::ChampSim, 32),
              RegId(FloatRegClass, 0));  // V0 -> f0
    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::ChampSim, 63),
              RegId(FloatRegClass, 31)); // V31 -> f31
    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::ChampSim, 64),
              RegId(IntRegClass, 26));   // displaced X26 -> x26
    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::ChampSim, 65),
              RegId(VecRegClass, 0));    // displaced X6 -> v0
    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::ChampSim, 66),
              RegId(VecRegClass, 1));    // displaced X25 -> v1
    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::ChampSim, 67),
              RegId(VecRegClass, 2));    // displaced X0 -> v2
}

TEST(TraceRegMap, CBP2025BijectionPreservesX0AndFlagsAndSkipsXZR)
{
    EXPECT_FALSE(mapRawReg(TraceInstruction::RegAbi::CBP2025, 65).has_value());

    std::set<std::pair<int, int>> seen;
    for (uint8_t r = 0; r <= 64; ++r) {
        auto mapped = mapRawReg(TraceInstruction::RegAbi::CBP2025, r);
        ASSERT_TRUE(mapped.has_value()) << "CBP raw reg " << int(r) << " dropped";
        EXPECT_FALSE(mapped->is(IntRegClass) && mapped->index() == 0);
        const auto pair = std::make_pair(
            static_cast<int>(mapped->classValue()),
            static_cast<int>(mapped->index()));
        EXPECT_TRUE(seen.insert(pair).second)
            << "collision on CBP raw reg " << int(r);
    }
    EXPECT_EQ(seen.size(), 65u);

    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::CBP2025, 0),
              RegId(VecRegClass, 0));    // AArch64 X0 preserved!
    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::CBP2025, 26),
              RegId(IntRegClass, 26));   // AArch64 X26 preserved!
    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::CBP2025, 31),
              RegId(IntRegClass, 31));   // SP distinct from X2!
    EXPECT_EQ(*mapRawReg(TraceInstruction::RegAbi::CBP2025, 64),
              RegId(VecRegClass, 1));    // NZCV flags preserved!
}

TEST(TraceStaticInst, PreservesMultiSrcMultiDstAndTypedCounts)
{
    TraceInstruction ti(0x80001000, TraceInstruction::InstType::ALU, 1);
    ti.setRegAbi(TraceInstruction::RegAbi::ChampSim);
    ti.setInstSizeBytes(7); // Variable-length x86 instruction
    ti.addRawSrcReg(6);     // Int x6
    ti.addRawSrcReg(32);    // Float f0
    ti.addRawSrcReg(64);    // Int x26
    ti.addRawSrcReg(67);    // Vec v2 (X0)
    ti.addRawDstReg(67);    // Vec v2
    ti.addRawDstReg(25);    // Int x25 (FLAGS)
    ti.addRawDstReg(67);    // duplicate dest -> deduplicated

    TraceStaticInstCache cache;
    auto si = cache.getOrCreate(ti);
    ASSERT_TRUE(si);
    EXPECT_EQ(si->numSrcRegs(), 4u);
    EXPECT_EQ(si->numDestRegs(), 2u);
    EXPECT_EQ(si->numDestRegs(IntRegClass), 1u);
    EXPECT_EQ(si->numDestRegs(VecRegClass), 1u);
    EXPECT_EQ(si->numDestRegs(FloatRegClass), 0u);
    EXPECT_EQ(si->srcRegIdx(0), RegId(IntRegClass, 6));
    EXPECT_EQ(si->srcRegIdx(1), RegId(FloatRegClass, 0));
    EXPECT_EQ(si->srcRegIdx(2), RegId(IntRegClass, 26));
    EXPECT_EQ(si->srcRegIdx(3), RegId(VecRegClass, 2));
    EXPECT_EQ(si->destRegIdx(0), RegId(VecRegClass, 2));
    EXPECT_EQ(si->destRegIdx(1), RegId(IntRegClass, 25));
    EXPECT_TRUE(si->isInteger());
    EXPECT_FALSE(si->isControl());
    EXPECT_FALSE(si->supportsLldp());

    // Cache hit returns the exact same StaticInst object.
    auto si2 = cache.getOrCreate(ti);
    EXPECT_EQ(si.get(), si2.get());
}

TEST(TraceStaticInst, PreservesMemSizeAndClampsToVlenb)
{
    // CBP2025 1-byte load
    TraceInstruction ld1(0x80002000, TraceInstruction::InstType::LOAD, 2);
    ld1.setRegAbi(TraceInstruction::RegAbi::CBP2025);
    ld1.addLoadAddress(0x80010003, 1);
    ld1.addRawSrcReg(1);
    ld1.addRawDstReg(0); // AArch64 X0 -> v0
    auto key1 = TraceStaticInst::buildKey(ld1);
    EXPECT_EQ(key1.memAccessBytes, 1u);
    TraceStaticInst inst1(key1);
    EXPECT_TRUE(inst1.isLoad());
    EXPECT_EQ(inst1.getMemAccessBytes(), 1u);
    EXPECT_EQ(inst1.operWid(), 8);

    // CBP2025 16-byte SIMD store
    TraceInstruction st16(0x80002004, TraceInstruction::InstType::STORE, 3);
    st16.setRegAbi(TraceInstruction::RegAbi::CBP2025);
    st16.addStoreAddress(0x80010005, 16);
    st16.addRawSrcReg(32); // V0 -> Float f0
    auto key16 = TraceStaticInst::buildKey(st16);
    EXPECT_EQ(key16.memAccessBytes, 16u);
    TraceStaticInst inst16(key16);
    EXPECT_TRUE(inst16.isStore());
    EXPECT_FALSE(inst16.isSplitStoreAddr());
    EXPECT_EQ(inst16.opClass(), gem5::FloatMemWriteOp);
    EXPECT_EQ(inst16.getMemAccessBytes(), 16u);

    // Oversized 64-byte SIMD load clamps safely to VLENB (16B)
    TraceInstruction ld64(0x80002008, TraceInstruction::InstType::LOAD, 4);
    ld64.setRegAbi(TraceInstruction::RegAbi::CBP2025);
    ld64.addLoadAddress(0x80010000, 64);
    EXPECT_EQ(TraceStaticInst::buildKey(ld64).memAccessBytes,
              TraceStaticInst::MAX_MEM_ACCESS_BYTES);

    // ChampSim load with absent memSize defaults to 8B (64-bit word)
    TraceInstruction ld_cs(0x8000200c, TraceInstruction::InstType::LOAD, 5);
    ld_cs.setRegAbi(TraceInstruction::RegAbi::ChampSim);
    ld_cs.addLoadAddress(0x80010002);
    EXPECT_EQ(TraceStaticInst::buildKey(ld_cs).memAccessBytes,
              TraceStaticInst::DEFAULT_MEM_ACCESS_BYTES);
}

TEST(TracePCState, NativeDecodeReplacesMetadataLength)
{
    for (const bool compressed : {true, false}) {
        gem5::RiscvISA::PCState pc(0x101);
        pc.compressed(false);
        pc.customInstBytes(7);
        pc.npc(0x108);
        EXPECT_EQ(pc.getFallThruPC(), 0x108u);

        // The decoder updates the instruction width and NPC for both
        // wrong-path NOPs and instructions supplied with raw bits.
        pc.pc(pc.npc());
        const unsigned size = compressed ? 2 : 4;
        pc.npc(pc.pc() + size);
        pc.compressed(compressed);
        EXPECT_EQ(pc.customInstBytes(), 0u);
        EXPECT_EQ(pc.sizeBytes(), size);
        EXPECT_EQ(pc.getFallThruPC(), pc.npc());
        EXPECT_FALSE(pc.branching());
    }
}

TEST(TraceStaticInst, MemoryFlagsMatchIntegerAndFloatingOpClasses)
{
    for (const bool load : {true, false}) {
        for (const bool fp : {true, false}) {
            const auto type = load ? TraceInstruction::InstType::LOAD
                                   : TraceInstruction::InstType::STORE;
            TraceInstruction inst(0x100, type);
            inst.setRegAbi(TraceInstruction::RegAbi::ChampSim);
            inst.addRawSrcReg(3);
            if (load)
                inst.addRawDstReg(fp ? 32 : 4);
            else
                inst.addRawSrcReg(fp ? 32 : 4);

            TraceStaticInstCache cache;
            const auto si = cache.getOrCreate(inst);
            ASSERT_TRUE(si);
            EXPECT_EQ(si->isLoad(), load);
            EXPECT_EQ(si->isStore(), !load);
            EXPECT_EQ(si->isFloating(), fp);
            EXPECT_EQ(si->isInteger(), !fp);
            EXPECT_FALSE(si->isVector());
            EXPECT_EQ(si->opClass(), load
                ? (fp ? gem5::FloatMemReadOp : gem5::MemReadOp)
                : (fp ? gem5::FloatMemWriteOp : gem5::MemWriteOp));
        }
    }
}
