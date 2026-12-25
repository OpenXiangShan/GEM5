#include <gtest/gtest.h>

#include <array>
#include <vector>

#include "mem/lldp.hh"

using namespace gem5::lldp;

TEST(LldpScan, ExtraWholeFieldsOnlyOnTheFirstRefillHint)
{
    Hint hint;
    hint.valueReplayable = true;
    hint.size = 4;
    hint.offset = 16;
    EXPECT_EQ(hint.forwardFields(64, 4), 0u);
    hint.scanRefill = true;
    EXPECT_EQ(hint.forwardFields(64, 4), 4u);
    EXPECT_EQ(hint.forwardFields(64, 0), 0u);
    EXPECT_EQ(hint.forwardFields(64, 16), 11u);
    for (unsigned size : {1u, 2u, 4u, 8u}) {
        hint.size = size;
        for (unsigned offset = 0; offset < 64; ++offset) {
            hint.offset = offset;
            unsigned expected = 0;
            for (unsigned step = 1; step <= 4; ++step)
                expected += offset + (step + 1) * size <= 64;
            EXPECT_EQ(hint.forwardFields(64, 4), expected);
        }
    }
    hint.offset = 0;
    hint.cooperativeReplay = true;
    EXPECT_EQ(hint.forwardFields(64, 4), 0u);
    hint.cooperativeReplay = false;
    hint.floating = true;
    EXPECT_EQ(hint.forwardFields(64, 4), 0u);
}

TEST(LldpScan, MixedValuesConsecutivePointersDuplicatesAndLineTail)
{
    constexpr unsigned block_size = 64;
    Hint hint;
    hint.valueReplayable = true;
    hint.scanRefill = true;
    hint.size = 8;
    hint.offset = 24;
    ASSERT_EQ(hint.forwardFields(block_size, 4), 4u);

    std::array<uint8_t, block_size> data{};
    auto put = [&](unsigned offset, uint64_t value) {
        for (unsigned byte = 0; byte < hint.size; ++byte)
            data[offset + byte] = (value >> (8 * byte)) & 0xff;
    };
    put(hint.offset, 0x4000);                    // primary target
    put(hint.offset + hint.size, 0x7);           // mixed numeric field
    put(hint.offset + 2 * hint.size, 0x5000);    // pointer field
    put(hint.offset + 3 * hint.size, 0x6000);    // adjacent pointer field
    put(hint.offset + 4 * hint.size, 0x6008);    // duplicate target line

    Chain chain = Chain::start(0x1000);
    ReplayDescriptor replay(chain);
    ScaledBase base;
    std::vector<uint64_t> seen{0x4000 / block_size};
    std::vector<uint64_t> forwarded;
    unsigned duplicates = 0;
    for (unsigned field = 0; field < 4; ++field) {
        const auto *bytes = data.data() + hint.offset + hint.size +
            field * hint.size;
        uint64_t address = loadValue(bytes, hint.size, hint.signExtend);
        EXPECT_TRUE(base.replay(replay, 1, address));
        const uint64_t line = address / block_size;
        if (markDistinctLine(seen, line))
            forwarded.push_back(line);
        else
            ++duplicates;
    }

    EXPECT_EQ(hint.offset + hint.size + 4 * hint.size, block_size);
    ASSERT_EQ(3u, forwarded.size());
    EXPECT_EQ(0u, forwarded[0]);
    EXPECT_EQ(0x5000u / block_size, forwarded[1]);
    EXPECT_EQ(0x6000u / block_size, forwarded[2]);
    EXPECT_EQ(1u, duplicates);
    EXPECT_EQ(4u, seen.size());
}

