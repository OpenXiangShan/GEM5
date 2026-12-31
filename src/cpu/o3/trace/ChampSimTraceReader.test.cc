// Unit tests for ChampSimTraceReader buffering, address mapping, and
// branch target lookahead behavior.

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <string>
#include <vector>

#include "cpu/o3/trace/CBP2025TraceReader.hh"
#include "cpu/o3/trace/ChampSimTraceReader.hh"
#include "cpu/o3/trace/TraceMetaGuard.hh"
#include "cpu/o3/trace/TraceRTLTraceReader.hh"
#include "ext/iostream3/zfstream.h"
#include "gtest/gtest.h"

namespace {

// Recreate the ChampSim binary record layout used by the reader.
// This must match the struct defined in ChampSimTraceReader.
struct CSInstr
{
    uint64_t ip;
    uint8_t is_branch;
    uint8_t branch_taken;
    static constexpr size_t NUM_INSTR_DESTINATIONS = 2;
    static constexpr size_t NUM_INSTR_SOURCES = 4;
    uint8_t destination_registers[NUM_INSTR_DESTINATIONS]{};
    uint8_t source_registers[NUM_INSTR_SOURCES]{};
    uint64_t destination_memory[NUM_INSTR_DESTINATIONS]{};
    uint64_t source_memory[NUM_INSTR_SOURCES]{};
};

static CSInstr
makeInstr(uint64_t ip, bool is_branch = false, bool branch_taken = false,
          std::initializer_list<uint64_t> src_mem = {},
          std::initializer_list<uint64_t> dst_mem = {},
          std::initializer_list<uint8_t> src_regs = {},
          std::initializer_list<uint8_t> dst_regs = {})
{
    CSInstr inst{};
    inst.ip = ip;
    inst.is_branch = is_branch ? 1 : 0;
    inst.branch_taken = branch_taken ? 1 : 0;

    size_t idx = 0;
    for (auto addr : dst_mem) {
        if (idx < CSInstr::NUM_INSTR_DESTINATIONS)
            inst.destination_memory[idx++] = addr;
    }

    idx = 0;
    for (auto addr : src_mem) {
        if (idx < CSInstr::NUM_INSTR_SOURCES)
            inst.source_memory[idx++] = addr;
    }

    idx = 0;
    for (auto reg : src_regs) {
        if (idx < CSInstr::NUM_INSTR_SOURCES)
            inst.source_registers[idx++] = reg;
    }

    idx = 0;
    for (auto reg : dst_regs) {
        if (idx < CSInstr::NUM_INSTR_DESTINATIONS)
            inst.destination_registers[idx++] = reg;
    }

    return inst;
}

enum class TraceFileMode
{
    Binary,
    Gzip,
};

static bool
writeTraceFile(const std::string &path, const std::vector<CSInstr> &insts,
               TraceFileMode mode = TraceFileMode::Binary)
{
    if (mode == TraceFileMode::Binary) {
        std::ofstream ofs(path, std::ios::binary);
        if (!ofs.is_open()) return false;
        for (const auto &ins : insts) {
            ofs.write(reinterpret_cast<const char*>(&ins), sizeof(CSInstr));
            if (!ofs.good()) return false;
        }
        ofs.close();
        return ofs.good();
    }

    gzofstream gz(path.c_str());
    if (!gz.good()) return false;
    for (const auto &ins : insts) {
        gz.write(reinterpret_cast<const char*>(&ins), sizeof(CSInstr));
        if (!gz.good()) return false;
    }
    gz.close();
    return gz.good();
}

enum class CBPInstClass : uint8_t
{
    ALU = 0,
};

static bool
writeCBPTraceFile(const std::string &path, const std::vector<uint64_t> &pcs,
                  TraceFileMode mode = TraceFileMode::Binary)
{
    auto writeOne = [](auto &stream, uint64_t pc) {
        const auto type = static_cast<uint8_t>(CBPInstClass::ALU);
        const uint8_t numInRegs = 0;
        const uint8_t numOutRegs = 0;
        stream.write(reinterpret_cast<const char*>(&pc), sizeof(pc));
        stream.write(reinterpret_cast<const char*>(&type), sizeof(type));
        stream.write(reinterpret_cast<const char*>(&numInRegs), sizeof(numInRegs));
        stream.write(reinterpret_cast<const char*>(&numOutRegs), sizeof(numOutRegs));
        return stream.good();
    };

    if (mode == TraceFileMode::Binary) {
        std::ofstream ofs(path, std::ios::binary);
        if (!ofs.is_open()) return false;
        for (const auto pc : pcs) {
            if (!writeOne(ofs, pc)) return false;
        }
        ofs.close();
        return ofs.good();
    }

    gzofstream gz(path.c_str());
    if (!gz.good()) return false;
    for (const auto pc : pcs) {
        if (!writeOne(gz, pc)) return false;
    }
    gz.close();
    return gz.good();
}

// Reader tests verify record conversion. The mapping itself is checked in
// trace_addr_map.test.cc.
static uint64_t
mapHash(uint64_t trace_addr, uint64_t base = 0x10000000ULL,
        uint64_t size = 0x40000000ULL, bool page_align = true)
{
    return gem5::o3::TraceReader::mapTracePcToVirtual(
        trace_addr, {base, size, "hash", page_align});
}

static uint64_t
mapLinear(uint64_t trace_addr, uint64_t base, uint64_t size, bool page_align)
{
    return gem5::o3::TraceReader::mapTracePcToVirtual(
        trace_addr, {base, size, "linear", page_align});
}

static inline void
markAsCondBranch(CSInstr &inst, bool taken)
{
    // Match ChampSimTraceReader::determineInstType conditional branch pattern:
    // - writes IP
    // - reads IP and FLAGS
    inst.is_branch = 1;
    inst.branch_taken = taken ? 1 : 0;
    inst.destination_registers[0] = 26; // REG_IP
    inst.source_registers[0] = 26;      // REG_IP
    inst.source_registers[1] = 25;      // REG_FL
}

class TraceFileGuard
{
  public:
    explicit TraceFileGuard(std::string path) : tracePath(std::move(path)) {}
    ~TraceFileGuard() { std::remove(tracePath.c_str()); }
    const std::string& path() const { return tracePath; }

  private:
    std::string tracePath;
};

} // anonymous namespace

using gem5::o3::ChampSimTraceReader;
using gem5::o3::CBP2025TraceReader;
using gem5::o3::TraceInstruction;

