#include "cpu/o3/oracle_lvp.hh"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <cstring>

#include "arch/riscv/insts/fusion.hh"
#include "arch/riscv/insts/standard.hh"
#include "cpu/o3/constant_window_sampler.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/load_pattern_sampler.hh"
#include "cpu/o3/stride_window_sampler.hh"
#include "cpu/o3/successor_sampler.hh"
#include "cpu/valuepred/ideal_constant_lvp.hh"
#include "sim/system.hh"

namespace gem5::o3
{

namespace
{

constexpr Addr RamBase = 0x80000000;

bool
isScalarLoad(const DynInstPtr &inst)
{
    if (!inst->canLVP() || inst->isAtomic() || inst->isHInst() ||
        inst->isDataPrefetch() || inst->numDestRegs() != 1 ||
        inst->staticInst->operWid() < 8 || !inst->numSrcRegs())
        return false;
    const auto &dest = inst->destRegIdx(0);
    return (dest.isIntReg() || dest.isFloatReg()) && dest.index() < 32;
}

bool
readsCounter(const DynInstPtr &inst)
{
    if (!inst->numDestRegs() || inst->destRegIdx(0).isZeroReg())
        return false;
    const auto *csr = dynamic_cast<const RiscvISA::CSROp *>(
        inst->staticInst.get());
    if (!csr)
        return false;
    const uint32_t bits = csr->machInst.instBits;
    return std::find(skipCSRs.begin(), skipCSRs.end(), bits & 0xfff00073) !=
        skipCSRs.end();
}

} // anonymous namespace

class OracleNemu final : public NemuProxy
{
  public:
    using NemuProxy::NemuProxy;

    void flushMmu()
    {
        auto flush = reinterpret_cast<void (*)()>(
            dlsym(handle, "isa_mmu_tlb_flush"));
        fatal_if(!flush, "OracleLVP requires a NEMU REF with isa_mmu_tlb_flush");
        flush();
    }