TEST(LldpLoad, CompressedIntegerWidthsAndSignedness)
{
    for (const auto *name : {"lhu", "c_lhu"}) {
        EXPECT_EQ(decodeLoad(name).size, 2) << name;
        EXPECT_FALSE(decodeLoad(name).signExtend) << name;
    }
    for (const auto *name : {"lh", "c_lh"}) {
        EXPECT_EQ(decodeLoad(name).size, 2) << name;
        EXPECT_TRUE(decodeLoad(name).signExtend) << name;
    }
    EXPECT_EQ(decodeLoad("c_lbu").size, 1);
    EXPECT_FALSE(decodeLoad("c_lbu").signExtend);
    for (const auto *name : {"ld", "c_ld", "c_ldsp"})
        EXPECT_EQ(decodeLoad(name).size, 8) << name;
    for (const auto *name : {"lw", "c_lw", "c_lwsp"}) {
        EXPECT_EQ(decodeLoad(name).size, 4) << name;
        EXPECT_TRUE(decodeLoad(name).signExtend) << name;
    }
    EXPECT_EQ(decodeLoad("lwu").size, 4);
    EXPECT_FALSE(decodeLoad("lwu").signExtend);
    EXPECT_EQ(decodeLoad("lb").size, 1);
    EXPECT_TRUE(decodeLoad("lb").signExtend);
    EXPECT_EQ(decodeLoad("lbu").size, 1);
    for (const auto *name : {"sd", "lr_d", "vle8_v", "unknown"})
        EXPECT_EQ(decodeLoad(name).size, 0) << name;
}

TEST(LldpChain, ZeroPCAndBoundedHistory)
{
    auto chain = Chain::start(0);
    ASSERT_TRUE(chain.valid);
    EXPECT_EQ(chain.length, 1);
    chain = chain.extend(decodeOperation("addi", -8));
    chain = chain.extend(decodeOperation("slli", 3));
    chain = chain.extend(decodeOperation("andi", 255));
    EXPECT_EQ(chain.length, 4);
    EXPECT_EQ(chain.ops[0].imm, -8);
    EXPECT_EQ(chain.ops[1].op, Op::Shl);
    EXPECT_EQ(chain.categories[0], 1);
    EXPECT_EQ(chain.categories[1], 1);
    EXPECT_EQ(chain.categories[2], 1);
    auto fresh = Chain::start(0x200);
    EXPECT_EQ(fresh.length, 1);
    EXPECT_EQ(fresh.categories[0], 0);
    chain.length = 255;
    EXPECT_EQ(chain.extend(decodeOperation("addi", 0)).length, 256);
}

TEST(LldpLoad, FloatingLoadsHaveWidthWithoutIntegerSignedness)
{
    for (const auto *name : {"fld", "c_fld", "c_fldsp", "flw", "c_flw",
                             "c_flwsp"}) {
        const auto info = decodeLoad(name);
        const std::string mnemonic(name);
        EXPECT_EQ(info.size, mnemonic.find("ld") != std::string::npos ? 8 : 4);
        EXPECT_TRUE(info.floating) << name;
        EXPECT_FALSE(info.signExtend) << name;
    }
    EXPECT_FALSE(decodeLoad("c_lh").floating);
    EXPECT_FALSE(decodeLoad("ld").floating);
}

TEST(LldpChain, FloatingRootStaysNonReplayableThroughAllPropagation)
{
    auto chain = Chain::start(0x1002);
    chain.producerFloating = true;
    // Even an accidentally replayable FP root must never pass the guard.
    EXPECT_FALSE(chain.trainable());
    chain.replayable = false;
    chain = chain.extend(decodeOperation("addi", 8));
    chain = chain.extendDependencyOnly(SourceForm::Other);
    EXPECT_TRUE(chain.producerFloating);
    EXPECT_FALSE(chain.trainable());
    const auto integer = Chain::start(0x1004);
    EXPECT_FALSE(integer.producerFloating);
    EXPECT_TRUE(integer.trainable());
    EXPECT_FALSE(Hint{}.valueReplayable);
}

TEST(LldpChain, DualSourceOnlyPropagatesLength)
{
    auto chain = Chain::start(0x1000);
    chain = chain.extendDependencyOnly(SourceForm::DualRegister);
    EXPECT_EQ(chain.length, 2);
    EXPECT_FALSE(chain.replayable);
    EXPECT_EQ(chain.dualSrcRegisterOps, 1);
    EXPECT_EQ(chain.singleSrcImmediateOps, 0);
    EXPECT_EQ(chain.ops[0].op, Op::Other);
    EXPECT_EQ(chain.categories[0], 0);

    chain = chain.extend(decodeOperation("addi", 8));
    EXPECT_EQ(chain.length, 3);
    EXPECT_FALSE(chain.replayable);
    EXPECT_EQ(chain.dualSrcRegisterOps, 1);
    EXPECT_EQ(chain.singleSrcImmediateOps, 1);
}