TEST(TraceRTLTraceReaderTest, ExceptionMarkerOnlyIssuesRecordedAccesses)
{
    struct Record
    {
        uint64_t pc, pcPa, memVa, memPa, target;
        uint32_t bits;
        uint8_t memTypeSize, branchType, taken, exception;
    };
    static_assert(sizeof(Record) == 48);
    constexpr uint32_t ld = 0x0007b803; // sierra.a.1-5: ld a6, 0(a5)
    constexpr uint32_t lw = 0x0003a583; // sierra.a.3-10: lw a1, 0(t2)
    constexpr uint32_t sw = 0x00632023;
    constexpr uint32_t amoadd = 0x006322af;
    constexpr uint32_t nop = 0x00000013;
    const Record records[] = {
        {0x1000, 0, 0xabc, 0, 0x2000, ld, 0, 0, 0, 1},
        {0x2000, 0, 0xabc, 0, 0x3000, lw, 0, 0, 0, 1},
        {0x3000, 0, 0xabc, 0, 0x4000, sw, 0, 0, 0, 1},
        {0x4000, 0, 0xabc, 0, 0x5000, amoadd, 0, 0, 0, 1},
        {0x5000, 0, 0xabc, 0, 0x6000, lw, 0x21, 0, 0, 1},
        {0x6000, 0, 0xabc, 0, 0, sw, 0x22, 0, 0, 0},
    };
    TraceFileGuard file("tracertl_memory_marker.bin");
    std::ofstream out(file.path(), std::ios::binary);
    out.write(reinterpret_cast<const char*>(records), sizeof(records));
    out.close();
    ASSERT_TRUE(out.good());

    constexpr uint64_t base = 0x80000000;
    gem5::o3::TraceRTLTraceReader reader(
        file.path(), "rtl_memory_marker", "linear", base, 0x100000);
    ASSERT_TRUE(reader.init());
    for (const auto &record : records) {
        const auto instr = reader.getNextInstruction();
        ASSERT_TRUE(instr.isValid());
        EXPECT_EQ(instr.getPC(), base + record.pc);
        EXPECT_EQ(instr.isCtrlFlowChange(), bool(record.exception));
        if (record.exception) {
            EXPECT_EQ(instr.getCtrlFlowTarget(), base + record.target);
        }
        ASSERT_TRUE(instr.hasRawInstBits());
        if (record.memTypeSize == 0) {
            EXPECT_EQ(instr.getInstBits(), nop);
            EXPECT_EQ(instr.getInstType(), TraceInstruction::InstType::ALU);
            EXPECT_TRUE(instr.getLoadAddresses().empty());
            EXPECT_TRUE(instr.getStoreAddresses().empty());
        } else if (record.bits == lw) {
            EXPECT_EQ(instr.getInstType(), TraceInstruction::InstType::LOAD);
            EXPECT_EQ(instr.getInstBits(), record.bits);
            ASSERT_EQ(instr.getLoadAddresses().size(), 1);
            EXPECT_EQ(instr.getLoadAddresses()[0], base + record.memVa);
        } else {
            EXPECT_EQ(instr.getInstType(), TraceInstruction::InstType::STORE);
            EXPECT_EQ(instr.getInstBits(), record.bits);
            ASSERT_EQ(instr.getStoreAddresses().size(), 1);
            EXPECT_EQ(instr.getStoreAddresses()[0], base + record.memVa);
        }
    }
}

TEST(ChampSimTraceReaderTest, ReadsTwoInstructionsAndSetsBranchTargetFromLookahead)
{
    const std::string path = "champsim_reader_test_2.bin";
    TraceFileGuard guard(path);

    CSInstr a{};
    a.ip = 0x1000;
    markAsCondBranch(a, /*taken*/true);
    CSInstr b{};
    b.ip = 0x2000;

    ASSERT_TRUE(writeTraceFile(path, {a, b}));

    ChampSimTraceReader reader(path, "unit.reader");
    ASSERT_TRUE(reader.init());

    // First instruction should be mapped and have branch target set to the
    // mapped PC of the second instruction due to lookahead.
    TraceInstruction i0 = reader.getNextInstruction();
    ASSERT_TRUE(i0.isValid());
    EXPECT_EQ(i0.getPC(), mapHash(a.ip));
    EXPECT_TRUE(i0.getBranch());
    EXPECT_TRUE(i0.getBranchTaken());
    EXPECT_TRUE(i0.getHasBranchTarget());
    EXPECT_EQ(i0.getBranchTarget(), mapHash(b.ip));

    // Second instruction should be valid and mapped.
    TraceInstruction i1 = reader.getNextInstruction();
    ASSERT_TRUE(i1.isValid());
    EXPECT_EQ(i1.getPC(), mapHash(b.ip));
    EXPECT_FALSE(i1.getBranch());

    // Next read should eventually yield invalid (EOF) once buffer drains.
    // Drain any remaining buffered entries first (none expected here), then EOF.
    TraceInstruction i2 = reader.getNextInstruction();
    // Depending on buffering, this may already be invalid.
    if (i2.isValid()) {
        TraceInstruction i3 = reader.getNextInstruction();
        EXPECT_FALSE(i3.isValid());
    } else {
        EXPECT_FALSE(i2.isValid());
    }
}

TEST(ChampSimTraceReaderTest, HashMappingProducesAlignedInRegion)
{
    const std::string path = "champsim_reader_test_hash.bin";
    TraceFileGuard guard(path);
    CSInstr x{}; x.ip = 0xDEADBEEFCAFEBABEULL; x.is_branch = 0; x.branch_taken = 0;
    ASSERT_TRUE(writeTraceFile(path, {x}));

    ChampSimTraceReader reader(path, "unit.reader.hash");
    ASSERT_TRUE(reader.init());

    auto instr = reader.getNextInstruction();
    ASSERT_TRUE(instr.isValid());
    uint64_t pc = instr.getPC();

    // Defaults: base=0x10000000, size=0x40000000
    EXPECT_GE(pc, 0x10000000ULL);
    EXPECT_LT(pc, 0x10000000ULL + 0x40000000ULL);
    EXPECT_EQ(pc, mapHash(x.ip));
}

TEST(ChampSimTraceReaderTest, MarksNonBranchDiscontinuityForTraceRecovery)
{
    const std::string path = "champsim_reader_test_ctrl_flow_change.bin";
    TraceFileGuard guard(path);
    const CSInstr first = makeInstr(0x1000);
    const CSInstr successor = makeInstr(0x2000);
    ASSERT_TRUE(writeTraceFile(path, {first, successor}));

    ChampSimTraceReader reader(path, "unit.reader.ctrl_flow_change");
    ASSERT_TRUE(reader.init());

    const auto record = reader.getNextInstruction();
    ASSERT_TRUE(record.isValid());
    EXPECT_FALSE(record.getBranch());
    EXPECT_TRUE(record.isCtrlFlowChange());
    EXPECT_TRUE(record.getHasCtrlFlowTarget());
    EXPECT_EQ(record.getCtrlFlowTarget(), mapHash(successor.ip));
}

TEST(ChampSimTraceReaderTest, TakenBranchWithoutLookaheadHasNoTarget)
{
    const std::string path = "champsim_reader_test_branch_eof.bin";
    TraceFileGuard guard(path);
    CSInstr branch = makeInstr(0x4000, /*is_branch*/true, /*taken*/true);
    markAsCondBranch(branch, /*taken*/true);
    ASSERT_TRUE(writeTraceFile(path, {branch}));

    ChampSimTraceReader reader(path, "unit.reader.branch_eof");
    ASSERT_TRUE(reader.init());

    auto instr = reader.getNextInstruction();
    ASSERT_TRUE(instr.isValid());
    EXPECT_TRUE(instr.getBranch());
    EXPECT_TRUE(instr.getBranchTaken());
    EXPECT_FALSE(instr.getHasBranchTarget());
}