    void copyMemory(RefProxy &ref)
    {
        // The initial COW root no longer includes all committed stores.
        // Copy changed pages in either direction of change, including zeroes.
        std::array<uint8_t, 4096> bytes;
        fatal_if(!refGetPmem || !refGetPmem(),
                 "OracleLVP requires a NEMU REF exporting get_pmem");
        auto *memory = refGetPmem();
        for (size_t i = 0; i < pmemSize; i += bytes.size()) {
            ref.memcpy(RamBase + i, bytes.data(), bytes.size(), DIFFTEST_TO_DUT);
            if (std::memcmp(memory + i, bytes.data(), bytes.size()) != 0)
                std::memcpy(memory + i, bytes.data(), bytes.size());
        }
    }
};

OracleLVP::OracleLVP(const Params &p)
    : VPUnit(p), source(p.periodSource), passThrough(p.passThrough),
      sampleOnly(p.sample),
      lastValueOnly(p.classes == "last_value"),
      oracleStats(this)
{
    fatal_if(passThrough && !source, "Shadow control needs a real predictor");
    fatal_if(source && (sampleOnly || !p.classes.empty()),
             "Periodic filtering cannot be mixed with Oracle classes or sampling");
    fatal_if(sampleOnly && !p.classes.empty(), "Sampling cannot issue Oracle values");
    if (p.classes == "perfect_stride" || p.classes == "perfect_context" ||
        p.classes == "context_change" || p.classes == "period_pattern" ||
        p.classes == "period_perfect" || p.classes == "period_change") {
        fatal_if(!p.windowPCs.empty() || !p.pcWindows.empty(),
                 "Successor prediction does not use PC maps");
        auto model = std::make_unique<SuccessorSampler>(
            p.classes, p.windowSize, p.pcWindowWarmup, p.periodMatches);
        successor = model.get();
        sampler = std::move(model);
    } else if (p.classes == "constant_stride") {
        sampler = std::make_unique<StrideWindowSampler>(
            p.windowSize, p.pcWindowWarmup, p.windowPCs, p.pcWindows);
    } else if (p.classes == "selective_constant") {
        sampler = std::make_unique<ConstantWindowSampler>(
            p.windowSize, p.windowPCs, p.pcWindows, p.pcWindowWarmup);
    } else {
        fatal_if(!p.windowPCs.empty() || !p.pcWindows.empty() || p.pcWindowWarmup,
                 "PC windows require selective_constant");
        if (sampleOnly || (!p.classes.empty() && !lastValueOnly))
            sampler = std::make_unique<LoadPatternSampler>(
                p.windowSize, p.patternThreshold, p.classes);
    }
    oracleStats.eligibleCoverage = stats.VPcorrected / oracleStats.eligibleLoads;
    fatal_if(numThreads != 1, "OracleLVP requires a single hart");
}

OracleLVP::~OracleLVP() = default;

valuepred::VPPredictionCandidate
OracleLVP::predict(const valuepred::VPPredictRequest &request)
{
    if (!source)
        return {};
    auto candidate = source->predict(request);
    if (!passThrough && source->isPeriod(candidate.record.get())) {
        // Default to abstaining on wrong paths, MMIO and excluded loads.
        candidate.result.speculative = false;
        candidate.record->offeredPrediction = false;
    }
    return candidate;
}

void
OracleLVP::squash(ThreadID tid, uint64_t seq)
{
    if (source)
        source->squash(tid, seq);
}

void
OracleLVP::preDumpStats()
{
    VPUnit::preDumpStats();
    if (sampler)
        sampler->dump();
}

void
OracleLVP::resetStats()
{
    VPUnit::resetStats();
    if (sampler)
        sampler->reset();
}

void
OracleLVP::synchronize(CPU &cpu)
{
    auto [enabled, states] = cpu.getDiffAllStates();
    fatal_if(!enabled || cpu.isTraceMode() || cpu.system->multiContextDifftest() ||
             states.size() != 1 ||
             !dynamic_cast<NemuProxy *>(states[0]->proxy),
             "OracleLVP requires single-hart NEMU DiffTest without load fusion");
    auto &state = *states[0];
    auto &ref = *state.proxy;
    if (!shadow) {
        const bool dedup = cpu.system->enabledMemDedup();
        shadow = std::make_unique<OracleNemu>(
            0, cpu.params().difftest_ref_so.c_str(), false, dedup, false);
        fatal_if(!pmemSize || pmemSize % 4096 || pmemSize > (8ULL << 30) ||
                 (dedup && pmemSize != (8ULL << 30)),
                 "OracleLVP requires a page-aligned normal NEMU RAM window "
                 "(8 GiB for normal-dedup)");
        if (dedup) {
            shadow->attachBackedMemory(cpu.system->createCopyOnWriteBranch(),
                                       pmemSize);
        } else {
            shadow->memcpy_init(RamBase, pmemStart, pmemSize, DIFFTEST_TO_REF);
        }
        DynamicConfig config{true, false};
        shadow->update_config(&config);
        syncMemory = state.hasCommit;
    }
    if (syncMemory) {
        shadow->copyMemory(ref);
        ++oracleStats.memorySyncs;
    }

    std::array<uint64_t, 4096> csrs;
    ref.csrcpy(csrs.data(), DIFFTEST_TO_DUT);
    shadow->csrcpy(csrs.data(), DIFFTEST_TO_REF);
    if (state.hasCommit) {
        ref.regcpy(&regs, DIFFTEST_TO_DUT);
    } else {
        // Match BaseCPU::difftestStep before even the first load retires.
        cpu.readGem5Regs(0);
        regs = state.gem5RegFile;
        regs.pc = RamBase;
    }
    shadow->regcpy(&regs, DIFFTEST_TO_REF);
    SyncState sync{};
    ref.uarchstatus_cpy(&sync, DIFFTEST_TO_DUT);
    shadow->uarchstatus_cpy(&sync, DIFFTEST_TO_REF);
    shadow->flushMmu();
    syncMemory = syncRegs = false;
    ++oracleStats.regSyncs;
}

// Classify MMIO before executing a scalar memory operation. NEMU itself
// checks permissions, faults and the value, including FP NaN boxing.
bool
OracleLVP::inRam(Addr va) const
{
    const auto physical = [](Addr addr) {
        return addr >= RamBase && addr - RamBase < pmemSize;
    };
    if (regs.v)
        return false;
    unsigned priv = regs.mode;
    if (priv == 3 && (regs.mstatus & (1ULL << 17)))
        priv = (regs.mstatus >> 11) & 3;
    const unsigned mode = regs.satp >> 60;
    if (priv == 3 || !mode)
        return physical(va);
    const int levels = mode == 8 ? 3 : mode == 9 ? 4 : 0;
    constexpr Addr PpnMask = (1ULL << 44) - 1;
    Addr base = (regs.satp & PpnMask) << 12;
    for (int level = levels - 1; level >= 0; --level) {
        const unsigned shift = 12 + 9 * level;
        const Addr addr = base + ((va >> shift) & 511) * 8;
        if (!physical(addr))
            return false;
        uint64_t pte;
        shadow->memcpy(addr, &pte, sizeof(pte), DIFFTEST_TO_DUT);
        if (!(pte & 1) || (!(pte & 2) && (pte & 4)))
            return false;
        base = ((pte >> 10) & PpnMask) << 12;
        if (pte & 10)
            return physical(base | (va & ((1ULL << shift) - 1)));
    }
    return false;
}

void
OracleLVP::step(const DynInstPtr &inst, InstSeqNum seq)
{
    if (diverged || serializing)
        return;
    const Addr pc = inst->getPC();
    if (pc != (bound < trace.size() ? trace[bound].pc : regs.pc)) {
        // Do not match a coincidental PC on a reconverging wrong path.
        diverged = seq;
        return;
    }

    if (bound == trace.size()) {
        bool external = readsCounter(inst);
        if ((inst->isLoad() || inst->isStore()) && !inst->isVector() &&
            !inst->isMicroop() && inst->numSrcRegs() &&
            inst->staticInst->operWid() >= 8) {
            const auto &src = inst->srcRegIdx(0);
            fatal_if(!src.isZeroReg() && (!src.isIntReg() || src.index() >= 32),
                     "OracleLVP invalid address base at PC %#lx", pc);
            const Addr base = src.isZeroReg() ? 0 : regs.gpr[src.index()]._64;
            const Addr va = base + inst->staticInst->getImm();
            const Addr last = va + inst->staticInst->operWid() / 8 - 1;
            external |= !inRam(va) ||
                        ((va >> 12) != (last >> 12) && !inRam(last));
        }
        if (external) {
            // The normal REF imports the actual MMIO/counter result from
            // gem5. Do not speculate across it or guess the next address.
            serializing = seq;
            ++oracleStats.barriers;
            return;
        }
        shadow->exec(1);
        shadow->regcpy(&regs, DIFFTEST_TO_DUT);
        ++oracleStats.steps;
        auto &entry = trace.emplace_back(Step{pc, seq});
        if (isScalarLoad(inst) && regs.pc == pc + inst->getInstBytes()) {
            const auto &dest = inst->destRegIdx(0);
            entry.value = dest.isFloatReg() ? regs.fpr[dest.index()]._64 :
                                              regs.gpr[dest.index()]._64;
            entry.predicted = true;
        }
    } else {
        ++oracleStats.replayed;
    }
    auto &entry = trace[bound++];
    entry.seq = seq;
    if (entry.predicted) {
        fatal_if(!isScalarLoad(inst), "OracleLVP replay changed at PC %#lx", pc);
        if (source) {
            auto *record = inst->vpRecord.get();
            if (!passThrough && source->isPeriod(record) &&
                record->predictedValue == entry.value) {
                inst->vpResult.speculative = true;
                record->offeredPrediction = true;
                ++oracleStats.issued;
            }
            return;
        }
        // Perfect confidence only: reject cold or incorrect last-value
        // candidates. Check again on replay against current committed state.
        if (lastValueOnly) {
            auto last = lastCommitted.find(pc);
            if (last == lastCommitted.end() || last->second != entry.value)
                return;
        }
        if (successor)
            successor->bind(pc, inst->vpRecord.get(), entry.value);
        if (sampler && !sampler->selected(inst->vpRecord.get()))
            return;
        if (!sampler)
            inst->vpRecord = std::make_unique<OracleRecord>();
        inst->vpResult = {true, entry.value};
        inst->vpRecord->offeredPrediction = true;
        inst->vpRecord->predictedValue = entry.value;
        ++oracleStats.issued;
    }
}

void
OracleLVP::observe(CPU &cpu, const DynInstPtr &inst)
{
    if (sampler && isScalarLoad(inst))
        inst->vpRecord = sampler->snapshot(inst->getPC());
    if (sampleOnly)
        return;
    if (inst->notAnInst() || (inst->isMicroop() && !inst->isFirstMicroop()))
        return;
    if (!shadow || syncRegs)
        synchronize(cpu);
    if (inst->isFusion()) {
        const auto &pair = static_cast<const RiscvISA::FusionInst &>(
            *inst->staticInst);
        step(pair.firstInst(), inst->seqNum);
        step(pair.secondInst(), inst->seqNum);
    } else {
        step(inst, inst->seqNum);
    }
    if (diverged && inst->canLVP())
        ++oracleStats.wrongPathLoads;
}

void
OracleLVP::rewind(InstSeqNum through, bool reset)
{
    if (sampleOnly)
        return;
    if (reset) {
        if (successor)
            successor->clearPending();
        trace.clear();
        bound = diverged = serializing = 0;
        syncRegs = syncMemory = true;
        return;
    }
    while (bound && trace[bound - 1].seq > through) {
        --bound;
        if (successor && trace[bound].predicted)
            successor->release(trace[bound].pc);
    }
    if (diverged > through)
        diverged = 0;
    if (serializing > through)
        serializing = 0;
}

void
OracleLVP::commitInstruction(const valuepred::VPCommitInfo &info)
{
    fatal_if(diverged && info.seqNo >= diverged,
             "OracleLVP lost the architectural path at sn=%llu", diverged);
    while (bound && trace.front().seq <= info.seqNo) {
        if (successor && trace.front().predicted)
            successor->release(trace.front().pc);
        trace.pop_front();
        --bound;
    }
    if (serializing == info.seqNo) {
        serializing = 0;
        syncRegs = true;
    }
}

void
OracleLVP::valueAvailable(const valuepred::VPValueAvailableInfo &info,
                          valuepred::VPPredictionRecord *base)
{
    if (source || !base->offeredPrediction)
        return;
    auto &record = static_cast<OracleRecord &>(*base);
    record.verified = info.actualValue == record.predictedValue;
    if (!record.verified)
        ++oracleStats.transientMismatches;
}

void
OracleLVP::checkCoverage(const DynInstPtr &inst)
{
    // Use the executed access type independently of the shadow page walk.
    if (inst->strictlyOrdered())
        ++oracleStats.mmioLoads;
    else if (!isScalarLoad(inst))
        ++oracleStats.unsupportedLoads;
    else {
        ++oracleStats.eligibleLoads;
        if (lastValueOnly) {
            lastCommitted[inst->getPC()] = inst->actualValue;
            return;
        }
        if (sampler) {
            fatal_if(inst->vpApplied != sampler->selected(inst->vpRecord.get()),
                     "OracleLVP pattern selection mismatch at PC %#lx", inst->getPC());
            sampler->commit(inst->getPC(), inst->actualValue,
                            inst->vpRecord.get());
            return;
        }
        fatal_if(!inst->vpApplied,
                 "OracleLVP missed load at PC %#lx sn=%llu PA=%#lx",
                 inst->getPC(), inst->seqNum, inst->physEffAddr);
        return;
    }
    fatal_if(inst->vpApplied, "OracleLVP predicted excluded load at PC %#lx",
             inst->getPC());
}

void
OracleLVP::update(const valuepred::VPUpdateInfo &info,
                  const valuepred::VPPredictionRecord *record,
                  const valuepred::VPFeedback &feedback)
{
    if (source) {
        fatal_if(!passThrough && source->isPeriod(record) && feedback.applied &&
                 (info.isMisprediction || info.actualValue != feedback.predictedValue),
                 "Filtered period mismatch at PC %#lx", info.pc);
        source->update(info, record, feedback);
        return;
    }
    fatal_if(feedback.offeredPrediction != feedback.applied,
             "OracleLVP lost a prediction at PC %#lx sn=%llu",
             info.pc, info.seqNo);
    if (!feedback.applied)
        return;
    fatal_if(!record || !static_cast<const OracleRecord *>(record)->verified ||
             info.isMisprediction ||
             info.actualValue != feedback.predictedValue,
             "OracleLVP mismatch at PC %#lx sn=%llu predicted=%#lx actual=%#lx",
             info.pc, info.seqNo, feedback.predictedValue, info.actualValue);
}

OracleLVP::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(steps, statistics::units::Count::get(), "Private NEMU steps"),
      ADD_STAT(replayed, statistics::units::Count::get(), "Reused NEMU steps"),
      ADD_STAT(wrongPathLoads, statistics::units::Count::get(),
               "Loads skipped after divergence from NEMU"),
      ADD_STAT(barriers, statistics::units::Count::get(),
               "External input serialization events"),
      ADD_STAT(regSyncs, statistics::units::Count::get(),
               "Initial and recovery register snapshots"),
      ADD_STAT(memorySyncs, statistics::units::Count::get(),
               "Private memory repairs from committed REF"),
      ADD_STAT(issued, statistics::units::Count::get(),
               "Predictions supplied at rename including squashed instances"),
      ADD_STAT(transientMismatches, statistics::units::Count::get(),
               "Speculative differences at writeback, fatal if retired"),
      ADD_STAT(eligibleLoads, statistics::units::Count::get(),
               "Retired scalar loads with a usable destination in normal RAM"),
      ADD_STAT(mmioLoads, statistics::units::Count::get(),
               "Retired strictly ordered loads skipped by DiffTest"),
      ADD_STAT(unsupportedLoads, statistics::units::Count::get(),
               "Other retired VP loads without a supported destination"),
      ADD_STAT(eligibleCoverage, statistics::units::Ratio::get(),
               "Fraction of eligible retired loads predicted correctly")
{}

} // namespace gem5::o3