TEST(LldpReplay, ImmediateOperationsAndWordSignExtension)
{
    uint64_t value = 0x1000;
    ASSERT_TRUE(apply(decodeOperation("addi", -8), value));
    EXPECT_EQ(value, 0xff8);
    ASSERT_TRUE(apply(decodeOperation("slli", 3), value));
    EXPECT_EQ(value, 0x7fc0);
    ASSERT_TRUE(apply(decodeOperation("xori", 8), value));
    EXPECT_EQ(value, 0x7fc8);
    value = 0x80000000;
    ASSERT_TRUE(apply(decodeOperation("addiw", 0), value));
    EXPECT_EQ(value, 0xffffffff80000000ULL);
    ASSERT_TRUE(apply(decodeOperation("sraiw", 4), value));
    EXPECT_EQ(value, 0xfffffffff8000000ULL);
    value = 0x80000000;
    ASSERT_TRUE(apply(decodeOperation("srliw", 4), value));
    EXPECT_EQ(value, 0x8000000);
    value = ~uint64_t(0);
    ASSERT_TRUE(apply(decodeOperation("c_andi", 7), value));
    EXPECT_EQ(value, 7);
    ASSERT_FALSE(apply(decodeOperation("add", 0), value));
    ASSERT_FALSE(apply(decodeOperation("mul", 0), value));
}

TEST(LldpReplacement, TreePLRUIsNotTimestampLRU)
{
    PLRU<4> tree;
    EXPECT_EQ(tree.victim(), 0);
    tree.touch(0);
    EXPECT_EQ(tree.victim(), 2);
    tree.touch(2);
    EXPECT_EQ(tree.victim(), 1);
    tree.touch(1);
    EXPECT_EQ(tree.victim(), 3);
    tree.touch(3);
    EXPECT_EQ(tree.victim(), 0);
    PLRU<64> larger;
    for (unsigned i = 0; i < 64; ++i)
        larger.touch(i);
    EXPECT_EQ(larger.victim(), 0);
    larger.touch(0);
    EXPECT_EQ(larger.victim(), 32);
}

TEST(LldpChain, SourceFormDoesNotMeanReplaySupport)
{
    EXPECT_EQ(sourceForm(1, true), SourceForm::SingleImmediate);
    EXPECT_EQ(sourceForm(2, false), SourceForm::DualRegister);
    EXPECT_EQ(sourceForm(1, false), SourceForm::Other);
    EXPECT_EQ(sourceForm(3, false), SourceForm::Other);
    auto unsupported = Chain::start(0x100).extend(decodeOperation("slti", 4));
    EXPECT_EQ(unsupported.singleSrcImmediateOps, 1);
    EXPECT_EQ(unsupported.dualSrcRegisterOps, 0);
    EXPECT_FALSE(unsupported.trainable());
    auto other = Chain::start(0x100).extendDependencyOnly(SourceForm::Other);
    EXPECT_EQ(other.dualSrcRegisterOps, 0);
}

TEST(LldpChain, MixedChainsStayExcludedAndLoadRestarts)
{
    auto single = Chain::start(0x100).extend(decodeOperation("addi", 8));
    ASSERT_TRUE(single.trainable());
    auto mixed = single.extendDependencyOnly(SourceForm::DualRegister);
    EXPECT_EQ(mixed.producerPC, 0x100);
    EXPECT_EQ(mixed.length, 3);
    EXPECT_EQ(mixed.ops[0], single.ops[0]);
    EXPECT_EQ(mixed.ops[1], Operation{});
    EXPECT_FALSE(mixed.trainable());
    auto longer = mixed.extend(decodeOperation("slli", 2));
    EXPECT_EQ(longer.length, 4);
    EXPECT_EQ(longer.singleSrcImmediateOps, 2);
    EXPECT_EQ(longer.dualSrcRegisterOps, 1);
    EXPECT_FALSE(longer.trainable());
    EXPECT_EQ(longer.ops, mixed.ops);
    auto next = Chain::start(0x200);
    EXPECT_TRUE(next.trainable());
    EXPECT_EQ(next.length, 1);
    EXPECT_EQ(next.singleSrcImmediateOps, 0);
    EXPECT_EQ(next.dualSrcRegisterOps, 0);
    auto invalid = Chain{}.extendDependencyOnly(SourceForm::DualRegister);
    EXPECT_FALSE(invalid.valid);
    EXPECT_EQ(invalid.length, 0);
    EXPECT_EQ(invalid.dualSrcRegisterOps, 0);
}