TEST(ChampSimTraceReaderTest, NotTakenBranchHasNoTarget)
{
    const std::string path = "champsim_reader_test_branch_not_taken.bin";
    TraceFileGuard guard(path);
    CSInstr branch = makeInstr(0x8000, true, false);
    markAsCondBranch(branch, /*taken*/false);
    CSInstr next = makeInstr(0x8040, false, false);
    ASSERT_TRUE(writeTraceFile(path, {branch, next}));

    ChampSimTraceReader reader(path, "unit.reader.branch_nt");
    ASSERT_TRUE(reader.init());

    auto instr = reader.getNextInstruction();
    ASSERT_TRUE(instr.isValid());
    EXPECT_TRUE(instr.getBranch());
    EXPECT_FALSE(instr.getBranchTaken());
    EXPECT_FALSE(instr.getHasBranchTarget());
}

TEST(ChampSimTraceReaderTest, ExtractsMemoryAndRegisterState)
{
    const std::string path = "champsim_reader_test_memregs.bin";
    TraceFileGuard guard(path);
    CSInstr mem = makeInstr(0x9000, false, false,
                             /*src_mem*/{0xABCDEF100ULL, 0},
                             /*dst_mem*/{0xABCDEF200ULL},
                             /*src_regs*/{5, 7, 9},
                             /*dst_regs*/{10});
    ASSERT_TRUE(writeTraceFile(path, {mem}));

    ChampSimTraceReader reader(path, "unit.reader.memregs");
    ASSERT_TRUE(reader.init());

    auto instr = reader.getNextInstruction();
    ASSERT_TRUE(instr.isValid());

    auto loads = instr.getLoadAddresses();
    ASSERT_EQ(loads.size(), 1U);
    EXPECT_EQ(loads[0], mapHash(0xABCDEF100ULL));

    auto stores = instr.getStoreAddresses();
    ASSERT_EQ(stores.size(), 1U);
    EXPECT_EQ(stores[0], mapHash(0xABCDEF200ULL));

    auto load_vals = instr.getLoadValues();
    ASSERT_EQ(load_vals.size(), 1U);
    EXPECT_EQ(load_vals[0], 0xABCDEF100ULL ^ 0xDEADBEEF);

    auto store_vals = instr.getStoreValues();
    ASSERT_EQ(store_vals.size(), 1U);
    EXPECT_EQ(store_vals[0], (0xABCDEF200ULL ^ 0x9000ULL) + 0x12345678ULL);

    auto src_regs = instr.getSrcRegs();
    // 5 is mapped to x3 by the reader to avoid overloading RA semantics.
    EXPECT_EQ(std::vector<uint8_t>({3, 7, 9}), src_regs);
    auto dst_regs = instr.getDstRegs();
    EXPECT_EQ(std::vector<uint8_t>({10}), dst_regs);
}

TEST(ChampSimTraceReaderTest, NormalizesRegistersToRiscVAbi)
{
    const std::string path = "champsim_reader_test_regmap.bin";
    TraceFileGuard guard(path);
    // src: SP(6)->x2, FLAGS(25)->x0, IP(26)->x0, reg1->x3 (avoid RA), reg5->x3 (avoid alt RA), >32 -> x0
    // dst: SP(6)->x2, FLAGS(25)->x0
    CSInstr rmap = makeInstr(0x7000, false, false,
                             /*src_mem*/{},
                             /*dst_mem*/{},
                             /*src_regs*/{6, 25, 26, 1, 5},
                             /*dst_regs*/{6, 25});
    ASSERT_TRUE(writeTraceFile(path, {rmap}));

    ChampSimTraceReader reader(path, "unit.reader.regmap");
    ASSERT_TRUE(reader.init());

    auto instr = reader.getNextInstruction();
    ASSERT_TRUE(instr.isValid());

    // Current implementation exposes up to four ChampSim source registers;
    // FLAGS/IP are normalized to x0, SP to x2, and RA to x3.
    EXPECT_EQ(instr.getSrcRegs(), (std::vector<uint8_t>{2, 0, 0, 3}));
    EXPECT_EQ(instr.getDstRegs(), (std::vector<uint8_t>{2, 0}));
}

TEST(ChampSimTraceReaderTest, HashMappingWrapsWithinConfiguredWindow)
{
    const std::string path = "champsim_reader_test_hash_wrap.bin";
    TraceFileGuard guard(path);
    CSInstr inst = makeInstr(0x100000000ULL);
    ASSERT_TRUE(writeTraceFile(path, {inst}));

    ChampSimTraceReader reader(path, "unit.reader.hash_wrap");
    reader.setAddressMapping(/*base*/0x30000000ULL, /*size*/0x1800ULL,
                             "hash", /*pageAlign*/true);
    ASSERT_TRUE(reader.init());

    auto instr = reader.getNextInstruction();
    ASSERT_TRUE(instr.isValid());

    uint64_t expected = mapHash(0x100000000ULL, 0x30000000ULL, 0x1800ULL, true);
    EXPECT_EQ(instr.getPC(), expected);
}

TEST(ChampSimTraceReaderTest, HashMappingWithoutPageAlignUsesByteOffset)
{
    const std::string path = "champsim_reader_test_hash_no_align.bin";
    TraceFileGuard guard(path);
    CSInstr inst = makeInstr(0x12345ULL);
    ASSERT_TRUE(writeTraceFile(path, {inst}));

    ChampSimTraceReader reader(path, "unit.reader.hash_noalign");
    reader.setAddressMapping(/*base*/0x28000000ULL, /*size*/0x2000ULL,
                             "hash", /*pageAlign*/false);
    ASSERT_TRUE(reader.init());

    auto ti = reader.getNextInstruction();
    ASSERT_TRUE(ti.isValid());

    uint64_t expected = mapHash(0x12345ULL, 0x28000000ULL, 0x2000ULL, false);
    EXPECT_EQ(ti.getPC(), expected);
}

TEST(ChampSimTraceReaderTest, LinearMappingHandlesBothAlignmentModes)
{
    const std::string path = "champsim_reader_test_linear_modes.bin";
    TraceFileGuard guard(path);
    CSInstr inst_a = makeInstr(0xABCDEF123ULL);
    CSInstr inst_b = makeInstr(0xABCDEF127ULL);
    ASSERT_TRUE(writeTraceFile(path, {inst_a, inst_b}));

    ChampSimTraceReader reader_aligned(path, "unit.reader.linear_aligned");
    reader_aligned.setAddressMapping(/*base*/0x40000000ULL, /*size*/0x4000ULL,
                                     "linear", /*pageAlign*/true);
    ASSERT_TRUE(reader_aligned.init());
    auto ti_aligned = reader_aligned.getNextInstruction();
    ASSERT_TRUE(ti_aligned.isValid());
    EXPECT_EQ(ti_aligned.getPC(),
              mapLinear(0xABCDEF123ULL, 0x40000000ULL, 0x4000ULL, true));

    ChampSimTraceReader reader_unaligned(path, "unit.reader.linear_unaligned");
    reader_unaligned.setAddressMapping(/*base*/0x50000000ULL, /*size*/0x4000ULL,
                                       "linear", /*pageAlign*/false);
    ASSERT_TRUE(reader_unaligned.init());
    auto ti_unaligned = reader_unaligned.getNextInstruction();
    ASSERT_TRUE(ti_unaligned.isValid());
    EXPECT_EQ(ti_unaligned.getPC(),
              mapLinear(0xABCDEF123ULL, 0x50000000ULL, 0x4000ULL, false));
}

