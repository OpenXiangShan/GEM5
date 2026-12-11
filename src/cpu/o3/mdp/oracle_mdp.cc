#include "cpu/o3/mdp/oracle_mdp.hh"

#include <dlfcn.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>

#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/issue_queue.hh"
#include "cpu/o3/lsq_unit.hh"
#include "params/BaseO3CPU.hh"

namespace gem5::o3
{

namespace
{

bool
oracleOverlap(uint64_t a, unsigned an, uint64_t b, unsigned bn)
{
    return an && bn && (a <= b ? b - a < an : a - b < bn);
}

bool
oracleCovers(uint64_t store, unsigned sn, uint64_t load, unsigned ln)
{
    return ln && store <= load && load - store <= sn &&
        ln <= sn - (load - store);
}

uint64_t
oracleLoadValue(uint64_t data, unsigned bytes, bool unsignedLoad, bool fp)
{
    if (bytes == 8)
        return data;
    const unsigned bits = bytes * 8;
    const uint64_t mask = (uint64_t(1) << bits) - 1;
    data &= mask;
    if (fp || (!unsignedLoad && (data & (uint64_t(1) << (bits - 1)))))
        data |= ~mask;
    return data;
}

} // anonymous namespace

class OracleNemu final : public NemuProxy
{
  public:
    using NemuProxy::NemuProxy;
    void flushMmu()
    {
        auto flush = reinterpret_cast<void (*)()>(dlsym(handle, "isa_mmu_tlb_flush"));
        flush(); // Exported by the pinned normal-dedup REF.
    }
};

OracleMDP::OracleMDP(const Params &p)
    : VPUnit(p), mode(p.mode), oracleStats(this)
{
    fatal_if(numThreads != 1, "OracleMDP requires a single hart");
}

OracleMDP::~OracleMDP()
{
    if (privateMemory)
        munmap(privateMemory, pmemSize);
}

bool
OracleMDP::initialize(CPU *owner)
{
    cpu = owner;
    auto [enabled, states] = cpu->getDiffAllStates();
    fatal_if(!enabled, "OracleMDP requires the normal DiffTest reference");
    if (states.empty() || !states[0] || !states[0]->hasCommit)
        return false;
    auto *ref = states[0]->proxy;
    if (!shadow) {
        shadow = std::make_unique<OracleNemu>(0,
            cpu->params().difftest_ref_so.c_str(), false, true, false);
        privateMemory = mmap(nullptr, pmemSize, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        fatal_if(privateMemory == MAP_FAILED, "Oracle private mmap failed");
    } else {
        // Discard old private pages, never the main REF's memory image.
        madvise(privateMemory, pmemSize, MADV_DONTNEED);
        ++oracleStats.resyncs;
    }
    // The main REF is read only. Never attach the shared root to the oracle:
    // it need not equal the REF's current private store image.
    constexpr size_t Page = 4096;
    uint8_t bytes[Page];
    const uint8_t zero[Page]{};
    for (size_t i = 0; i < pmemSize; i += Page) {
        ref->memcpy(0x80000000ULL + i, bytes, Page, DIFFTEST_TO_DUT);
        if (std::memcmp(bytes, zero, Page))
            std::memcpy(static_cast<uint8_t *>(privateMemory) + i, bytes, Page);
    }
    shadow->attachBackedMemory(privateMemory, pmemSize);
    std::array<uint64_t, 4096> csrs;
    ref->csrcpy(csrs.data(), DIFFTEST_TO_DUT);
    ref->regcpy(&regs, DIFFTEST_TO_DUT);
    shadow->csrcpy(csrs.data(), DIFFTEST_TO_REF);
    shadow->regcpy(&regs, DIFFTEST_TO_REF);
    shadow->flushMmu();
    SyncState sync{};
    ref->uarchstatus_cpy(&sync, DIFFTEST_TO_DUT);
    shadow->uarchstatus_cpy(&sync, DIFFTEST_TO_REF);
    DynamicConfig config{true, false};
    shadow->update_config(&config);
    ++oracleStats.privateSnapshots;
    trace.clear();
    positions.clear();
    cursor = traceBase = 0;
    suspended = needsResync = false;
    return true;
}

bool
OracleMDP::translate(Addr va, const riscv64_CPU_regfile &state, Addr &pa)
{
    if (state.v)
        return false;
    unsigned privilege = state.mode;
    if (privilege == 3 && (state.mstatus & (1ULL << 17)))
        privilege = (state.mstatus >> 11) & 3;
    const unsigned mode = state.satp >> 60;
    if (privilege == 3 || !mode) {
        pa = va;
    } else {
        const unsigned levels = mode == 8 ? 3 : mode == 9 ? 4 : 0;
        if (!levels)
            return false;
        const unsigned vaBits = 12 + levels * 9;
        if (static_cast<int64_t>(va << (64 - vaBits)) >> (64 - vaBits) !=
            static_cast<int64_t>(va))
            return false;
        Addr table = (state.satp & ((1ULL << 44) - 1)) << 12;
        bool leaf = false;
        for (int level = levels - 1; level >= 0; --level) {
            const Addr pteAddr = table + ((va >> (12 + 9 * level)) & 511) * 8;
            if (pteAddr < 0x80000000ULL || pteAddr + 8 > 0x80000000ULL + pmemSize)
                return false;
            uint64_t pte;
            shadow->memcpy(pteAddr, &pte, 8, DIFFTEST_TO_DUT);
            if (!(pte & 1) || (!(pte & 2) && (pte & 4)))
                return false;
            table = ((pte >> 10) & ((1ULL << 44) - 1)) << 12;
            if (pte & 10) {
                const Addr mask = (1ULL << (12 + 9 * level)) - 1;
                if (table & mask)
                    return false;
                pa = table | (va & mask);
                leaf = true;
                break;
            }
        }
        if (!leaf)
            return false;
    }
    return pa >= 0x80000000ULL && pa < 0x80000000ULL + pmemSize;
}

void
OracleMDP::annotate(const DynInstPtr &inst, CPU *owner)
{
    if (inst->isMicroop() && !inst->isFirstMicroop())
        return;
    if (inst->isLoad())
        ++oracleStats.addressLoads;
    if (!shadow || needsResync) {
        if (!initialize(owner))
            return;
        // Advance through the live frontend/ROB prefix. Existing records may
        // already have affected scheduling or consumers and must be retained.
        for (const auto &older : cpu->instList)
            if (!older->isCommitted() && !older->isSquashed())
                attach(older);
    } else {
        attach(inst);
    }
    if (inst->isLoad()) {
        auto *record = dynamic_cast<Record *>(inst->vpRecord.get());
        if (record && record->known)
            ++oracleStats.knownAddressLoads;
        else if (suspended)
            ++oracleStats.wrongPathLoads;
    }
}

void
OracleMDP::attach(const DynInstPtr &inst)
{
    if (inst->isMicroop() && !inst->isFirstMicroop())
        return;
    if (suspended)
        return;
    const Addr expected = cursor < traceBase + trace.size() ?
        trace[cursor - traceBase].pc : regs.pc;
    if (inst->getPC() != expected) {
        suspended = true;
        return;
    }
    if (cursor == traceBase + trace.size()) {
        Trace t;
        t.pc = regs.pc;
        const auto before = regs;
        shadow->exec(1);
        if (inst->isFusion())
            shadow->exec(1);
        shadow->regcpy(&regs, DIFFTEST_TO_DUT);
        const bool memory = inst->isLoad() || inst->isStore();
        t.load = inst->isLoad();
        if (memory && !inst->isVector() && !inst->isAtomic() &&
            inst->numSrcRegs()) {
            const auto base = inst->staticInst->srcRegIdx(0);
            if (base.isIntReg()) {
                t.vaddr = before.gpr[base.index()]._64 + inst->staticInst->getImm();
                t.translated = translate(t.vaddr, before, t.address);
            }
        }
        trace.push_back(t);
    }
    const auto &t = trace[cursor - traceBase];
    positions[inst->seqNum] = ++cursor;
    if ((inst->isLoad() || inst->isStore()) && !inst->vpRecord) {
        auto record = std::make_unique<Record>();
        record->bytes = inst->staticInst->operWid() / 8;
        record->address = t.address;
        record->known = t.translated && t.load == inst->isLoad() &&
            !inst->isVector() && !inst->isAtomic() &&
            !inst->isStoreConditional() && !inst->isLoadReserved() &&
            record->bytes && record->bytes <= 8 &&
            (t.vaddr & 4095) + record->bytes <= 4096;
        inst->vpRecord = std::move(record);
    }
    // Retain every uncommitted binding and all future trace records, so a
    // squash rewinds the cursor without rewinding REF or mutating its memory.
    const auto oldest = cpu->getOldestInFlightSeqNum();
    while (!positions.empty() && positions.begin()->first < oldest) {
        const auto keep = positions.begin()->second;
        while (traceBase < keep && !trace.empty()) {
            trace.pop_front();
            ++traceBase;
        }
        positions.erase(positions.begin());
    }
}

void
OracleMDP::squash(ThreadID, uint64_t seq)
{
    auto first = positions.upper_bound(seq);
    if (first != positions.end()) {
        cursor = first == positions.begin() ? traceBase : std::prev(first)->second;
        positions.erase(first, positions.end());
    }
    suspended = false;
}

void
OracleMDP::tick(LSQUnit &lsq)
{
    if (mode != MDPOracleMode::oracle_smb)
        return;
    auto &storeQueue = lsq.storeQueue;
    auto *iewStage = lsq.iewStage;
    for (auto &entry : lsq.loadQueue) {
        const auto &inst = entry.instruction();
        if (!inst || inst->isSquashed() || inst->isExecuted())
            continue;
        auto *record = dynamic_cast<Record *>(inst->vpRecord.get());
        if (!record || !record->producer)
            continue;
        const auto &producer = record->producer;
        if (inst->vpApplied || !record->fullCover)
            continue;
        if (producer->isSquashed() ||
            size_t(producer->sqIdx) < storeQueue.head() ||
            size_t(producer->sqIdx) >= storeQueue.end().idx())
            continue;
        auto store = storeQueue.getIterator(producer->sqIdx);
        auto *stRecord = dynamic_cast<Record *>(producer->vpRecord.get());
        const auto &source = stRecord->dataSource;
        const bool prfReady = !producer->isCommitted() && source.PhyReg() &&
            iewStage->getScheduler()->regValueReady(source.PhyReg());
        if (!prfReady && !store->dataReady())
            continue;
        const std::string op = inst->staticInst->getName();
        const bool supported = op == "lb" || op == "lbu" || op == "lh" ||
            op == "lhu" || op == "lw" || op == "lwu" || op == "ld" ||
            op == "flw" || op == "fld" || op == "c_lw" || op == "c_ld" ||
            op == "c_lwsp" || op == "c_ldsp" || op == "c_fld" || op == "c_fldsp";
        if (!supported || inst->numDestRegs() != 1 || !inst->vpSupported)
            continue;
        const unsigned offset = record->address - stRecord->address;
        uint64_t data = 0;
        if (prfReady)
            data = cpu->getReg(source) >> (8 * offset);
        else
            std::memcpy(&data, store->data() + offset, record->bytes);
        record->predictedValue = oracleLoadValue(data, record->bytes,
            op == "lbu" || op == "lhu" || op == "lwu", inst->destRegIdx(0).isFloatReg());
        record->offeredPrediction = record->valueReady = true;
        if (iewStage->tryLateValuePrediction(inst)) {
            record->appliedCycle = uint64_t(cpu->curCycle());
            ++oracleStats.bypasses;
            if (prfReady)
                ++oracleStats.registerBypasses;
            else
                ++oracleStats.sqBypasses;
            if (!inst->effAddrValid() || !store->addrReady())
                ++oracleStats.preAddressBypasses;
        }
    }
}

void
OracleMDP::adjustPrediction(const DynInstPtr &inst, bool loadBarrier,
                            std::vector<InstSeqNum> &producingStores,
                            bool &strictWait, bool &predicted)
{
    if (!inst->vpRecord)
        inst->vpRecord = std::make_unique<Record>();
    auto *record = dynamic_cast<Record *>(inst->vpRecord.get());
    record->nativeStores = producingStores;
    const auto truth = relation(inst, true);
    if (!producingStores.empty()) {
        ++oracleStats.ssPredictions;
        if (!truth.known)
            ++oracleStats.ssUnknown;
        else if (truth.producer)
            ++oracleStats.ssTrue;
        else
            ++oracleStats.ssFalse;
    }
    // Barriers retain their native semantics in every mode.
    if (!loadBarrier) {
        if (mode == MDPOracleMode::no_mdp) {
            if (!producingStores.empty())
                ++oracleStats.disabledPredictions;
            producingStores.clear();
            strictWait = false;
        } else if (truth.known) {
            if (mode == MDPOracleMode::ss_oracle_filter) {
                if (!truth.producer && !producingStores.empty()) {
                    ++oracleStats.suppressed;
                    producingStores.clear();
                    strictWait = false;
                }
            } else {
                producingStores.clear();
                strictWait = false;
                if (truth.producer) {
                    producingStores.push_back(truth.producer->seqNum);
                    ++oracleStats.exactWaits;
                    record->producer = truth.producer;
                    record->fullCover = truth.fullCover;
                }
                predicted = true;
            }
        }
    }
}

void
OracleMDP::insertStore(const DynInstPtr &store_inst)
{
    if (mode == MDPOracleMode::oracle_smb &&
        store_inst->numSrcRegs() == 2 && !store_inst->isVector() &&
        !store_inst->isAtomic() && !store_inst->isStoreConditional()) {
        if (auto *record = dynamic_cast<Record *>(store_inst->vpRecord.get()))
            record->dataSource = store_inst->extRenamedSrcIdx(1);
    }
}

void
OracleMDP::prepareLoad(const DynInstPtr &load_inst, bool normalLoad)
{
    validateAddress(load_inst);
    if (mode == MDPOracleMode::ss_oracle_filter && normalLoad) {
        auto *record = dynamic_cast<Record *>(load_inst->vpRecord.get());
        if (record && !record->nativeStores.empty()) {
            auto &storeQueue = *load_inst->sqIt._cq;
            bool wouldBlock = false;
            for (auto &store : storeQueue) {
                if (store.valid() && !store.addrReady() &&
                    std::find(record->nativeStores.begin(), record->nativeStores.end(),
                              store.instruction()->seqNum) != record->nativeStores.end())
                    wouldBlock = true;
            }
            const auto truth = relation(load_inst);
            if (wouldBlock) {
                ++oracleStats.ssBlocks;
                if (!truth.known)
                    ++oracleStats.ssUnknownBlocks;
                else if (truth.producer)
                    ++oracleStats.ssTrueBlocks;
                else
                    ++oracleStats.ssFalseBlocks;
            }
            if (truth.known && !truth.producer) {
                load_inst->mdpProducingStores.clear();
                load_inst->mdpPredStrictWait = false;
            }
        }
    }
}

void
OracleMDP::notifyViolation(const DynInstPtr &ld_inst,
                           const DynInstPtr &inst)
{
    ++oracleStats.rawViolations;
    const auto *ld = dynamic_cast<const Record *>(ld_inst->vpRecord.get());
    const auto *st = dynamic_cast<const Record *>(inst->vpRecord.get());
    if (ld && st && ld->dependencyKnown && st->known &&
        ld->address == ld_inst->physEffAddr &&
        st->address == inst->physEffAddr)
        ++oracleStats.knownRawViolations;
    else
        ++oracleStats.uncoveredRawViolations;
}

OracleMDP::Relation
OracleMDP::relation(const DynInstPtr &load, bool count)
{
    Relation result;
    auto *ld = dynamic_cast<Record *>(load->vpRecord.get());
    result.known = ld && ld->known;
    if (result.known) {
        for (auto st = load->sqIt._cq->begin();
             st != load->sqIt._cq->end() && st.idx() < load->sqIt.idx(); ++st) {
            if (!st->valid() || !st->instruction())
                continue;
            const auto &inst = st->instruction();
            if (inst->seqNum >= load->seqNum || inst->isSquashed())
                continue;
            auto *record = dynamic_cast<Record *>(inst->vpRecord.get());
            if (!record || !record->known) {
                result.known = false;
                continue;
            }
            if (oracleOverlap(record->address, record->bytes,
                              ld->address, ld->bytes)) {
                result.producer = inst;
                result.fullCover = oracleCovers(record->address, record->bytes,
                                               ld->address, ld->bytes);
            }
        }
    }
    if (count) {
        ++oracleStats.queries;
        if (ld) {
            ld->dependencyKnown = result.known;
            ld->hadRaw = result.known && result.producer;
        }
        if (!result.known) {
            ++oracleStats.unknown;
            if (!ld || !ld->known)
                ++oracleStats.unknownLoadAddress;
            else
                ++oracleStats.unknownOlderStoreAddress;
        } else {
            ++oracleStats.known;
            if (result.producer)
                ++oracleStats.raw;
            else
                ++oracleStats.noRaw;
        }
    }
    return result;
}

valuepred::VPPredictionCandidate
OracleMDP::latePredict(const valuepred::VPLatePredictRequest &, valuepred::VPPredictionRecord *base)
{
    auto *record = dynamic_cast<Record *>(base);
    valuepred::VPPredictionCandidate result;
    if (mode == MDPOracleMode::oracle_smb && record && record->valueReady)
        result.result = {true, record->predictedValue};
    return result;
}

void
OracleMDP::validateAddress(const DynInstPtr &inst, bool committed)
{
    auto *record = dynamic_cast<Record *>(inst->vpRecord.get());
    if (!record || !record->known || inst->getFault() != NoFault)
        return;
    if (inst->effAddrValid() && inst->physEffAddr != record->address) {
        if (!record->addressMismatchCounted) {
            ++oracleStats.addressMismatches;
            record->addressMismatchCounted = true;
        }
        // A correct-path PC may still have transiently wrong operands after
        // an older speculative load. Only retirement establishes the address.
        fatal_if(committed,
            "Committed oracle address diverged at PC %#lx: oracle %#lx actual %#lx",
            inst->getPC(), record->address, inst->physEffAddr);
    }
}

void
OracleMDP::retire(const DynInstPtr &inst)
{
    validateAddress(inst, true);
    if (shadow && (!inst->isMicroop() || inst->isFirstMicroop()) &&
        !positions.count(inst->seqNum)) {
        ++oracleStats.retiredUnmatched;
        needsResync = true;
    }
}

void
OracleMDP::update(const valuepred::VPUpdateInfo &, const valuepred::VPPredictionRecord *base,
                  const valuepred::VPFeedback &feedback)
{
    ++oracleStats.committedLoads;
    const auto *record = dynamic_cast<const Record *>(base);
    if (record && record->known)
        ++oracleStats.committedKnownAddress;
    if (record && record->dependencyKnown)
        ++oracleStats.committedKnownDependencies;
    if (record && record->hadRaw) {
        ++oracleStats.committedRawLoads;
        if (feedback.wouldHaveBeenCorrect) {
            ++oracleStats.committedBypasses;
            oracleStats.committedBypassLeadCycles += record->leadCycles;
        }
    }
}

void
OracleMDP::verify(const DynInstPtr &inst, RegVal actual)
{
    validateAddress(inst);
    auto *record = dynamic_cast<Record *>(inst->vpRecord.get());
    if (!record || !record->known || inst->getFault() != NoFault)
        return;
    if (inst->vpApplied) {
        ++oracleStats.verified;
        record->leadCycles = uint64_t(cpu->curCycle()) - record->appliedCycle;
        oracleStats.earlyCycles += record->leadCycles;
        if (actual != inst->vpResult.value)
            ++oracleStats.valueMismatches;
    }
}

OracleMDP::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
#define OSTAT(f, d) ADD_STAT(f, statistics::units::Count::get(), d)
      OSTAT(queries, "Dynamic load dependence queries at MDP admission"),
      OSTAT(known, "Queries with known load and all older SQ addresses"),
      OSTAT(unknown, "Queries without complete true-address information"),
      OSTAT(unknownLoadAddress, "Queries lacking the load's true address"),
      OSTAT(unknownOlderStoreAddress, "Known-address loads with an unknown older SQ store"),
      OSTAT(committedLoads, "Committed scalar VP-supported loads"),
      OSTAT(committedKnownAddress, "Committed loads with known true addresses"),
      OSTAT(committedKnownDependencies, "Committed loads with complete admission dependence queries"),
      OSTAT(raw, "Known queries with a true older byte overlap"),
      OSTAT(noRaw, "Known queries without an older byte overlap"),
      OSTAT(committedRawLoads, "Committed scalar loads with known true RAW at admission"),
      OSTAT(committedBypasses, "Correct bypasses in the committed true-RAW load cohort"),
      OSTAT(committedBypassLeadCycles, "Summed bypass lead cycles for the committed true-RAW cohort"),
      OSTAT(addressLoads, "Frontend dynamic loads including wrong path"),
      OSTAT(knownAddressLoads, "Frontend loads with an oracle physical address"),
      OSTAT(wrongPathLoads, "Loads while trace matching is suspended"),
      OSTAT(ssPredictions, "Concrete native StoreSet producer predictions"),
      OSTAT(ssTrue, "StoreSet predicted loads with true in-flight RAW"),
      OSTAT(ssFalse, "StoreSet predicted loads without any in-flight RAW"),
      OSTAT(ssUnknown, "StoreSet predictions with incomplete oracle coverage"),
      OSTAT(ssBlocks, "Native StoreSet address-wait episodes before filtering"),
      OSTAT(ssTrueBlocks, "StoreSet wait episodes with true in-flight RAW"),
      OSTAT(ssFalseBlocks, "StoreSet wait episodes without in-flight RAW"),
      OSTAT(ssUnknownBlocks, "StoreSet wait episodes without full oracle coverage"),
      OSTAT(suppressed, "False StoreSet producer predictions filtered"),
      OSTAT(exactWaits, "Known loads assigned their closest true store instance"),
      OSTAT(disabledPredictions, "Native predictions disabled in no_mdp mode"),
      OSTAT(bypasses, "True RAW values applied through native late VP writeback"),
      OSTAT(registerBypasses, "Bypasses reading the ready producer source PRF"),
      OSTAT(sqBypasses, "Bypasses reading ready SQ data"),
      OSTAT(preAddressBypasses, "Bypasses before load or store address ready"),
      OSTAT(verified, "Applied bypasses verified by normal load execution"),
      OSTAT(valueMismatches, "Bypass values differing from real load values"),
      OSTAT(addressMismatches, "Speculative address mismatches; committed mismatches are fatal"),
      OSTAT(earlyCycles, "Summed cycles from applied bypass to real completion"),
      OSTAT(rawViolations, "Native residual LSQ RAW violation detections"),
      OSTAT(knownRawViolations, "Residual RAW detections with oracle-known and matching executed addresses"),
      OSTAT(uncoveredRawViolations, "Residual RAW detections outside matching true-address coverage"),
      OSTAT(mdpReplays, "Address wait replays in the selected mode"),
      OSTAT(privateSnapshots, "Private functional oracle snapshots"),
      OSTAT(resyncs, "Functional trace resynchronizations from read-only committed REF state"),
      OSTAT(retiredUnmatched, "Architectural retirements missing an oracle trace binding")
#undef OSTAT
{}

} // namespace gem5::o3