TEST(LldpScaled, NativeFusedAndUnfusedAddressChains)
{
    const auto root = Chain::start(0x100);
    const auto other = Chain::start(0x200);
    for (int k = 1; k <= 3; ++k) {
        const auto name = "sh" + std::to_string(k) + "add";
        const auto direct = root.extendRegister(name, root, other);
        ASSERT_TRUE(direct.trainable());
        ASSERT_TRUE(direct.needsBase());
        EXPECT_EQ(direct.ops[0].imm, k);
        EXPECT_EQ(direct.dualSrcRegisterOps, 1);
        const auto fused = "sll" + std::to_string(k) + "add";
        const auto combined = other.extendRegister(fused, root, other);
        EXPECT_EQ(combined.producerPC, root.producerPC);
        EXPECT_EQ(combined.ops, direct.ops);
        EXPECT_FALSE(other.extendRegister(fused, {}, other).trainable());
        const auto shift = root.extend(decodeOperation("slli", k));
        for (const auto &rule : {shift.extendRegister("add", shift, other),
                                 other.extendRegister("add", other, shift)}) {
            EXPECT_EQ(rule.ops, direct.ops);
            EXPECT_EQ(rule.producerPC, root.producerPC);
            EXPECT_EQ(ReplayDescriptor(rule).replayLength, 2);
        }
        EXPECT_FALSE(root.extendRegister(name, {}, root).trainable());
        EXPECT_FALSE(root.extendRegister(name + "_uw", root, {}).trainable());
        EXPECT_FALSE(shift.extendRegister("add", shift, shift).trainable());
        EXPECT_FALSE(direct.extend(decodeOperation("addi", 1)).trainable());
    }
    for (const auto &op : {decodeOperation("slliw", 2),
                           decodeOperation("slli", 4),
                           decodeOperation("slli", 0)}) {
        const auto shifted = root.extend(op);
        EXPECT_FALSE(shifted.extendRegister("add", shifted, {}).trainable());
    }
    EXPECT_FALSE(root.extendRegister("sh4add", root, {}).trainable());
    EXPECT_FALSE(root.extendRegister("sll4add", root, {}).trainable());
    EXPECT_FALSE(root.extendRegister("add", root, other).trainable());
}

TEST(LldpScaled, OnlyTerminalScaledAddsAndAllImmediatePrefixes)
{
    const auto root = Chain::start(0x100);
    const auto other = Chain::start(0x200);
    const Operation prefixes[] = {
        decodeOperation("addi", -9), decodeOperation("addiw", -9),
        decodeOperation("slli", 2), decodeOperation("slliw", 2),
        decodeOperation("srli", 6), decodeOperation("srliw", 6),
        decodeOperation("srai", 6), decodeOperation("sraiw", 6),
        decodeOperation("andi", -64), decodeOperation("ori", 8),
        decodeOperation("xori", -8)
    };
    ProducerValues values(1);
    values.allocate(0, 0);
    const uint64_t input = 0x180000045ULL;
    const uint64_t next = uint64_t(-130);
    const uint64_t base = 0xfffffffe80000000ULL;
    const int64_t offset = -12;
    values.write(0, 0, input);

    for (const auto &op : prefixes) {
        const auto first = root.extend(op);
        for (const auto &second : prefixes)
            EXPECT_TRUE(ReplayDescriptor(first.extend(second)).trainable());

        uint64_t train = input, replay = next;
        ASSERT_TRUE(apply(op, train));
        ASSERT_TRUE(apply(op, replay));
        for (int k = 1; k <= 3; ++k) {
            const auto name = "sh" + std::to_string(k) + "add";
            const auto fused = "sll" + std::to_string(k) + "add";
            const auto direct = first.extendRegister(name, first, other);
            const auto shift = first.extend(decodeOperation("c_slli", k));
            for (const auto &chain : {
                     direct, other.extendRegister(fused, first, other),
                     shift.extendRegister("c_add", shift, other),
                     other.extendRegister("add", other, shift)}) {
                ASSERT_TRUE(chain.needsBase());
                EXPECT_EQ(chain.producerPC, root.producerPC);
                EXPECT_EQ(chain.ops, direct.ops);
                EXPECT_EQ(chain.ops[0], op);
                EXPECT_EQ(chain.ops[1].op, Op::ShAdd);
                EXPECT_EQ(chain.ops[1].imm, k);
                const ReplayDescriptor rule(chain);
                ASSERT_EQ(rule.replayLength, 3);
                ASSERT_TRUE(rule.needsBase());
                const auto sample = values.infer(
                    chain, base + (train << k) + offset, offset);
                ASSERT_EQ(sample, base);
                ScaledBase state;
                uint64_t address = next;
                state.observe(sample, 3);
                state.observe(sample, 3);
                ASSERT_FALSE(state.replay(rule, 3, address));
                EXPECT_EQ(address, next);
                state.observe(sample, 3);
                ASSERT_TRUE(state.replay(rule, 3, address));
                EXPECT_EQ(address, base + (replay << k));
            }
            const auto reversed = root.extendRegister(name, root, other);
            EXPECT_FALSE(ReplayDescriptor(reversed.extend(op)).trainable());
            EXPECT_FALSE(direct.extend(op).trainable());
            EXPECT_FALSE(shift.extendRegister(name, shift, {}).trainable());
            EXPECT_FALSE(shift.extendRegister("add", shift, shift).trainable());
        }
    }
    for (const auto *a : {"sh1add", "sh2add", "sh3add"}) {
        const auto first = root.extendRegister(a, root, {});
        for (const auto *b : {"sh1add", "sh2add", "sh3add"}) {
            const auto pair = first.extendRegister(b, first, {});
            EXPECT_FALSE(pair.needsBase());
            EXPECT_FALSE(ReplayDescriptor(pair).trainable());
        }
    }
}