TEST(ChampSimTraceReaderTest, ResetReturnsToBeginning)
{
    const std::string path = "champsim_reader_test_reset.bin";
    TraceFileGuard guard(path);
    CSInstr first = makeInstr(0x1000);
    CSInstr second = makeInstr(0x2000);
    ASSERT_TRUE(writeTraceFile(path, {first, second}));

    ChampSimTraceReader reader(path, "unit.reader.reset");
    ASSERT_TRUE(reader.init());

    auto i0 = reader.getNextInstruction();
    auto i1 = reader.getNextInstruction();
    ASSERT_TRUE(i0.isValid());
    ASSERT_TRUE(i1.isValid());
    EXPECT_NE(i0.getPC(), i1.getPC());

    ASSERT_TRUE(reader.reset());
    auto again = reader.getNextInstruction();
    ASSERT_TRUE(again.isValid());
    EXPECT_EQ(again.getPC(), i0.getPC());
}

TEST(ChampSimTraceReaderTest, RestoreCheckpointRecoversBufferedState)
{
    const std::string path = "champsim_reader_test_checkpoint.bin";
    TraceFileGuard guard(path);
    std::vector<CSInstr> insts;
    const int total_insts = 1024;
    insts.reserve(total_insts);
    for (int i = 0; i < total_insts; ++i) {
        insts.push_back(makeInstr(0x1000 + i * 0x10));
    }
    ASSERT_TRUE(writeTraceFile(path, insts));

    ChampSimTraceReader reader(path, "unit.reader.checkpoint");
    ASSERT_TRUE(reader.init());

    auto first = reader.getNextInstruction();
    auto second = reader.getNextInstruction();
    ASSERT_TRUE(first.isValid());
    ASSERT_TRUE(second.isValid());

    auto checkpoint = reader.createCheckpoint();
    ASSERT_TRUE(checkpoint.valid);
    auto third = reader.getNextInstruction();
    ASSERT_TRUE(third.isValid());

    ASSERT_TRUE(reader.restoreCheckpoint(checkpoint));
    auto replay = reader.getNextInstruction();
    ASSERT_TRUE(replay.isValid());
    EXPECT_EQ(replay.getPC(), third.getPC());
}

TEST(ChampSimTraceReaderTest, SeekToInstructionWithoutCheckpointsResetsStream)
{
    const std::string path = "champsim_reader_test_seek.bin";
    TraceFileGuard guard(path);
    std::vector<CSInstr> insts;
    for (int i = 0; i < 4; ++i) {
        insts.push_back(makeInstr(0x5000 + i * 0x10));
    }
    ASSERT_TRUE(writeTraceFile(path, insts));

    ChampSimTraceReader reader(path, "unit.reader.seek");
    ASSERT_TRUE(reader.init());

    ASSERT_TRUE(reader.seekToInstruction(2));
    auto instr = reader.getNextInstruction();
    ASSERT_TRUE(instr.isValid());
    EXPECT_EQ(instr.getPC(), mapHash(insts[2].ip));
}

TEST(CBP2025TraceReaderTest, SoftSeekFallbackUsesHardSeekWithoutRecursion)
{
    const std::string path = "cbp2025_reader_test_seek.bin";
    TraceFileGuard guard(path);
    std::vector<uint64_t> pcs;
    for (int index = 0; index < 16; ++index) {
        pcs.push_back(0x80001000ULL + index * 0x10ULL);
    }
    ASSERT_TRUE(writeCBPTraceFile(path, pcs));

    CBP2025TraceReader reader(path, "unit.cbp.reader.seek");
    ASSERT_TRUE(reader.init());

    ASSERT_TRUE(reader.softSeekToInstruction(2));
    auto instr = reader.getNextInstruction();
    ASSERT_TRUE(instr.isValid());
    EXPECT_EQ(instr.getPC(), mapHash(pcs[2], 0x80000000ULL));
}

TEST(CBP2025TraceReaderTest, RepeatSoftSeekAfterHardSeekReturnsSameRecord)
{
    // Regression for the hard-seek history-window label: softSeek(N) must
    // leave the window labelled with the 1-based index of the record the
    // next fetch returns (N+1), so that a repeated softSeek(N) replays that
    // same record instead of taking the "already aligned" path and returning
    // its successor.
    const std::string path = "cbp2025_reader_test_repeat_softseek.bin";
    TraceFileGuard guard(path);
    std::vector<uint64_t> pcs;
    for (int index = 0; index < 16; ++index) {
        pcs.push_back(0x80001000ULL + index * 0x10ULL);
    }
    ASSERT_TRUE(writeCBPTraceFile(path, pcs));

    CBP2025TraceReader reader(path, "unit.cbp.reader.repeatseek");
    ASSERT_TRUE(reader.init());

    // Empty history forces the first rollback through the hard-seek fallback.
    ASSERT_TRUE(reader.softSeekToInstruction(2));
    auto first = reader.getNextInstruction();
    ASSERT_TRUE(first.isValid());
    EXPECT_EQ(first.getPC(), mapHash(pcs[2], 0x80000000ULL));
    const uint64_t first_seq = first.getSeqNum();

    // The same rollback must replay the same record, not skip ahead.
    ASSERT_TRUE(reader.softSeekToInstruction(2));
    auto replay = reader.getNextInstruction();
    ASSERT_TRUE(replay.isValid());
    EXPECT_EQ(replay.getSeqNum(), first_seq)
        << "repeated soft seek after a hard seek must return the same record";
    EXPECT_EQ(replay.getPC(), first.getPC())
        << "repeated soft seek must not return the successor record";
}

TEST(ChampSimTraceReaderTest, RepeatSoftSeekAfterHardSeekReturnsSameRecord)
{
    const std::string path = "champsim_reader_test_repeat_softseek.bin";
    TraceFileGuard guard(path);
    std::vector<CSInstr> insts;
    for (int i = 0; i < 16; ++i) {
        insts.push_back(makeInstr(0x13000 + i * 0x10));
    }
    ASSERT_TRUE(writeTraceFile(path, insts));

    ChampSimTraceReader reader(path, "unit.cs.reader.repeatseek");
    ASSERT_TRUE(reader.init());

    ASSERT_TRUE(reader.softSeekToInstruction(2));
    auto first = reader.getNextInstruction();
    ASSERT_TRUE(first.isValid());
    EXPECT_EQ(first.getPC(), mapHash(insts[2].ip));
    const uint64_t first_seq = first.getSeqNum();

    ASSERT_TRUE(reader.softSeekToInstruction(2));
    auto replay = reader.getNextInstruction();
    ASSERT_TRUE(replay.isValid());
    EXPECT_EQ(replay.getSeqNum(), first_seq)
        << "repeated soft seek after a hard seek must return the same record";
    EXPECT_EQ(replay.getPC(), first.getPC())
        << "repeated soft seek must not return the successor record";
}

TEST(ChampSimTraceReaderTest, HandlesCompressedTraceInput)
{
    const std::string path = "champsim_reader_test_compressed.bin.gz";
    TraceFileGuard guard(path);
    std::vector<CSInstr> insts;
    for (int i = 0; i < 64; ++i) {
        insts.push_back(makeInstr(0x12345000 + i * 0x10));
    }
    ASSERT_TRUE(writeTraceFile(path, insts, TraceFileMode::Gzip));

    ChampSimTraceReader reader(path, "unit.reader.gz");
    ASSERT_TRUE(reader.init());

    auto ti = reader.getNextInstruction();
    ASSERT_TRUE(ti.isValid());
    EXPECT_EQ(ti.getPC(), mapHash(0x12345000ULL));
}

TEST(ChampSimTraceReaderTest, InitFailsForTooSmallTrace)
{
    const std::string path = "champsim_reader_test_small.bin";
    TraceFileGuard guard(path);
    std::ofstream ofs(path, std::ios::binary);
    ASSERT_TRUE(ofs.is_open());
    uint32_t dummy = 0xDEADBEEF;
    ofs.write(reinterpret_cast<const char*>(&dummy), sizeof(dummy));
    ofs.close();

    ChampSimTraceReader reader(path, "unit.reader.small");
    EXPECT_FALSE(reader.init());
}

TEST(ChampSimTraceReaderTest, LinearMappingPageAlignedPreservesOffset)
{
    const std::string path = "champsim_reader_test_linear.bin";
    TraceFileGuard guard(path);
    CSInstr x{}; x.ip = 0x12345678ABCDEF10ULL; x.is_branch = 0; x.branch_taken = 0;
    ASSERT_TRUE(writeTraceFile(path, {x}));

    ChampSimTraceReader reader(path, "unit.reader.linear");
    // Configure linear mapping with a small window and page alignment
    reader.setAddressMapping(/*base*/0x20000000ULL, /*size*/0x10000ULL,
                             /*mode*/"linear", /*pageAlign*/true);
    ASSERT_TRUE(reader.init());

    auto instr = reader.getNextInstruction();
    ASSERT_TRUE(instr.isValid());
    uint64_t pc = instr.getPC();

    EXPECT_GE(pc, 0x20000000ULL);
    EXPECT_LT(pc, 0x20000000ULL + 0x10000ULL);
    EXPECT_EQ(pc & 0x3ULL, 0ULL);
    // Page-offset preserved
    constexpr uint64_t PAGE_SIZE = 4096ULL;
    EXPECT_EQ(pc % PAGE_SIZE, x.ip % PAGE_SIZE);
}

// ---------------------------------------------------------------------------
// L1 reader contract tests (anchored, both implementations).
//
// Shared seek contract, pinned by the two existing data points above
// (ChampSim seek(2) -> pcs[2]; CBP softSeek(2) -> pcs[2]):
//   after seek(N) / softSeekToInstruction(N), the next getNextInstruction()
//   returns the (N+1)-th instruction (0-based pcs[N]) — for BOTH readers.
//   The reader source comments disagree with each other on this wording,
//   which is exactly the off-by-one minefield of commit 87cdef3360; these
//   tests pin the actual shared behavior. Any future divergence between the
//   two readers fails here.
//
// Tombstones: 87cdef3360 (seek off-by-one), ee8f039617 (CBP hard-seek
// fallback recursion / stub), 364d3b261e (checkpoint pending persistence).
// ---------------------------------------------------------------------------

TEST(ChampSimTraceReaderTest, SeekThenNextReturnsSeekTargetForBothReaders)
{
    // 8-instruction traces for both formats.
    std::vector<CSInstr> cs_insts;
    std::vector<uint64_t> cbp_pcs;
    for (int i = 0; i < 8; ++i) {
        cs_insts.push_back(makeInstr(0xA000 + i * 0x10));
        cbp_pcs.push_back(0xB000 + i * 0x10);
    }

    const std::string cs_path = "champsim_seek_contract.bin";
    const std::string cbp_path = "cbp_seek_contract.bin";
    TraceFileGuard cs_guard(cs_path), cbp_guard(cbp_path);
    ASSERT_TRUE(writeTraceFile(cs_path, cs_insts));
    ASSERT_TRUE(writeCBPTraceFile(cbp_path, cbp_pcs));

    // ChampSim: seek(3) -> pcs[3]; seek(0) -> pcs[0].
    {
        ChampSimTraceReader reader(cs_path, "unit.cs.seekcontract");
        ASSERT_TRUE(reader.init());
        ASSERT_TRUE(reader.seekToInstruction(3));
        auto instr = reader.getNextInstruction();
        ASSERT_TRUE(instr.isValid());
        EXPECT_EQ(instr.getPC(), mapHash(cs_insts[3].ip))
            << "ChampSim seek(3) must return the 4th instruction";
        ASSERT_TRUE(reader.seekToInstruction(0));
        instr = reader.getNextInstruction();
        ASSERT_TRUE(instr.isValid());
        EXPECT_EQ(instr.getPC(), mapHash(cs_insts[0].ip))
            << "ChampSim seek(0) must reset to the first instruction";
    }

    // CBP: seek(3) -> pcs[3]; seek(0) -> pcs[0].
    {
        CBP2025TraceReader reader(cbp_path, "unit.cbp.seekcontract");
        ASSERT_TRUE(reader.init());
        ASSERT_TRUE(reader.seekToInstruction(3));
        auto instr = reader.getNextInstruction();
        ASSERT_TRUE(instr.isValid());
        EXPECT_EQ(instr.getPC(), mapHash(cbp_pcs[3], 0x80000000ULL))
            << "CBP seek(3) must return the 4th instruction";
        ASSERT_TRUE(reader.seekToInstruction(0));
        instr = reader.getNextInstruction();
        ASSERT_TRUE(instr.isValid());
        EXPECT_EQ(instr.getPC(), mapHash(cbp_pcs[0], 0x80000000ULL))
            << "CBP seek(0) must reset to the first instruction";
    }
}