TEST(LldpScaled, DynamicPairingAndConsumerBaseLifetime)
{
    auto root = Chain::start(0x100);
    root.producerLq = 1;
    root.producerSeq = 7;
    auto chain = root.extendRegister("sh2add", root, {});
    const ReplayDescriptor rule(chain);
    ProducerValues values(120);
    const uint64_t base = 0xffffffff80000120ULL;
    const int64_t offset = -12;
    const uint8_t bytes[] = {0xfe, 0xff, 0xff, 0xff};
    EXPECT_EQ(loadValue(bytes, 4, false), 0xfffffffeULL);
    const auto index = loadValue(bytes, 4, true);
    ASSERT_EQ(index, uint64_t(-2));
    const uint64_t effective = base - 8 + offset;
    values.allocate(1, 7);
    EXPECT_FALSE(values.infer(chain, effective, offset));
    values.write(1, 7, index);
    auto sample = values.infer(chain, effective, offset);
    ASSERT_EQ(sample, base);
    ScaledBase state;
    uint64_t address = 9;
    state.observe(sample, 3);
    state.observe(sample, 3);
    EXPECT_FALSE(state.replay(rule, 3, address));
    values.allocate(121, 14);
    values.write(1, 7, 0x1234); // Stale write after slot reuse.
    EXPECT_FALSE(values.infer(chain, effective, offset));
    state.observe(values.infer(chain, effective, offset), 3);
    EXPECT_EQ(state.confidence, 2);
    chain.producerLq = 121;
    chain.producerSeq = 14;
    EXPECT_FALSE(values.infer(chain, effective, offset));
    values.write(121, 14, 0x100000001ULL);
    sample = values.infer(chain, base + (0x100000001ULL << 2) + 8, 8);
    ASSERT_EQ(sample, base);
    EXPECT_FALSE(state.observe(sample, 3));
    ASSERT_TRUE(state.replay(rule, 3, address));
    EXPECT_EQ(address + offset, base + 24);
    EXPECT_TRUE(state.observe(0, 3));
    EXPECT_FALSE(state.replay(rule, 3, address));
    for (unsigned i = 0; i < 8; ++i)
        state.observe(0, 3);
    EXPECT_EQ(state.confidence, 3);
    address = index;
    ASSERT_TRUE(state.replay(rule, 3, address));
    EXPECT_EQ(address + offset, uint64_t(-20));
    values.flush();
    values.write(121, 14, index);
    EXPECT_FALSE(values.infer(chain, effective, offset));
}