TEST(ChampSimTraceReaderTest, SeekIsIdempotentForBothReaders)
{
    const std::string cs_path = "champsim_seek_idem.bin";
    const std::string cbp_path = "cbp_seek_idem.bin";
    TraceFileGuard cs_guard(cs_path), cbp_guard(cbp_path);
    std::vector<CSInstr> cs_insts;
    std::vector<uint64_t> cbp_pcs;
    for (int i = 0; i < 8; ++i) {
        cs_insts.push_back(makeInstr(0xC000 + i * 0x10));
        cbp_pcs.push_back(0xD000 + i * 0x10);
    }
    ASSERT_TRUE(writeTraceFile(cs_path, cs_insts));
    ASSERT_TRUE(writeCBPTraceFile(cbp_path, cbp_pcs));

    {
        ChampSimTraceReader reader(cs_path, "unit.cs.seekidem");
        ASSERT_TRUE(reader.init());
        ASSERT_TRUE(reader.seekToInstruction(4));
        ASSERT_TRUE(reader.seekToInstruction(4));
        auto instr = reader.getNextInstruction();
        ASSERT_TRUE(instr.isValid());
        EXPECT_EQ(instr.getPC(), mapHash(cs_insts[4].ip));
    }
    {
        CBP2025TraceReader reader(cbp_path, "unit.cbp.seekidem");
        ASSERT_TRUE(reader.init());
        ASSERT_TRUE(reader.seekToInstruction(4));
        ASSERT_TRUE(reader.seekToInstruction(4));
        auto instr = reader.getNextInstruction();
        ASSERT_TRUE(instr.isValid());
        EXPECT_EQ(instr.getPC(), mapHash(cbp_pcs[4], 0x80000000ULL));
    }
}

TEST(ChampSimTraceReaderTest, SeekBeyondEofFailsForBothReaders)
{
    const std::string cs_path = "champsim_seek_eof.bin";
    const std::string cbp_path = "cbp_seek_eof.bin";
    TraceFileGuard cs_guard(cs_path), cbp_guard(cbp_path);
    std::vector<CSInstr> cs_insts;
    std::vector<uint64_t> cbp_pcs;
    for (int i = 0; i < 8; ++i) {
        cs_insts.push_back(makeInstr(0xE000 + i * 0x10));
        cbp_pcs.push_back(0xF000 + i * 0x10);
    }
    ASSERT_TRUE(writeTraceFile(cs_path, cs_insts));
    ASSERT_TRUE(writeCBPTraceFile(cbp_path, cbp_pcs));

    // seek() past the last instruction must fail, not wrap or panic
    // (664723efc3 fail-fast hardening).
    {
        ChampSimTraceReader reader(cs_path, "unit.cs.seekofail");
        ASSERT_TRUE(reader.init());
        EXPECT_FALSE(reader.seekToInstruction(100));
    }
    {
        CBP2025TraceReader reader(cbp_path, "unit.cbp.seekofail");
        ASSERT_TRUE(reader.init());
        EXPECT_FALSE(reader.seekToInstruction(100));
    }
}

TEST(ChampSimTraceReaderTest, SoftSeekReplaysInOrderAfterRollback)
{
    // Recovery replay contract (guards the rollback semantics used by
    // TraceFetch::rollbackTraceReader): after reading k instructions and
    // rolling back with softSeek(N), the reader must replay pcs[N],
    // pcs[N+1], ... in order and then hit EOF.
    const std::string cs_path = "champsim_softseek_replay.bin";
    TraceFileGuard guard(cs_path);
    std::vector<CSInstr> insts;
    for (int i = 0; i < 4; ++i)
        insts.push_back(makeInstr(0x11000 + i * 0x10));
    ASSERT_TRUE(writeTraceFile(cs_path, insts));

    ChampSimTraceReader reader(cs_path, "unit.cs.softseek");
    ASSERT_TRUE(reader.init());
    for (int i = 0; i < 4; ++i)
        reader.getNextInstruction();

    ASSERT_TRUE(reader.softSeekToInstruction(1));
    for (int i = 1; i < 4; ++i) {
        auto instr = reader.getNextInstruction();
        ASSERT_TRUE(instr.isValid());
        EXPECT_EQ(instr.getPC(), mapHash(insts[i].ip))
            << "replay must proceed in order after soft rollback";
    }
    // Draining to EOF: everything after the replay point is consumed once.
    int extra = 0;
    while (reader.getNextInstruction().isValid())
        ++extra;
    EXPECT_EQ(extra, 0) << "replay must not duplicate instructions";
    EXPECT_TRUE(reader.isEOF());
}

TEST(CBP2025TraceReaderTest, SoftSeekReplaysInOrderAfterRollback)
{
    const std::string cbp_path = "cbp_softseek_replay.bin";
    TraceFileGuard guard(cbp_path);
    std::vector<uint64_t> pcs;
    // 16 records: CBP init requires the file to be at least sizeof(CBPInstr)
    // bytes, and the replay contract needs enough history to roll back into.
    for (int i = 0; i < 16; ++i)
        pcs.push_back(0x12000ULL + i * 0x10ULL);
    ASSERT_TRUE(writeCBPTraceFile(cbp_path, pcs));

    CBP2025TraceReader reader(cbp_path, "unit.cbp.softseek");
    ASSERT_TRUE(reader.init());
    for (int i = 0; i < 16; ++i)
        reader.getNextInstruction();

    ASSERT_TRUE(reader.softSeekToInstruction(1));
    for (int i = 1; i < 16; ++i) {
        auto instr = reader.getNextInstruction();
        ASSERT_TRUE(instr.isValid());
        EXPECT_EQ(instr.getPC(), mapHash(pcs[i], 0x80000000ULL))
            << "CBP replay must proceed in order after soft rollback";
    }
    int extra = 0;
    while (reader.getNextInstruction().isValid())
        ++extra;
    EXPECT_EQ(extra, 0) << "CBP replay must not duplicate instructions";
    EXPECT_TRUE(reader.isEOF());
}

TEST(CBP2025TraceReaderTest, CheckpointRoundTripResumesExactly)
{
    // 364d3b261e: checkpoint state (index + pending + buffer) must resume
    // exactly where it was captured; no seqNum gaps, no dropped entries.
    const std::string cbp_path = "cbp_checkpoint_roundtrip.bin";
    TraceFileGuard guard(cbp_path);
    // 1024 records (mirrors the ChampSim checkpoint test): fillBuffer
    // drains the whole file for small traces, leaving the raw stream at
    // EOF where tell() yields -1 and the saved filePosition cannot be
    // seeked back. (Observed edge defect, recorded here: a checkpoint
    // created at stream-EOF is unrestorable through the raw-seek path.)
    std::vector<uint64_t> pcs;
    for (int i = 0; i < 1024; ++i)
        pcs.push_back(0x13000ULL + i * 0x10ULL);
    ASSERT_TRUE(writeCBPTraceFile(cbp_path, pcs));

    CBP2025TraceReader reader(cbp_path, "unit.cbp.ckpt");
    ASSERT_TRUE(reader.init());
    for (int i = 0; i < 3; ++i)
        reader.getNextInstruction();

    const auto cp = reader.createCheckpoint();
    ASSERT_TRUE(cp.valid) << "checkpoint must be valid for a raw stream";
    const uint64_t idx_at_cp = reader.getCurrentInstructionIndex();
    for (int i = 0; i < 2; ++i)
        reader.getNextInstruction();  // advance past the checkpoint

    ASSERT_TRUE(reader.restoreCheckpoint(cp));
    EXPECT_EQ(reader.getCurrentInstructionIndex(), idx_at_cp);
    // Resume from the checkpoint: pcs[3], pcs[4], ... in order.
    for (int i = 3; i < 20; ++i) {
        auto instr = reader.getNextInstruction();
        ASSERT_TRUE(instr.isValid());
        EXPECT_EQ(instr.getPC(), mapHash(pcs[i], 0x80000000ULL))
            << "restore must resume at the checkpointed position";
    }
}

TEST(ChampSimTraceReaderTest, ReadToEofYieldsExactlyNInstructionsForBothReaders)
{
    // Reader-level EOF accounting: draining a trace yields exactly the
    // records written — the per-trace "instrRead == expected count"
    // property from commit e87d6b5db4's validation batch, pinned at the
    // component level.
    const std::string cs_path = "champsim_eof_count.bin";
    const std::string cbp_path = "cbp_eof_count.bin";
    TraceFileGuard cs_guard(cs_path), cbp_guard(cbp_path);
    std::vector<CSInstr> cs_insts;
    std::vector<uint64_t> cbp_pcs;
    for (int i = 0; i < 16; ++i) {
        cs_insts.push_back(makeInstr(0x14000 + i * 0x10));
        cbp_pcs.push_back(0x15000ULL + i * 0x10ULL);
    }
    ASSERT_TRUE(writeTraceFile(cs_path, cs_insts));
    ASSERT_TRUE(writeCBPTraceFile(cbp_path, cbp_pcs));

    {
        ChampSimTraceReader reader(cs_path, "unit.cs.eofcount");
        ASSERT_TRUE(reader.init());
        int count = 0;
        while (reader.getNextInstruction().isValid())
            ++count;
        EXPECT_EQ(count, 16);
        EXPECT_TRUE(reader.isEOF());
    }
    {
        CBP2025TraceReader reader(cbp_path, "unit.cbp.eofcount");
        ASSERT_TRUE(reader.init());
        int count = 0;
        while (reader.getNextInstruction().isValid())
            ++count;
        EXPECT_EQ(count, 16);
        EXPECT_TRUE(reader.isEOF());
    }
}

TEST(ChampSimTraceReaderTest, InitFailsForMissingFileBothReaders)
{
    // Fail-closed contract: a missing trace file must fail init, not
    // produce a half-initialized reader.
    EXPECT_FALSE(ChampSimTraceReader("definitely_missing_cs.bin",
                                     "unit.cs.missing").init());
    EXPECT_FALSE(CBP2025TraceReader("definitely_missing_cbp.bin",
                                    "unit.cbp.missing").init());
}

// ---------------------------------------------------------------------------
// L0/L3 cross-check: the commit-side metadata retention window must cover
// exactly the range the reader can soft-replay. TraceMetaGuard.hh and
// trace_meta_guard.test.cc both defer to THIS test for the cross-check
// because it is the suite that links the real TraceReader sources.
//
// Guards commit e87d6b5db4 (256 -> 4096 widening): a guard narrower than
// HISTORY_CAPACITY wipes metadata that a squash anchored within the
// replayable window still needs; a wider one silently passes the runtime
// panic_if in initTraceMode, so equality is pinned here explicitly — the
// unit-test-side EXPECT_EQ(TRACE_META_GUARD, 4096) cannot detect
// HISTORY_CAPACITY drift, this one can.
// ---------------------------------------------------------------------------
TEST(TraceReaderCapacity, MetaGuardMatchesReaderHistoryCapacity)
{
    EXPECT_EQ(gem5::o3::TraceMetaGuard::TRACE_META_GUARD,
              gem5::o3::TraceReader::HISTORY_CAPACITY)
        << "TRACE_META_GUARD must equal HISTORY_CAPACITY: retention must "
           "cover exactly the soft-replayable range (see e87d6b5db4)";
}

TEST(TraceInstructionContainers, FixedAndSmallVecInlineAndOverflow)
{
    gem5::o3::TraceFixedVec<uint8_t, 4> regs;
    EXPECT_TRUE(regs.empty());
    for (uint8_t r = 1; r <= 6; ++r) {
        regs.push_back(r);
    }
    EXPECT_EQ(regs.size(), 4u);
    const std::vector<uint8_t> expected_regs = {1, 2, 3, 4};
    EXPECT_EQ(regs, expected_regs);
    EXPECT_EQ(expected_regs, regs);
    regs.clear();
    EXPECT_TRUE(regs.empty());

    gem5::o3::TraceSmallVec<uint64_t, 2> addrs;
    addrs.push_back(0x1000);
    addrs.push_back(0x2000);
    const std::vector<uint64_t> expected_inline = {0x1000, 0x2000};
    EXPECT_EQ(addrs, expected_inline);

    // Copy and move while inline.
    auto addrs_copy = addrs;
    EXPECT_EQ(addrs_copy, expected_inline);
    auto addrs_moved = std::move(addrs_copy);
    EXPECT_EQ(addrs_moved, expected_inline);
    EXPECT_TRUE(addrs_copy.empty());

    // Spill to overflow storage beyond InlineCap=2.
    addrs_moved.push_back(0x3000);
    addrs_moved.push_back(0x4000);
    const std::vector<uint64_t> expected_overflow = {
        0x1000, 0x2000, 0x3000, 0x4000
    };
    EXPECT_EQ(addrs_moved.size(), 4u);
    EXPECT_EQ(addrs_moved, expected_overflow);
    EXPECT_EQ(expected_overflow, addrs_moved);

    // Copy/assign from overflow, self-assign, move-assign, and reset via clear.
    gem5::o3::TraceSmallVec<uint64_t, 2> overflow_copy(addrs_moved);
    EXPECT_EQ(overflow_copy, expected_overflow);
    const auto &self_ref = overflow_copy;
    overflow_copy = self_ref;
    EXPECT_EQ(overflow_copy, expected_overflow);

    gem5::o3::TraceSmallVec<uint64_t, 2> overflow_moved;
    overflow_moved = std::move(overflow_copy);
    EXPECT_EQ(overflow_moved, expected_overflow);
    EXPECT_TRUE(overflow_copy.empty());

    overflow_moved = addrs;
    EXPECT_EQ(overflow_moved, expected_inline);
    addrs_moved.clear();
    EXPECT_TRUE(addrs_moved.empty());
    addrs_moved.push_back(0x5000);
    EXPECT_EQ(addrs_moved.size(), 1u);
    EXPECT_EQ(addrs_moved.front(), 0x5000u);
}

TEST(ChampSimTraceReaderTest,
     PreservesOddPCsAndVariableLengthX86Fallthrough)
{
    const std::string path =
        "champsim_reader_test_x86_odd_varlen.bin";
    TraceFileGuard guard(path);

    CSInstr taken_br = makeInstr(0x1018, /*is_branch*/true, /*taken*/true);
    markAsCondBranch(taken_br, /*taken*/true);

    const std::vector<CSInstr> insts = {
        makeInstr(0x1000),  // 3B -> 0x1003
        makeInstr(0x1003),  // 1B (odd PC) -> 0x1004
        makeInstr(0x1004),  // 5B -> 0x1009
        makeInstr(0x1009),  // 15B (odd PC) -> 0x1018
        taken_br,           // taken -> odd target 0x2005
        makeInstr(0x2005),  // odd PC, discontinuity -> 0x3005
        makeInstr(0x3005),  // tail marker
    };
    ASSERT_TRUE(writeTraceFile(path, insts));

    constexpr uint64_t kBase = 0x20000000ULL;
    constexpr uint64_t kSize = 0x10000ULL;
    ChampSimTraceReader reader(path, "unit.reader.x86_odd_varlen");
    reader.setAddressMapping(kBase, kSize, "linear", /*page_align*/true);
    ASSERT_TRUE(reader.init());

    auto exp_pc = [&](uint64_t raw_pc) {
        return mapLinear(raw_pc, kBase, kSize, /*page_align*/true);
    };

    const uint8_t expected_sizes[] = {3, 1, 5, 15};
    for (int i = 0; i < 4; ++i) {
        const auto rec = reader.getNextInstruction();
        ASSERT_TRUE(rec.isValid()) << "idx=" << i;
        EXPECT_EQ(rec.getPC(), exp_pc(insts[i].ip)) << "idx=" << i;
        EXPECT_EQ(rec.getInstSizeBytes(), expected_sizes[i])
            << "idx=" << i;
        EXPECT_FALSE(rec.isCtrlFlowChange()) << "idx=" << i;
    }

    const auto br = reader.getNextInstruction();
    ASSERT_TRUE(br.isValid());
    EXPECT_EQ(br.getPC(), exp_pc(0x1018));
    EXPECT_TRUE(br.getBranchTaken());
    EXPECT_TRUE(br.getHasBranchTarget());
    EXPECT_EQ(br.getBranchTarget(), exp_pc(0x2005));
    EXPECT_FALSE(br.isCtrlFlowChange());

    const auto disc = reader.getNextInstruction();
    ASSERT_TRUE(disc.isValid());
    EXPECT_EQ(disc.getPC(), exp_pc(0x2005));
    EXPECT_TRUE(disc.isCtrlFlowChange());
    EXPECT_TRUE(disc.getHasCtrlFlowTarget());
    EXPECT_EQ(disc.getCtrlFlowTarget(), exp_pc(0x3005));
}

TEST(ChampSimTraceReaderTest, InfersThreeByteFallthroughAcrossMappedWindow)
{
    const std::string path = "champsim_reader_test_mapped_fallthrough.bin";
    TraceFileGuard guard(path);
    ASSERT_TRUE(writeTraceFile(
        path, {makeInstr(0xeffe), makeInstr(0xf001), makeInstr(0xf002)}));

    ChampSimTraceReader reader(path, "unit.reader.mapped_fallthrough");
    reader.setAddressMapping(0x20000000, 0x10000, "linear", true);
    ASSERT_TRUE(reader.init());

    const auto first = reader.getNextInstruction();
    ASSERT_TRUE(first.isValid());
    EXPECT_EQ(first.getPC(), 0x2000effeu);
    EXPECT_EQ(first.getInstSizeBytes(), 3u);
    EXPECT_TRUE(first.hasMappedFallthrough());
    EXPECT_TRUE(first.isCtrlFlowChange());
    EXPECT_EQ(first.getCtrlFlowTarget(), 0x20000001u);

    const auto next = reader.getNextInstruction();
    ASSERT_TRUE(next.isValid());
    EXPECT_EQ(next.getPC(), first.getCtrlFlowTarget());
    EXPECT_EQ(next.getInstSizeBytes(), 1u);
    EXPECT_FALSE(next.isCtrlFlowChange());
}

TEST(CBP2025TraceReaderTest, StoreRecordSetsAddrSrcCountFromHasRegOffset)
{
    const std::string path = "cbp2025_reader_test_store_hro.bin";
    TraceFileGuard guard(path);

    std::ofstream ofs(path, std::ios::binary);
    ASSERT_TRUE(ofs.is_open());

    auto writeVal = [&](const auto &v) {
        ofs.write(reinterpret_cast<const char *>(&v), sizeof(v));
    };
    auto writeAlu = [&](uint64_t pc) {
        writeVal(pc);
        writeVal(uint8_t{0}); // ALU
        writeVal(uint8_t{0}); // numInRegs
        writeVal(uint8_t{0}); // numOutRegs
    };
    auto writeStore = [&](uint64_t pc, uint64_t eff_addr, uint8_t mem_size,
                          uint8_t base_upd, uint8_t has_reg_offset,
                          std::initializer_list<uint8_t> in_regs,
                          std::initializer_list<uint8_t> out_regs) {
        writeVal(pc);
        writeVal(uint8_t{2}); // STORE
        writeVal(eff_addr);
        writeVal(mem_size);
        writeVal(base_upd);
        writeVal(has_reg_offset);
        writeVal(static_cast<uint8_t>(in_regs.size()));
        for (uint8_t r : in_regs) writeVal(r);
        writeVal(static_cast<uint8_t>(out_regs.size()));
        for (uint8_t r : out_regs) writeVal(r);
        for (uint8_t r : out_regs) {
            writeVal(uint64_t{0});
            if (r >= 32 && r < 64) {
                writeVal(uint64_t{0});
            }
        }
    };

    writeAlu(0x80001000ULL);
    writeStore(0x80001004ULL, 0x800084e0ULL, 16, 1, 0, {31, 19, 30}, {31});
    writeStore(0x80001008ULL, 0x80008500ULL, 4, 0, 1, {3, 1, 5}, {});
    // Pad past validateTraceFile()'s minimum file size (sizeof(CBPInstr)).
    for (int i = 0; i < 16; ++i) {
        writeAlu(0x8000100cULL + static_cast<uint64_t>(i) * 4ULL);
    }
    ofs.close();
    ASSERT_TRUE(ofs.good());

    CBP2025TraceReader reader(path, "unit.cbp.reader.store_hro");
    ASSERT_TRUE(reader.init());

    const auto alu = reader.getNextInstruction();
    ASSERT_TRUE(alu.isValid());
    EXPECT_EQ(alu.getStoreAddrSrcCount(), 0u);

    const auto stp = reader.getNextInstruction();
    ASSERT_TRUE(stp.isValid());
    EXPECT_TRUE(stp.getStore());
    EXPECT_EQ(stp.getStoreAddrSrcCount(), 1u);
    ASSERT_EQ(stp.getMemSizes().size(), 1u);
    EXPECT_EQ(stp.getMemSizes()[0], 16u);
    ASSERT_EQ(stp.getRawSrcRegs().size(), 3u);
    ASSERT_EQ(stp.getRawDstRegs().size(), 1u);

    const auto indexed = reader.getNextInstruction();
    ASSERT_TRUE(indexed.isValid());
    EXPECT_TRUE(indexed.getStore());
    EXPECT_EQ(indexed.getStoreAddrSrcCount(), 2u);
    ASSERT_EQ(indexed.getMemSizes().size(), 1u);
    EXPECT_EQ(indexed.getMemSizes()[0], 4u);
    ASSERT_EQ(indexed.getRawSrcRegs().size(), 3u);
}
