#include "cpu/o3/issue_queue.hh"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <limits>
#include <queue>
#include <stack>
#include <string>
#include <vector>

#include "base/logging.hh"
#include "base/stats/group.hh"
#include "base/stats/info.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "config/gem5_enable_matrix.hh"
#include "cpu/func_unit.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dip.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/iew.hh"
#include "cpu/o3/inst_queue.hh"
#include "cpu/reg_class.hh"
#include "debug/Counters.hh"
#include "debug/Dispatch.hh"
#include "debug/Drain.hh"
#include "debug/EgDiff.hh"
#include "debug/Schedule.hh"
#include "enums/OpClass.hh"
#include "params/BaseO3CPU.hh"
#include "sim/eventq.hh"
#include "sim/sim_object.hh"

#define POPINST(x)                        \
    do {                                  \
        assert(instNum != 0);             \
        assert((*instNumClassify[x->opClass()]) != 0); \
        (*instNumClassify[x->opClass()])--;            \
        instNum--;                        \
        assert(threadEntries[x->threadNumber] != 0);   \
        threadEntries[x->threadNumber]--;              \
        selector->deallocate(x);          \
    } while (0)

#define READYQ_PUSH(x)                                                                    \
    do {                                                                                  \
        (x)->setInReadyQ();                                                               \
        auto& readyQ = readyQclassify[(x)->opClass()];                                    \
        auto it = std::lower_bound(readyQ->begin(), readyQ->end(), (x), select_policy()); \
        readyQ->insert(it, (x));                                                          \
    } while (0)

// must be consistent with FUScheduler.py
// rfTypePortId = regfile typeid + portid
#define MAXVAL_TYPEPORTID (1 << (2 + 4))  // [5:4] is typeid, [3:0] is portid
#define RF_GET_PRIORITY(x) ((x)&0b11)
#define RF_GET_TYPEPORTID(x) (((x) >> 2) & 0b111111)
#define RF_GET_PORTID(x) (((x) >> 2) & 0b1111)
#define RF_GET_TYPEID(x) (((x) >> 6) & 0b11)
#define RF_GET_RDWR(x) (((x) >> 8) & 0b1)

#define RF_MAKE_TYPEPORTID(t, p) (((t) << 4) | (p))

#define RF_INTID 0
#define RF_FPID 1
#if GEM5_ENABLE_MATRIX
#define RF_RMISCID 2
#endif

namespace gem5
{

namespace o3
{

namespace
{

struct FdivFormat
{
    unsigned width;
    unsigned exponentBits;
    unsigned fractionBits;
    int exponentBias;
    int minNormalExponent;
    uint32_t normalLatency;
};

struct FdivLatency
{
    uint32_t cycles;
    const char* latencyClass;
};

constexpr FdivFormat FdivF64 = {64, 11, 52, 1023, -1022, 12};
constexpr FdivFormat FdivF32 = {32, 8, 23, 127, -126, 7};
constexpr FdivFormat FdivF16 = {16, 5, 10, 15, -14, 5};
constexpr uint32_t FdivFastLatency = 4;

constexpr FdivFormat FsqrtF64 = {64, 11, 52, 1023, -1022, 15};
constexpr FdivFormat FsqrtF32 = {32, 8, 23, 127, -126, 8};
constexpr FdivFormat FsqrtF16 = {16, 5, 10, 15, -14, 5};
constexpr uint32_t FsqrtFastLatency = 4;

const FdivFormat*
fdivFormat(unsigned width)
{
    switch (width) {
      case 64:
        return &FdivF64;
      case 32:
        return &FdivF32;
      case 16:
        return &FdivF16;
      default:
        return nullptr;
    }
}

const FdivFormat*
fsqrtFormat(unsigned width)
{
    switch (width) {
      case 64:
        return &FsqrtF64;
      case 32:
        return &FsqrtF32;
      case 16:
        return &FsqrtF16;
      default:
        return nullptr;
    }
}

uint64_t
lowBitsMask(unsigned width)
{
    return width == 64 ? ~uint64_t{0} : (uint64_t{1} << width) - 1;
}

bool
isNanBoxed(uint64_t value, const FdivFormat& format)
{
    if (format.width == 64) {
        return true;
    }
    const uint64_t upperMask = ~lowBitsMask(format.width);
    return (value & upperMask) == upperMask;
}

struct NormalizedFdivOperand
{
    int exponent;
    uint64_t significand;
};

NormalizedFdivOperand
normalizeFdivOperand(uint64_t exponent, uint64_t fraction,
                     const FdivFormat& format)
{
    if (exponent != 0) {
        return {
            static_cast<int>(exponent) - format.exponentBias,
            (uint64_t{1} << format.fractionBits) | fraction
        };
    }

    assert(fraction != 0);
    const unsigned leadingBit = 63 - __builtin_clzll(fraction);
    const unsigned shift = format.fractionBits - leadingBit;
    return {
        format.minNormalExponent - static_cast<int>(shift),
        fraction << shift
    };
}

FdivLatency
classifyFdivLatency(uint64_t rawOpa, uint64_t rawOpb,
                    const FdivFormat& format)
{
    const uint64_t valueMask = lowBitsMask(format.width);
    const uint64_t exponentMask = lowBitsMask(format.exponentBits);
    const uint64_t fractionMask = lowBitsMask(format.fractionBits);
    const uint64_t opa = rawOpa & valueMask;
    const uint64_t opb = rawOpb & valueMask;
    const uint64_t opaExp = (opa >> format.fractionBits) & exponentMask;
    const uint64_t opbExp = (opb >> format.fractionBits) & exponentMask;
    const uint64_t opaFrac = opa & fractionMask;
    const uint64_t opbFrac = opb & fractionMask;
    const bool opaBoxed = isNanBoxed(rawOpa, format);
    const bool opbBoxed = isNanBoxed(rawOpb, format);

    const bool opaZero = opaBoxed && opaExp == 0 && opaFrac == 0;
    const bool opbZero = opbBoxed && opbExp == 0 && opbFrac == 0;
    const bool opaInf = opaBoxed && opaExp == exponentMask && opaFrac == 0;
    const bool opbInf = opbBoxed && opbExp == exponentMask && opbFrac == 0;
    const bool opaNan = !opaBoxed ||
                        (opaExp == exponentMask && opaFrac != 0);
    const bool opbNan = !opbBoxed ||
                        (opbExp == exponentMask && opbFrac != 0);
    const bool invalid = (opaInf && opbInf) || (opaZero && opbZero);
    const bool earlyFinish = opaNan || opbNan || invalid ||
                             opaInf || opbZero || opaZero || opbInf;

    // The RTL bypasses the iterative path for special results and for a
    // finite normal divisor whose fraction is zero.
    if (earlyFinish || opbFrac == 0) {
        return {FdivFastLatency, "fast"};
    }

    const bool inputSubnormal = opaExp == 0 || opbExp == 0;
    const auto normalizedOpa =
        normalizeFdivOperand(opaExp, opaFrac, format);
    const auto normalizedOpb =
        normalizeFdivOperand(opbExp, opbFrac, format);
    int quotientExponent = normalizedOpa.exponent - normalizedOpb.exponent;
    if (normalizedOpa.significand < normalizedOpb.significand) {
        --quotientExponent;
    }
    const bool resultSubnormal =
        quotientExponent < format.minNormalExponent;

    const uint32_t latency = format.normalLatency + inputSubnormal +
                             resultSubnormal;
    const char* latencyClass =
        inputSubnormal && resultSubnormal ? "input+result-subnormal" :
        inputSubnormal ? "input-subnormal" :
        resultSubnormal ? "result-subnormal" : "normal";
    return {latency, latencyClass};
}

FdivLatency
classifyFsqrtLatency(uint64_t rawOpa, const FdivFormat& format)
{
    const uint64_t valueMask = lowBitsMask(format.width);
    const uint64_t exponentMask = lowBitsMask(format.exponentBits);
    const uint64_t fractionMask = lowBitsMask(format.fractionBits);
    const uint64_t opa = rawOpa & valueMask;
    const bool opaSign = (opa >> (format.width - 1)) & 1;
    const uint64_t opaExp = (opa >> format.fractionBits) & exponentMask;
    const uint64_t opaFrac = opa & fractionMask;
    const bool opaBoxed = isNanBoxed(rawOpa, format);

    // Matches yunsuan fpsqrt_r16: non-canonical NaN-boxed inputs, NaN/Inf,
    // +/-0, negative non-zero inputs (invalid -> NaN), and exact powers of 2
    // (opaFrac == 0) bypass the iterative loop and finish in 4 cycles.
    if (!opaBoxed || opaExp == exponentMask || opaFrac == 0 || opaSign) {
        return {FsqrtFastLatency, "fast"};
    }

    // Positive finite subnormal inputs need an extra FSM_PRE_1 init cycle.
    const bool inputSubnormal = opaExp == 0;
    const uint32_t latency = format.normalLatency + inputSubnormal;
    return {latency, inputSubnormal ? "input-subnormal" : "normal"};
}

} // anonymous namespace

IssuePort::IssuePort(const IssuePortParams& params) : SimObject(params), rp(params.rp), fu(params.fu)
{
    for (auto it0 : params.fu) {
        for (auto it1 : it0->opDescList) {
            opbits.set(it1->opClass);
        }
    }
}

ReadyQue::iterator
BaseSelector::select(ReadyQue::iterator begin, int portid)
{
    // return the oldest
    return begin;
}

void
PAgeSelector::setparent(Scheduler* scheduler, IssueQue* iq)
{
    BaseSelector::setparent(scheduler, iq);

    panic_if(iq->iqsize % numInstperGroup != 0,
             "POldSelector: IssueQue size % numInstperGroup != 0, "
             "size: %d, numInstperGroup: %d\n",
             iq->iqsize, numInstperGroup);
    iqselectQ = &iq->selectQ;
    for (int i = 0; i < iq->iqsize; i++) {
        freelist.push_back(i);
    }
}

void
PAgeSelector::allocate(const DynInstPtr& inst)
{
    assert(!freelist.empty());
    inst->iqtag = freelist.front();
    freelist.pop_front();
}

void
PAgeSelector::deallocate(const DynInstPtr& inst)
{
    assert(inst->iqtag >= 0 && inst->iqtag < (int)freelist.size());
    freelist.push_back(inst->iqtag);
    inst->iqtag = -1;  // reset
}

ReadyQue::iterator
PAgeSelector::select(ReadyQue::iterator begin, int portid)
{
    if (iqselectQ->empty()) {
        // first one is oldest
        return begin;
    } else {
        // TODO: speed the searching up
        for (auto it = begin; it != end; it++) {
            auto& inst = *it;

            bool no_group_conflict = true;
            for (auto sit = iqselectQ->begin(); sit != iqselectQ->end(); sit++) {
                // check group conflict
                if ((inst->iqtag % numInstperGroup) == (sit->second->iqtag % numInstperGroup)) {
                    no_group_conflict = false;
                    break;
                }
            }

            if (no_group_conflict) {
                return it;
            }
        }
        return end;
    }
}

bool
IssueQue::select_policy::operator()(const DynInstPtr& a, const DynInstPtr& b) const
{
    if (a->ageCtr != b->ageCtr) {
        return a->ageCtr < b->ageCtr;
    }
    return a->seqNum < b->seqNum;
}

void
IssueQue::IssueStream::push(const DynInstPtr &inst, bool div_sibling)
{
    assert(size < 8);
    if (inst->divResGen) {
        divReservations.set(size);
        divSiblings.set(size, div_sibling);
        attempts[size] = inst->divResGen;
    } else {
        attempts[size] = inst->fpWakeAttempt;
    }
    insts[size++] = inst;
}

DynInstPtr
IssueQue::IssueStream::pop(bool &div_sibling)
{
    assert(size > 0);
    --size;
    auto inst = std::move(insts[size]);
    if (!inst) {
        return nullptr;
    }
    if (divReservations.test(size)) {
        if (inst->divResGen != attempts[size] || inst->canceled()) {
            return nullptr;
        }
        div_sibling = divSiblings.test(size);
    } else if (inst->fpWakeAttempt != attempts[size]) {
        return nullptr;
    }
    return inst;
}

IssueQue::IssueQueStats::IssueQueStats(statistics::Group* parent, IssueQue* que, std::string name)
    : Group(parent, name.c_str()),
      ADD_STAT(retryMem, statistics::units::Count::get(), "count of load/store retry"),
      ADD_STAT(canceledInst, statistics::units::Count::get(), "count of canceled insts"),
      ADD_STAT(loadmiss, statistics::units::Count::get(), "count of load miss"),
      ADD_STAT(arbFailed, statistics::units::Count::get(), "count of arbitration failed"),
      ADD_STAT(tagRefillBlock, statistics::units::Count::get(), "count of blocked due to tag refill"),
      ADD_STAT(issueOccupy, statistics::units::Count::get(), "count of replayQ blocked"),
      ADD_STAT(lateLoadCancel, statistics::units::Count::get(),
               "late load-cancel recoveries found during issue selection"),
      ADD_STAT(insertDist, statistics::units::Count::get(), "distruibution of insert"),
      ADD_STAT(issueDist, statistics::units::Count::get(), "distruibution of issue"),
      ADD_STAT(portissued, statistics::units::Count::get(), "count each port issues"),
      ADD_STAT(portBusy, statistics::units::Count::get(), "count each port busy cycles"),
      ADD_STAT(avgInsts, statistics::units::Count::get(), "average insts"),
      ADD_STAT(instsNum, statistics::units::Count::get(), "insts per thread")
{
    insertDist.init(que->inports + 1).flags(statistics::nozero);
    issueDist.init(que->outports + 1).flags(statistics::nozero);
    portissued.init(que->outports).flags(statistics::nozero);
    portBusy.init(que->outports).flags(statistics::nozero);
    retryMem.flags(statistics::nozero);
    canceledInst.flags(statistics::nozero);
    loadmiss.flags(statistics::nozero);
    arbFailed.flags(statistics::nozero);
    issueOccupy.flags(statistics::nozero);
    instsNum.flags(statistics::nozero);
}

IssueQue::DividerStats::DividerStats(statistics::Group *parent)
    : Group(parent),
      ADD_STAT(divTokenBusyCycles, statistics::units::Count::get(),
               "port cycles with the divider token held at selection"),
      ADD_STAT(divBusyReadySiblingCycles, statistics::units::Count::get(),
               "busy-token port cycles with a ready independent pipelined sibling"),
      ADD_STAT(divSiblingIssued, statistics::units::Count::get(),
               "independent siblings sent to FU after selection while the token was held"),
      ADD_STAT(divTokenDenied, statistics::units::Count::get(),
               "port cycles with a ready divider or sqrt while the token was held"),
      ADD_STAT(divOutputGrantConflict, statistics::units::Count::get(),
               "divider attempts that found their native output slot occupied"),
      ADD_STAT(divOutputDelayDist, statistics::units::Count::get(),
               "cycles from native writeback to the granted slot"),
      ADD_STAT(divReservationRollback, statistics::units::Count::get(),
               "attempts whose port reservation was rolled back"),
      ADD_STAT(divStaleCompletionDiscard, statistics::units::Count::get(),
               "obsolete granted divider completions discarded before execution")
{
    divTokenBusyCycles.flags(statistics::nozero);
    divBusyReadySiblingCycles.flags(statistics::nozero);
    divSiblingIssued.flags(statistics::nozero);
    divTokenDenied.flags(statistics::nozero);
    divOutputGrantConflict.flags(statistics::nozero);
    divOutputDelayDist.init(0, 32, 1).flags(statistics::nozero);
    divReservationRollback.flags(statistics::nozero);
    divStaleCompletionDiscard.flags(statistics::nozero);
}

IssueQue::IssueQue(const IssueQueParams& params)
    : SimObject(params),
      inports(params.inports),
      outports(params.oports.size()),
      iqsize(params.size),
      scheduleToExecDelay(params.scheduleToExecDelay),
      deferNewEnqueueSelection(params.deferNewEnqueueSelection),
      iqname(params.name),
      vectorSplitUnits(params.vectorSplitUnits),
      nextVectorLoadSplitUnit(0),
      nextVectorStoreSplitUnit(0),
      inflightIssues(scheduleToExecDelay, 0),
      vectorLoadSplitStates(params.vectorSplitUnits),
      vectorStoreSplitStates(params.vectorSplitUnits),
      vectorReadyQEvent([this]() { processVectorReadyQ(); },
                        csprintf("%s.vectorReadyQEvent", params.name)),
      selector(params.sel)
{
    panic_if(vectorSplitUnits == 0,
             "%s: vectorSplitUnits must be greater than 0\n", iqname);
    smtIQWatermark = params.smtIQWatermark;

    if (deferNewEnqueueSelection) {
        enqueuedThisCycle.reserve(inports);
    }

    toIssue = inflightIssues.getWire(0);
    toFu = inflightIssues.getWire(-scheduleToExecDelay);
    if (outports > 8) {
        panic("%s: outports > 8 is not supported\n", iqname);
    }

    portBusy.resize(outports, 0);

    intRdRfTPI.resize(outports);
    fpRdRfTPI.resize(outports);
#if GEM5_ENABLE_MATRIX
    rMiscRdRfTPI.resize(outports);
#endif
    intWrRfTPI.resize(outports);
#if GEM5_ENABLE_MATRIX
    rMiscWrRfTPI.resize(outports);
#endif

    readyQs.resize(outports, nullptr);

    readyQclassify.resize(Num_OpClasses, nullptr);
    instNumClassify.resize(enums::Num_OpClass, nullptr);
    opPipelined.resize(Num_OpClasses, false);

    std::unordered_map<std::bitset<Num_OpClasses>, std::pair<ReadyQue*, uint8_t*>> readyQmap;
    for (int i = 0; i < outports; i++) {
        auto oport = params.oports[i];

        int wr_pri = -1;
        for (auto rfp : oport->rp) {
            int rf_type = RF_GET_TYPEID(rfp);
            int rf_portPri = RF_GET_PRIORITY(rfp);
            int is_wr = RF_GET_RDWR(rfp);
            int rf_typeportid = RF_GET_TYPEPORTID(rfp);

            assert(rf_portPri < (1 << 2));     // 2 bits for priority
            assert(rf_typeportid < (1 << 6));  // 6 bits for typeportid

            auto rf_typeportid_pair = std::make_pair(rf_typeportid, rf_portPri);

            if (is_wr) {
                if (rf_type == RF_INTID) {
                    intWrRfTPI[i].push_back(rf_typeportid_pair);
#if GEM5_ENABLE_MATRIX
                } else if (rf_type == RF_RMISCID) {
                    rMiscWrRfTPI[i].push_back(rf_typeportid_pair);
#endif
                } else {
                    panic("%s: Unknown write RF type %d\n", iqname, rf_type);
                }
                if (rf_portPri > 1) {
                    panic("Num of write arbitration RF port greater than 2 are not supported \n");
                }

                wr_pri = rf_portPri;
            } else {
                if (rf_type == RF_INTID) {
                    intRdRfTPI[i].push_back(rf_typeportid_pair);
                } else if (rf_type == RF_FPID) {
                    fpRdRfTPI[i].push_back(rf_typeportid_pair);
#if GEM5_ENABLE_MATRIX
                } else if (rf_type == RF_RMISCID) {
                    rMiscRdRfTPI[i].push_back(rf_typeportid_pair);
#endif
                } else {
                    panic("%s: Unknown RF type %d\n", iqname, rf_type);
                }
            }

            if (wr_pri != -1 && wr_pri != rf_portPri) {
                // if has write RF, all read RF must have the same priority
                panic("%s: Found write RF priority with different other's priority\n", iqname);
            }
        }

        // safety check for outports
        for (int j = i + 1; j < outports; j++) {
            if ((oport->opbits != params.oports[j]->opbits) && (oport->opbits & params.oports[j]->opbits).any()) {
                panic("%s: Found the same opClass in different FU, portid: %d and %d\n", iqname, i, j);
            }
        }
        fuDescs.insert(fuDescs.begin(), oport->fu.begin(), oport->fu.end());
        portFuDescs.push_back(oport->opbits);

        auto it = readyQmap.find(oport->opbits);
        ReadyQue* readyQ = nullptr;
        uint8_t* counter = nullptr;
        if (it == readyQmap.end()) {
            // create a new ReadyQue
            readyQ = new ReadyQue;
            counter = new uint8_t(0);
            readyQmap[oport->opbits] = std::make_pair(readyQ, counter);
        } else {
            // use the existing one
            readyQ = it->second.first;
            counter = it->second.second;
        }
        readyQs[i] = readyQ;

        bool storePipeAcc = false, loadPipeAcc = false;
        for (auto fu : oport->fu) {
            for (auto op : fu->opDescList) {
                readyQclassify[op->opClass] = readyQ;
                instNumClassify[op->opClass] = counter;
                opPipelined[op->opClass] = op->pipelined;

                if (op->opClass >= MemReadOp && op->opClass <= VectorWholeRegisterLoadOp) {
                    loadPipeAcc = true;
                }
                if (op->opClass >= MemWriteOp && op->opClass <= VectorWholeRegisterStoreOp) {
                    storePipeAcc = true;
                }
            }
        }

        if (loadPipeAcc)
            numLoadPipe++;
        if (storePipeAcc)
            numStorePipe++;
    }

    //Init InstsCounter
    instsCounter = new InstsCounter();
}

void
IssueQue::setCPU(CPU* cpu)
{
    this->cpu = cpu;
    orderedDispatch = !dynamic_cast<const BaseO3CPUParams&>(cpu->params()).enableDispatchStage;
    _name = cpu->name() + ".scheduler." + getName();
    iqstats = new IssueQueStats(cpu, this, "scheduler." + this->getName());
    iqstats->instsNum.init(cpu->numThreads);

    smtIQPolicy = scheduler->smtIQPolicy;
    numThreads = cpu->numThreads;
    for (int t = 0; t < MaxThreads; ++t) {
        threadEntries[t] = 0;
    }

    if (smtIQWatermark < 0) {
        warn("%s: negative SMT IQ watermark %d; using Dynamic sharing",
             iqname, smtIQWatermark);
        smtIQPolicy = SMTQueuePolicy::Dynamic;
    } else if (static_cast<uint64_t>(numThreads) *
                   static_cast<uint64_t>(smtIQWatermark) >
               static_cast<uint64_t>(iqsize)) {
        warn("%s: %d threads * watermark %d exceeds IQ size %d; "
             "using Dynamic sharing",
             iqname, numThreads, smtIQWatermark, iqsize);
        smtIQPolicy = SMTQueuePolicy::Dynamic;
    } else if (smtIQPolicy != SMTQueuePolicy::Dynamic &&
               smtIQPolicy != SMTQueuePolicy::Watermark) {
        warn("%s: SMT IQ policy %d is unsupported; using Dynamic sharing",
             iqname, static_cast<int>(smtIQPolicy));
        smtIQPolicy = SMTQueuePolicy::Dynamic;
    }
}

void
IssueQue::resetDepGraph(int numPhysRegs)
{
    subDepGraph.resize(numPhysRegs);
}

bool
IssueQue::checkScoreboard(const DynInstPtr& inst)
{
    for (int i = 0; i < inst->numSrcRegs(); i++) {
        auto src = inst->renamedSrcIdx(i);
        if (scheduler->fpBound(inst, i))
            continue;
        if (src->isFixedMapping()) [[unlikely]] {
            continue;
        }
        // check bypass data ready or not
        if (!scheduler->bypassScoreboard[src->flatIndex()]) [[unlikely]] {
            auto dst_inst = scheduler->getInstByDstReg(src->flatIndex(),
                                                       inst->threadNumber,
                                                       inst->seqNum);
            assert(dst_inst);
            if (!dst_inst->isLoad()) panic("dst[sn:%llu] is not load, src[sn:%llu]", dst_inst->seqNum, inst->seqNum);
            iqstats->lateLoadCancel++;
            warn_once(
                "Tt's should not happen on classic cache, it may be wrong delay of load wake or missed loadcancel in "
                "lsq\n");
            DPRINTF(Schedule, "[sn:%llu] %s can't get data from bypassNetwork, dst inst: %s\n", inst->seqNum,
                    inst->srcRegIdx(i), dst_inst->genDisassembly());
            scheduler->loadCancel(dst_inst);
            return false;
        }
    }
    return true;
}

void
IssueQue::addToFu(const DynInstPtr& inst)
{
    if (inst->isIssued()) [[unlikely]] {
        panic("%s [sn:%llu] has alreayd been issued\n", enums::OpClassStrings[inst->opClass()], inst->seqNum);
    }
    if (scheduler->enableFpSpecWakeup && scheduler->fpRecords.count(inst->seqNum))
        DPRINTF(Schedule, "FPA release tid=%u seq=%llu attempt=%llu\n",
            inst->threadNumber, inst->seqNum, inst->fpWakeAttempt);
    inst->setIssued();
    POPINST(inst);
    if (hasInstsCounter()) {
        decInIQInstsCounter(inst->threadNumber);
    }
    scheduler->addToFU(inst);
}

bool
IssueQue::isVectorNonContinuousMemInst(const DynInstPtr& inst) const
{
    return inst && inst->isVector() && inst->isMemRef() && !inst->isSquashed() &&
           inst->opClass() != enums::VectorUnitStrideLoad;
}

IssueQue::VectorSplitKind
IssueQue::vectorSplitKind(const DynInstPtr& inst) const
{
    panic_if(!inst || !inst->isVector() || !inst->isMemRef() ||
                 (!inst->isLoad() && !inst->isStore()),
             "Unsupported vector split instruction [sn:%llu]\n",
             inst ? inst->seqNum : 0);
    return inst->isLoad() ? VectorSplitKind::Load : VectorSplitKind::Store;
}

const char*
IssueQue::vectorSplitKindName(VectorSplitKind kind) const
{
    return kind == VectorSplitKind::Load ? "VLSplit" : "VSSplit";
}

std::vector<IssueQue::VectorSplitUnitState>&
IssueQue::vectorSplitStatesFor(VectorSplitKind kind)
{
    return kind == VectorSplitKind::Load ? vectorLoadSplitStates :
                                           vectorStoreSplitStates;
}

const std::vector<IssueQue::VectorSplitUnitState>&
IssueQue::vectorSplitStatesFor(VectorSplitKind kind) const
{
    return kind == VectorSplitKind::Load ? vectorLoadSplitStates :
                                           vectorStoreSplitStates;
}

unsigned&
IssueQue::nextVectorSplitUnitFor(VectorSplitKind kind)
{
    return kind == VectorSplitKind::Load ? nextVectorLoadSplitUnit :
                                           nextVectorStoreSplitUnit;
}

bool
IssueQue::isBlockingVectorSplitInst(const DynInstPtr& inst) const
{
    return isVectorNonContinuousMemInst(inst);
}

bool
IssueQue::hasAvailableVectorSplitUnit(VectorSplitKind kind) const
{
    for (const auto& unit : vectorSplitStatesFor(kind)) {
        if (!unit.blocked()) {
            return true;
        }
    }

    return false;
}

int
IssueQue::selectVectorSplitUnit(VectorSplitKind kind)
{
    auto& states = vectorSplitStatesFor(kind);
    if (states.empty()) {
        return -1;
    }

    auto& next_unit = nextVectorSplitUnitFor(kind);
    for (unsigned offset = 0; offset < states.size(); ++offset) {
        const unsigned idx = (next_unit + offset) % states.size();
        if (!states[idx].blocked()) {
            next_unit = (idx + 1) % states.size();
            return idx;
        }
    }

    return -1;
}

Tick
IssueQue::nextVectorSplitReleaseTick(VectorSplitKind kind) const
{
    Tick next_tick = MaxTick;

    for (const auto& unit : vectorSplitStatesFor(kind)) {
        if (!unit.splitQ.empty() && !unit.splitQReleaseTicks.empty()) {
            next_tick = std::min(next_tick, unit.splitQReleaseTicks.front());
        }
    }

    return next_tick;
}

Tick
IssueQue::nextVectorSplitReleaseTick() const
{
    return std::min(nextVectorSplitReleaseTick(VectorSplitKind::Load),
                    nextVectorSplitReleaseTick(VectorSplitKind::Store));
}

void
IssueQue::eraseVectorSplitBlocker(InstSeqNum seq_num)
{
    for (auto& unit : vectorLoadSplitStates) {
        unit.blockingSeqs.erase(seq_num);
    }
    for (auto& unit : vectorStoreSplitStates) {
        unit.blockingSeqs.erase(seq_num);
    }
}

void
IssueQue::scheduleVectorReadyQEvent()
{
    if (!cpu) {
        return;
    }

    Tick next_tick = MaxTick;
    const bool load_can_start = !vectorLoadReadyQ.empty() &&
        hasAvailableVectorSplitUnit(VectorSplitKind::Load);
    const bool store_can_start = !vectorStoreReadyQ.empty() &&
        hasAvailableVectorSplitUnit(VectorSplitKind::Store);
    if (load_can_start || store_can_start) {
        next_tick = curTick();
    } else {
        next_tick = nextVectorSplitReleaseTick();
    }

    if (next_tick == MaxTick) {
        return;
    }

    if (vectorReadyQEvent.scheduled()) {
        cpu->reschedule(vectorReadyQEvent, next_tick, true);
    } else {
        cpu->schedule(vectorReadyQEvent, next_tick);
    }
}

void
IssueQue::enqueueVectorMemDelay(const DynInstPtr& inst, bool replay)
{
    if (!isVectorNonContinuousMemInst(inst) || (!replay && inst->canceled())) {
        return;
    }

    if (!vectorReadyQSeqs.insert(inst->seqNum).second) {
        return;
    }

    if (vectorSplitKind(inst) == VectorSplitKind::Load) {
        vectorLoadReadyQ.push(inst);
        vectorLoadReadyQReplay.push(replay);
    } else {
        vectorStoreReadyQ.push(inst);
        vectorStoreReadyQReplay.push(replay);
    }
    DPRINTF(Schedule,
            "[sn:%llu] add to vectorReadyQ, replay:%d\n",
            inst->seqNum, replay);

    scheduleVectorReadyQEvent();
}

void
IssueQue::tryStartVectorMemSplit(VectorSplitKind kind)
{
    auto& ready_q = kind == VectorSplitKind::Load ? vectorLoadReadyQ :
                                                    vectorStoreReadyQ;
    auto& replay_q = kind == VectorSplitKind::Load ? vectorLoadReadyQReplay :
                                                     vectorStoreReadyQReplay;
    assert(ready_q.size() == replay_q.size());

    while (!ready_q.empty() && !replay_q.empty()) {
        auto inst = ready_q.front();
        const bool replay = replay_q.front();

        if (!inst || inst->isSquashed() || (!replay && inst->canceled())) {
            ready_q.pop();
            replay_q.pop();
            if (inst) {
                vectorReadyQSeqs.erase(inst->seqNum);
                eraseVectorSplitBlocker(inst->seqNum);
            }
            continue;
        }

        const int split_unit = selectVectorSplitUnit(kind);
        if (split_unit < 0) {
            return;
        }

        ready_q.pop();
        replay_q.pop();

        assert(cpu);
        const Tick releaseTick = cpu->clockEdge(Cycles(3));
        auto& unit = vectorSplitStatesFor(kind)[split_unit];
        unit.splitQ.push(inst);
        unit.splitQReleaseTicks.push(releaseTick);
        unit.splitQReplay.push(replay);
        if (isBlockingVectorSplitInst(inst)) {
            unit.blockingSeqs.insert(inst->seqNum);
        }

        DPRINTF(Schedule,
                "[%s:%d] [sn:%llu] enter vector split, replay:%d, release "
                "at %llu, blocking:%d\n",
                vectorSplitKindName(kind), split_unit, inst->seqNum,
                replay, releaseTick,
                isBlockingVectorSplitInst(inst));
    }
}

void
IssueQue::tryStartVectorMemSplit()
{
    tryStartVectorMemSplit(VectorSplitKind::Load);
    tryStartVectorMemSplit(VectorSplitKind::Store);
}

void
IssueQue::releaseVectorDelayedReadyQ()
{
    assert(vectorDelayedReadyQ.size() == vectorDelayedReadyQReplay.size());
    while (!vectorDelayedReadyQ.empty() && !vectorDelayedReadyQReplay.empty()) {
        auto inst = vectorDelayedReadyQ.front();
        const bool replay = vectorDelayedReadyQReplay.front();
        vectorDelayedReadyQ.pop();
        vectorDelayedReadyQReplay.pop();

        if (!inst || inst->isSquashed() || (!replay && inst->canceled())) {
            if (inst) {
                vectorReadyQSeqs.erase(inst->seqNum);
                eraseVectorSplitBlocker(inst->seqNum);
            }
            continue;
        }

        vectorReadyQSeqs.erase(inst->seqNum);
        eraseVectorSplitBlocker(inst->seqNum);
        if (replay) {
            replayQ.push(inst);
            DPRINTF(Schedule, "[sn:%llu] released to replayQ after vector delay\n",
                    inst->seqNum);
        } else {
            inst->clearCancel();
            if (!inst->inReadyQ()) {
                READYQ_PUSH(inst);
                DPRINTF(Schedule,
                        "[sn:%llu] released to readyQ after vector delay\n",
                        inst->seqNum);
            }
        }
    }
}

void
IssueQue::releaseVectorSplitUnits(VectorSplitKind kind)
{
    auto& states = vectorSplitStatesFor(kind);
    for (auto& unit : states) {
        assert(unit.splitQ.size() == unit.splitQReleaseTicks.size());
        assert(unit.splitQ.size() == unit.splitQReplay.size());
        while (!unit.splitQ.empty() && !unit.splitQReleaseTicks.empty() &&
               !unit.splitQReplay.empty() &&
               unit.splitQReleaseTicks.front() <= curTick()) {
            auto inst = unit.splitQ.front();
            const bool replay = unit.splitQReplay.front();
            unit.splitQ.pop();
            unit.splitQReleaseTicks.pop();
            unit.splitQReplay.pop();

            if (!inst || inst->isSquashed() || (!replay && inst->canceled())) {
                if (inst) {
                    vectorReadyQSeqs.erase(inst->seqNum);
                    eraseVectorSplitBlocker(inst->seqNum);
                }
                continue;
            }

            vectorDelayedReadyQ.push(inst);
            vectorDelayedReadyQReplay.push(replay);
            DPRINTF(Schedule,
                    "[%s:%d] [sn:%llu] moved to vectorDelayedReadyQ, "
                    "replay:%d\n",
                    vectorSplitKindName(kind),
                    static_cast<int>(&unit - states.data()), inst->seqNum,
                    replay);
        }
    }
}

void
IssueQue::processVectorReadyQ()
{
    // Fast path for issue queues with no vector-split work in flight, which is
    // all of them on scalar-only workloads. With the per-kind ready queues, the
    // delayed-ready queue and every per-unit split queue empty, each step below
    // is a no-op and scheduleVectorReadyQEvent() resolves to MaxTick and
    // schedules nothing. Returning early is therefore bit-identical, including
    // host-side event scheduling, while dropping the per-cycle vector
    // bookkeeping every issue queue would otherwise run.
    if (vectorLoadReadyQ.empty() && vectorStoreReadyQ.empty() &&
        vectorDelayedReadyQ.empty() &&
        nextVectorSplitReleaseTick() == MaxTick) {
        return;
    }

    tryStartVectorMemSplit();

    releaseVectorSplitUnits(VectorSplitKind::Load);
    releaseVectorSplitUnits(VectorSplitKind::Store);

    releaseVectorDelayedReadyQ();
    tryStartVectorMemSplit();

    scheduleVectorReadyQEvent();
}

void
IssueQue::issueToFu()
{
    int size = toFu->size;
    int replayed = 0;
    int issued = 0;

    int issuedLoad = 0;
    int issuedStore = 0;

    bool incTagRefillBlockStats = false;

    for (; !replayQ.empty() && replayed < outports; replayed++) {
        auto& inst = replayQ.front();

        // Do not let replay requests starve the older issuing requests
        if (issueHasOlderInsts(inst)) {
            DPRINTF(Schedule,
                    "replay [sn:%llu] detected an older issuing request, delay this replay.\n",
                    inst->seqNum);
            break;
        }

        if (inst->isLoad()) {
            // Loads selected here enter loadpipe S0 next cycle, so block on
            // the mainpipe tag-write state predicted for that admission point.
            if (scheduler->lsq->willDcacheRefillTagWriteNextCycle()) {
                incTagRefillBlockStats = true;
                break;
            }
            if (issuedLoad >= numLoadPipe) {
                break;
            }
            issuedLoad++;
        }
        if (inst->isStore()) {
            if (issuedStore >= numStorePipe) {
                break;
            }
            issuedStore++;
        }

        scheduler->addToFU(inst);
        DPRINTF(Schedule, "[sn:%llu] replayed to FU\n", inst->seqNum);
        replayQ.pop();
        issued++;
    }

    for (int i = 0; i < size; i++) {
        bool divSibling = false;
        auto inst = toFu->pop(divSibling);
        if (!inst) {
            continue;
        }
        // Loads selected here enter loadpipe S0 next cycle, so block on
        // the mainpipe tag-write state predicted for that admission point.
        bool blockLoad = inst->isLoad() &&
            scheduler->lsq->willDcacheRefillTagWriteNextCycle();
        if (blockLoad) {
            incTagRefillBlockStats = true;
        }

        const bool issueOccupied =
            (issued >= outports) ||
            (inst->isLoad() && (issuedLoad >= numLoadPipe)) ||
            (inst->isStore() && (issuedStore >= numStorePipe)) || blockLoad;
        if (issueOccupied) {
            if (scheduler->enableFpSpecWakeup &&
                scheduler->fpRecords.count(inst->seqNum)) {
                scheduler->fpCancel(inst);
                addIfReady(inst);
            } else {
                if (inst->divResGen != 0) {
                    releasePortReservation(inst, /*rollback=*/true);
                }
                inst->clearScheduled();
                // Only load/store queues normally encounter occupied issues.
                READYQ_PUSH(inst);
            }
            DPRINTF(Schedule, "[sn:%llu] issue failed due to being occupied\n",
                    inst->seqNum);
            continue;
        }
        if (!scheduler->fpAdmission(inst)) {
            if (inst->divResGen ||
                (!opPipelined[inst->opClass()] && inst->isScheduled() &&
                 (inst->opClass() == FloatDivOp ||
                  inst->opClass() == FloatSqrtOp))) {
                // A faulted binding can fail admission without canceling
                // its attempt. Withdraw speculative wakes and wait for the
                // precise trap to squash this instruction.
                scheduler->fpCancel(inst, /*recovering=*/true);
                releasePortReservation(inst, /*rollback=*/true);
            }
            continue;
        }
        if (!checkScoreboard(inst)) {
            if (inst->divResGen) {
                releasePortReservation(inst, /*rollback=*/true);
                inst->clearScheduled();
            }
            continue;
        }

        if (inst->isLoad()) {
            issuedLoad++;
        }
        if (inst->isStore()) {
            issuedStore++;
        }
        addToFu(inst);
        if (divSibling) {
            divStats->divSiblingIssued++;
        }
        cpu->perfCCT->updateInstPos(inst->seqNum, PerfRecord::AtIssueReadReg);
        issued++;
    }

    if (issued > 0) {
        iqstats->issueDist[issued]++;
    }
    if (replayed) {
        iqstats->issueOccupy += replayed;
    }
    if (incTagRefillBlockStats) {
        iqstats->tagRefillBlock++;
    }
}

void
IssueQue::retryMem(const DynInstPtr& inst)
{
    assert(!inst->isNonSpeculative());
    iqstats->retryMem++;
    if (inst->isLoad()) {
        const auto replay_type = inst->getReplayType();
        const bool is_fast_replay = replay_type &&
            (*replay_type == LdStReplayType::BankConflictReplay ||
             *replay_type == LdStReplayType::MshrArbFailReplay ||
             *replay_type == LdStReplayType::MshrAliasFailReplay ||
             *replay_type == LdStReplayType::HitInWriteBufferReplay ||
             *replay_type == LdStReplayType::NukeReplay);

        inst->setLoadPipeSource(is_fast_replay ?
            DynInst::LoadPipeSource::FastReplay :
            DynInst::LoadPipeSource::ReplayQueue);
    }
    DPRINTF(Schedule, "retry %s [sn:%llu]\n", enums::OpClassStrings[inst->opClass()], inst->seqNum);
    if (isVectorNonContinuousMemInst(inst)) {
        enqueueVectorMemDelay(inst, true);
        return;
    }
    replayQ.push(inst);
}

bool
IssueQue::issueHasOlderInsts(const DynInstPtr& replay_inst) const
{
    if (!replay_inst) {
        return false;
    }

    for (int i = 0; i < toFu->size; ++i) {
        const auto &selected = toFu->insts[i];
        if (selected &&
            selected->threadNumber == replay_inst->threadNumber &&
            selected->seqNum < replay_inst->seqNum) {
            return true;
        }
    }
    return false;
}

bool
IssueQue::idle()
{
    bool idle = false;
    for (auto it : readyQs) {
        if (it->size()) {
            idle = true;
        }
    }
    idle |= replayQ.size() > 0;
    idle |= vectorLoadReadyQ.size() > 0;
    idle |= vectorStoreReadyQ.size() > 0;
    for (const auto& unit : vectorLoadSplitStates) {
        idle |= unit.splitQ.size() > 0;
    }
    for (const auto& unit : vectorStoreSplitStates) {
        idle |= unit.splitQ.size() > 0;
    }
    idle |= vectorDelayedReadyQ.size() > 0;
    return idle;
}

void
IssueQue::markMemDepDone(const DynInstPtr& inst)
{
    assert(inst->isMemRef());
    DPRINTF(Schedule, "[sn:%llu] has solved memdependency\n", inst->seqNum);
    inst->setMemDepDone();
    addIfReady(inst);
}

void
IssueQue::wakeUpDependents(const DynInstPtr& inst, bool speculative,
                           bool update_reg_cache)
{
    if (speculative && inst->canceled()) [[unlikely]] {
        return;
    }
    for (int i = 0; i < inst->numDestRegs(); i++) {
        PhysRegIdPtr dst = inst->renamedDestIdx(i);
        if (dst->isFixedMapping() || dst->getNumPinnedWritesToComplete() != 1) [[unlikely]] {
            continue;
        }
        if (update_reg_cache) {
            scheduler->insertRegCache(inst, dst);
        }
        DPRINTF(Schedule, "was %s woken by p%lu [sn:%llu]\n", speculative ? "spec" : "wb", dst->flatIndex(),
                inst->seqNum);
        auto& depgraph = subDepGraph[dst->flatIndex()];
        for (auto& it : depgraph) {
            int srcIdx = it.first;
            auto& consumer = it.second;
            if(consumer->threadNumber == inst->threadNumber){
                if (speculative && scheduler->enableFpSpecWakeup &&
                    scheduler->fpProducer(inst) && scheduler->fpConsumer(consumer, srcIdx))
                    continue;
                if (consumer->readySrcIdx(srcIdx)) {
                    continue;
                }
                consumer->markSrcRegReady(srcIdx);

                scheduler->stats.lldpWakeups++;
                const bool arithmetic = !inst->isMemRef() &&
                    !inst->isControl() && inst->numDestRegs() != 0;
                const bool eligible = consumer->isLoad() ||
                    (!consumer->isMemRef() && !consumer->isControl() &&
                     consumer->numDestRegs() != 0);
                if (eligible && !consumer->isSquashed()) {
                    if (consumer->lldpInputs.empty())
                        consumer->lldpInputs.resize(consumer->numSrcRegs());
                    auto &chain = consumer->lldpInputs[srcIdx];
                    chain = {};
                    if (inst->isLoad() && !inst->isAtomic()) {
                        chain = lldp::Chain::start(inst->pcState().instAddr());
                        chain.replayable = !inst->isVector() &&
                            !inst->isFloating() && !inst->isLoadReserved();
                    } else if (arithmetic && inst->lldpChain.valid) {
                        const auto form = lldp::sourceForm(
                            inst->staticInst->numSrcRegs(),
                            inst->staticInst->isLldpImmediate());
                        if (form == lldp::SourceForm::SingleImmediate) {
                            auto op = lldp::decodeOperation(
                                inst->staticInst->getName(),
                                inst->staticInst->getImm());
                            op.replayable &= inst->staticInst->supportsLldp() &&
                                inst->lldpSource == 0 && !inst->isVector() &&
                                !inst->isFloating();
                            chain = inst->lldpChain.extend(op);
                        } else {
                            // Dual-source operations never decode/store an
                            // op, immediate, or either register value.
                            chain = inst->lldpChain.extendDependencyOnly(form);
                        }
                    }
                    consumer->selectLldpChain();
                    if (consumer->isLoad() && consumer->lldpChain.valid &&
                        !consumer->lldpCounted) {
                        consumer->lldpCounted = true;
                        scheduler->stats.lldpChains++;
                        scheduler->stats.lldpChainLengths.sample(
                            consumer->lldpChain.length);
                        for (unsigned c = 0; c < 5; ++c)
                            scheduler->stats.lldpArithmeticTypes[c] +=
                                consumer->lldpChain.categories[c];
                        scheduler->stats.lldpSingleSrcImmediateArithmetic +=
                            consumer->lldpChain.singleSrcImmediateOps;
                        scheduler->stats.lldpDualSrcRegisterArithmetic +=
                            consumer->lldpChain.dualSrcRegisterOps;
                    }
                }

                DPRINTF(Schedule, "[sn:%llu] src%d was woken\n", consumer->seqNum, srcIdx);
                addIfReady(consumer);
            }
        }

        if (!speculative) {
            depgraph.clear();
        }
    }
}

void
IssueQue::addIfReady(const DynInstPtr& inst)
{
    if (inst->isIssued()) {
        return;
    }

    if (inst->readyToIssue()) {
        if (inst->readyTick == -1) {
            inst->readyTick = curTick();
            DPRINTF(Counters, "set readyTick at addIfReady\n");
        }

        // Add the instruction to the proper ready list.
        if (inst->isMemRef()) {
            if (inst->memDepSolved()) {
                DPRINTF(Schedule, "memRef Dependency was solved can issue\n");
            } else {
                DPRINTF(Schedule, "memRef Dependency was not solved can't issue\n");
                return;
            }
        }



        DPRINTF(Schedule, "[sn:%llu] add to readyInstsQue\n", inst->seqNum);
        inst->clearCancel();
        if (!inst->inReadyQ()) {
            if (isVectorNonContinuousMemInst(inst)) {
                enqueueVectorMemDelay(inst, false);
            } else {
                READYQ_PUSH(inst);
            }
        }
    }
}

void
IssueQue::cancel(const DynInstPtr& inst)
{
    // before issued
    assert(!inst->isIssued());

    scheduler->fpCancel(inst);
    inst->setCancel();
    if (inst->divResGen != 0) {
        releasePortReservation(inst, /*rollback=*/true);
        inst->clearScheduled();
    } else if (inst->isScheduled() && !opPipelined[inst->opClass()] &&
               !isDecoupledPort(inst->issueportid)) {
        inst->clearScheduled();
        portBusy[inst->issueportid] = 0;
    }

    iqstats->canceledInst++;
}

bool
IssueQue::configureDecoupledPorts()
{
    for (int pi = 0; pi < outports; ++pi) {
        const auto& opbits = portFuDescs[pi];
        const bool hasIntDiv = opbits.test(IntDivOp) && !opPipelined[IntDivOp];
        const bool hasFloatDiv =
            opbits.test(FloatDivOp) && !opPipelined[FloatDivOp];
        if (!hasIntDiv && !hasFloatDiv) {
            continue;
        }

        std::bitset<Num_OpClasses> divOps;
        divOps.set(IntDivOp, hasIntDiv);
        divOps.set(FloatDivOp, hasFloatDiv);
        divOps.set(FloatSqrtOp,
                   hasFloatDiv && opbits.test(FloatSqrtOp) &&
                       !opPipelined[FloatSqrtOp]);
        bool hasSibling = false;
        for (int op = 0; op < Num_OpClasses; ++op) {
            if (opbits.test(op) && opPipelined[op]) {
                hasSibling = true;
                break;
            }
        }
        if (!hasSibling) {
            continue;
        }

        panic_if(scheduleToExecDelay < 1,
                 "%s port %d: divider decoupling needs at least one issue stage",
                 iqname, pi);
        // Memory replays and variable-latency siblings have no predictable
        // output cycle. Only the supported scalar FU classes may share.
        auto supported = divOps;
        for (auto op : {IntAluOp, IntMultOp, No_OpClass, VectorConfigOp,
                        FloatAddOp, FloatMultOp, FloatMultAccOp, FloatMiscOp,
                        FloatCvtOp, FloatCmpOp, FloatMvOp, FloatSqrtOp}) {
            supported.set(op);
        }
        panic_if((opbits & ~supported).any(),
                 "%s port %d: unsupported sibling on decoupled divider port",
                 iqname, pi);
        for (int op = 0; op < Num_OpClasses; ++op) {
            if (!opbits.test(op) || divOps.test(op)) {
                continue;
            }
            const auto lat = scheduler->opExecTimeTable[op];
            panic_if(lat == 0 || lat >= 64,
                     "%s port %d: invalid sibling latency %u for %s", iqname, pi,
                     lat, enums::OpClassStrings[op]);
        }
        if (divPorts.empty()) {
            divPorts.resize(outports);
        }
        auto& port = divPorts[pi].emplace();
        port.divOps = divOps;
        DPRINTF(Schedule, "%s port %d: enabled decoupled divider port\n",
                iqname, pi);
    }
    if (!divPorts.empty()) {
        divStats = std::make_unique<DividerStats>(iqstats);
    }
    return !divPorts.empty();
}

bool
IssueQue::hasPendingDivGrants() const
{
    return std::any_of(divPorts.begin(), divPorts.end(), [](const auto& port) {
        return port && port->output.hasPending();
    });
}

bool
IssueQue::isDivStateDrained() const
{
    return std::all_of(divPorts.begin(), divPorts.end(), [](const auto& port) {
        return !port || (port->output.isDrained() && !port->tokenInst);
    });
}

void
IssueQue::recordStaleCompletionDiscard()
{
    assert(divStats);
    divStats->divStaleCompletionDiscard++;
}

void
IssueQue::releasePortReservation(const DynInstPtr& inst, bool rollback)
{
    if (!inst->divResGen) {
        return;
    }
    const int pi = inst->divResPortId;
    assert(isDecoupledPort(pi));
    releasePortReservation(*divPorts[pi],
                           {inst->threadNumber, inst->seqNum, inst->divResGen,
                            pi},
                           rollback);
    inst->divResGen = 0;
    inst->divResPortId = -1;
}

void
IssueQue::releasePortReservation(DivPort& port, const DivResOwner& owner,
                                 bool rollback)
{
    if (!rollback) {
        assert(port.output.owns(static_cast<uint64_t>(cpu->curCycle()), owner));
    }
    if (port.output.tokenOwner() == owner) {
        assert(port.tokenInst);
        if (port.output.hasPending()) {
            assert(rollback);
            port.tokenInst->instQueue->decWbOutstanding();
        }
        port.tokenInst = nullptr;
    }
    const bool released = port.output.release(owner);
    if (released) {
        if (rollback) {
            divStats->divReservationRollback++;
        }
        DPRINTF(Schedule,
                "%s port %d: released %s reservation for [sn:%llu] gen=%llu\n",
                iqname, owner.port, rollback ? "rollback" : "writeback",
                owner.seqNum, owner.generation);
    }
}

void
IssueQue::registerDivOutputGrant(const DynInstPtr& inst,
                                 uint64_t native_data_cycle)
{
    const int pi = inst->divResPortId;
    assert(isDecoupledDivOp(pi, inst->opClass()));
    auto& port = *divPorts[pi];
    const DivResOwner owner{inst->threadNumber, inst->seqNum, inst->divResGen,
                            pi};
    const bool isInt = inst->opClass() == IntDivOp;
    const bool accepted = port.output.request(owner, native_data_cycle, isInt);
    panic_if(port.tokenInst != inst || !accepted,
             "%s port %d: invalid divider grant request [sn:%llu] gen=%llu",
             iqname, pi, inst->seqNum, owner.generation);
    port.nativeDataCycle = native_data_cycle;
    DPRINTF(Schedule,
            "%s port %d: registered pending div grant [sn:%llu] gen=%llu "
            "nativeDataCycle=%llu preReserve=%d\n",
            iqname, pi, inst->seqNum, owner.generation, native_data_cycle,
            isInt);

    // Very short dividers can reach D-3 or D-2 at AtFU. Last cycle's
    // selections have already landed, and current selection is still ahead.
    const uint64_t now = static_cast<uint64_t>(cpu->curCycle());
    if (now + (isInt ? DividerOutput::IntReserveLead
                     : DividerOutput::GrantLead) >=
        native_data_cycle) {
        processDivOutputGrant(port, now);
    }
}

void
IssueQue::processDivOutputGrants()
{
    const uint64_t now = static_cast<uint64_t>(cpu->curCycle());
    for (auto& port : divPorts) {
        if (port && port->output.hasPending()) {
            processDivOutputGrant(*port, now);
        }
    }
}

void
IssueQue::processDivOutputGrant(DivPort& port, uint64_t now)
{
    const auto& inst = port.tokenInst;
    const auto owner = port.output.tokenOwner();
    assert(inst);
    if (inst->divResGen != owner.generation) {
        releasePortReservation(port, owner, /*rollback=*/true);
        return;
    }
    if (inst->isSquashed() || inst->canceled() ||
        (scheduler->enableFpSpecWakeup && !scheduler->fpExecutionReady(inst))) {
        // An older faulting producer will squash this work at the precise
        // trap. Retire its pending writeback charge and withhold the wake.
        // Keep the instruction alive while clearing port.tokenInst.
        const auto victim = inst;
        releasePortReservation(victim, /*rollback=*/true);
        return;
    }

    const uint64_t probe = port.output.probeCycle();
    const auto decision = port.output.arbitrate(now);
    if (decision.preReserved) {
        DPRINTF(Schedule,
                "%s port %d: [sn:%llu] pre-reserved wb cycle %llu at D-3\n",
                iqname, owner.port, inst->seqNum, probe);
    }
    if (decision.nativeConflict) {
        divStats->divOutputGrantConflict++;
        DPRINTF(Schedule,
                "%s port %d: [sn:%llu] output conflict at cycle %llu; "
                "retrying next cycle\n",
                iqname, owner.port, inst->seqNum, probe);
    }
    if (decision.grantedCycle) {
        const uint64_t grant = *decision.grantedCycle;
        const uint64_t delay = grant - port.nativeDataCycle;
        divStats->divOutputDelayDist.sample(delay);
        DPRINTF(Schedule,
                "%s port %d: granted div output [sn:%llu] at cycle %llu "
                "(native %llu, delay %llu)\n",
                iqname, owner.port, inst->seqNum, grant, port.nativeDataCycle,
                delay);
        inst->instQueue->scheduleDivCompletion(inst, Cycles(grant - now));
        scheduler->wakeUpFromDivGrant(inst, grant);
    }
}

bool
IssueQue::selectionDeferred(const DynInstPtr& inst) const
{
    return deferNewEnqueueSelection &&
           std::find(enqueuedThisCycle.begin(), enqueuedThisCycle.end(),
                     inst->seqNum) != enqueuedThisCycle.end();
}

uint64_t
IssueQue::siblingOutputCycle(const DynInstPtr& inst,
                             uint64_t selection_cycle) const
{
    return selection_cycle + scheduleToExecDelay +
           scheduler->getOutputDistance(inst);
}

bool
IssueQue::DivPort::independentOfDivider(const DynInstPtr& inst) const
{
    // Grant wakes may put a direct consumer on the ready list while the
    // token is still held. Do not attribute that wake to sibling overlap.
    assert(tokenInst);
    if (tokenInst->threadNumber != inst->threadNumber ||
        inst->seqNum < tokenInst->seqNum) {
        return true;
    }
    for (int d = 0; d < tokenInst->numDestRegs(); ++d) {
        const auto dst = tokenInst->renamedDestIdx(d);
        if (!dst->isFixedMapping()) {
            for (int i = 0; i < inst->numSrcRegs(); ++i) {
                if (inst->renamedSrcIdx(i) == dst) {
                    return false;
                }
            }
        }
    }
    return true;
}

void
IssueQue::sampleDivIssueOpportunity(int pi, const ReadyQue& ready)
{
    const auto& port = *divPorts[pi];
    assert(port.output.tokenBusy());
    divStats->divTokenBusyCycles++;

    bool sibling = false, divider = false;
    for (const auto& inst : ready) {
        if (inst->canceled() || selectionDeferred(inst)) {
            continue;
        }
        if (port.divOps.test(inst->opClass())) {
            divider = true;
        } else if (opPipelined[inst->opClass()]) {
            sibling = sibling || port.independentOfDivider(inst);
        }
        if (sibling && divider) {
            break;
        }
    }
    if (sibling) {
        divStats->divBusyReadySiblingCycles++;
    }
    if (divider) {
        divStats->divTokenDenied++;
    }
}

void
IssueQue::reserveDivPort(const DynInstPtr& inst, int pi)
{
    auto& port = *divPorts[pi];
    assert(!inst->divResGen);
    const uint64_t generation = ++scheduler->nextDivResGen;
    panic_if(!generation, "Divider reservation generation overflow");
    const DivResOwner owner{inst->threadNumber, inst->seqNum, generation, pi};
    const uint64_t now = static_cast<uint64_t>(cpu->curCycle());
    const bool isDiv = port.divOps.test(inst->opClass());
    const bool acquired =
        isDiv ? port.output.acquire(owner)
              : port.output.reserve(siblingOutputCycle(inst, now - 1), owner,
                                    !opPipelined[inst->opClass()]);
    panic_if(!acquired,
             "%s port %d: conflicting reservation [sn:%llu] gen=%llu", iqname,
             pi, inst->seqNum, generation);
    if (isDiv) {
        port.tokenInst = inst;
    }
    inst->divResGen = generation;
    inst->divResPortId = pi;
    DPRINTF(Schedule,
            "%s port %d: reserved output resources [sn:%llu] gen=%llu op=%s\n",
            iqname, pi, inst->seqNum, generation,
            enums::OpClassStrings[inst->opClass()]);
}

void
IssueQue::selectInst()
{
    selectQ.clear();
    for (int pi = 0; pi < outports; pi++) {
        auto readyQ = readyQs[pi];
        for (auto it = readyQ->begin(); it != readyQ->end(); ++it) {
            DPRINTF(Schedule, "readyQ for port %d has [sn:%llu] %s [tid:%u]\n", pi, (*it)->seqNum,
                    (*it)->genDisassembly(), (*it)->threadNumber);
        }

        const auto *port = isDecoupledPort(pi) ? &*divPorts[pi] : nullptr;
        const bool divBusy = port && port->output.tokenBusy();
        const uint64_t curCycle =
            port ? static_cast<uint64_t>(cpu->curCycle()) : 0;
        if (divBusy) {
            sampleDivIssueOpportunity(pi, *readyQ);
        }

        selector->begin(readyQ);
        for (auto it = selector->select(readyQ->begin(), pi); it != readyQ->end(); it = selector->select(it, pi)) {
            auto& inst = *it;
            if (inst->canceled()) {
                inst->clearInReadyQ();
                it = readyQ->erase(it);
                continue;
            }

            // The dispatch input becomes selectable only after the enqueue
            // register boundary. Resident entries keep their wakeup timing.
            if (selectionDeferred(inst)) {
                DPRINTF(Schedule, "[sn:%llu] defer selection after enqueue\n",
                        inst->seqNum);
                ++it;
                continue;
            }

            bool canSelect;
            if (!port) {
                const uint32_t lat = scheduler->getOutputDistance(inst);
                const uint64_t busy_bit = (lat > 63 ? -1 : (1llu << lat));
                canSelect = !(portBusy[pi] & busy_bit);
            } else if (port->divOps.test(inst->opClass())) {
                canSelect = !divBusy && !port->output.portLocked();
            } else {
                canSelect = port->output.canReserve(
                    siblingOutputCycle(inst, curCycle),
                    !opPipelined[inst->opClass()]);
            }

            if (canSelect) {
                DPRINTF(Schedule, "[sn %ld] was selected\n", inst->seqNum);
                // get regfile write port
#if GEM5_ENABLE_MATRIX
                unsigned rMiscWrIdx = 0;
#endif
                for (int i = 0; i < inst->numDestRegs(); i++) {
                    auto pdst = inst->renamedDestIdx(i);
                    if (pdst->isFixedMapping()) [[unlikely]]
                        continue;
                    std::pair<int, int> rfTypePortId;
                    // write port is point to point with dstid
                    if (pdst->isIntReg() && intWrRfTPI[pi].size() > i) {
                        rfTypePortId = intWrRfTPI[pi][i];
                        scheduler->useRfWrPort(inst, pdst, rfTypePortId.first, rfTypePortId.second);
#if GEM5_ENABLE_MATRIX
                    } else if (pdst->is(RMiscRegClass) &&
                               rMiscWrRfTPI[pi].size() > rMiscWrIdx) {
                        rfTypePortId = rMiscWrRfTPI[pi][rMiscWrIdx++];
                        scheduler->useRfWrPort(
                            inst, pdst, rfTypePortId.first, rfTypePortId.second);
#endif
                    }
                }


                // get regfile read port
#if GEM5_ENABLE_MATRIX
                unsigned rMiscRdIdx = 0;
#endif
                for (int i = 0; i < inst->numSrcRegs(); i++) {
                    PhysRegIdPtr psrc = inst->renamedSrcIdx(i);
                    if (psrc->isFixedMapping())
                        continue;
                    std::pair<int, int> rfTypePortId;
                    // read port is point to point with srcid
                    if (psrc->isIntReg() && intRdRfTPI[pi].size() > i) {
                        // TX dynamic port optimization: src1 can borrow src0's port if src0 is in regcache
                        if (enableMainRdpOpt && i == 1 &&
                            scheduler->containsRegCache(
                                inst, inst->renamedSrcIdx(0))) {
                            rfTypePortId = intRdRfTPI[pi][0]; // borrow src0's port
                        } else {
                            rfTypePortId = intRdRfTPI[pi][i];
                        }
                        scheduler->useRfRdPort(inst, psrc, rfTypePortId.first, rfTypePortId.second);
                    } else if (psrc->isFloatReg() && fpRdRfTPI[pi].size() > i) {
                        rfTypePortId = fpRdRfTPI[pi][i];
                        scheduler->useRfRdPort(inst, psrc, rfTypePortId.first, rfTypePortId.second);
#if GEM5_ENABLE_MATRIX
                    } else if (psrc->is(RMiscRegClass) &&
                               rMiscRdRfTPI[pi].size() > rMiscRdIdx) {
                        rfTypePortId = rMiscRdRfTPI[pi][rMiscRdIdx++];
                        scheduler->useRfRdPort(
                            inst, psrc, rfTypePortId.first, rfTypePortId.second);
#endif
                    }
                }

                scheduler->fpSelected(inst, pi);
                selectQ.push_back({static_cast<uint32_t>(pi), inst,
                                   inst->fpWakeAttempt,
                                   divBusy && port->independentOfDivider(inst)});
                inst->clearInReadyQ();
                readyQ->erase(it);
                break;
            } else {
                iqstats->portBusy[pi]++;
                if (scheduler->enableFpSpecWakeup && scheduler->fpProducer(inst))
                    scheduler->stats.fpOutputConflicts++;
            }

            it++;
        }
    }
    if (auto *dip = cpu->getDip(); dip && dip->samplingDue()) {
        for (auto it = readyQs.begin(); it != readyQs.end(); ++it) {
            if (std::find(readyQs.begin(), it, *it) != it) {
                continue;
            }
            for (const auto& inst : **it) {
                if (inst->isControl() && !inst->canceled() &&
                    !inst->isSquashed() &&
                    !selectionDeferred(inst)) {
                    dip->readyBranchWaiting();
                }
            }
        }
    }
}

void
IssueQue::scheduleInst()
{
    // here is issueStage 0
    for (auto& info : selectQ) {
        auto& pi = info.first;  // issue port id
        auto& inst = info.second;
        if (scheduler->enableFpSpecWakeup &&
            info.attempt != inst->fpWakeAttempt) {
            inst->clearArbFailed();
            continue;
        }
        const bool decoupled = isDecoupledPort(pi);
        if (inst->canceled()) {
            DPRINTF(Schedule, "[sn:%llu] was canceled\n", inst->seqNum);
        } else if (inst->arbFailed()) {
            DPRINTF(Schedule, "[sn:%llu] arbitration failed, retry\n", inst->seqNum);
            iqstats->arbFailed++;
            scheduler->fpArbitrationFailed(inst);
            assert(inst->readyToIssue());

            READYQ_PUSH(inst);
        } else [[likely]] {
            DPRINTF(Schedule, "[sn:%llu] no conflict, scheduled\n", inst->seqNum);
            iqstats->portissued[pi]++;
            inst->setScheduled();
            inst->issueportid = pi;

            if (decoupled) {
                reserveDivPort(inst, pi);
            } else if (!opPipelined[inst->opClass()]) {
                portBusy[pi] = -1ll;
            } else if (scheduler->getOutputDistance(inst) > 1 && inst->numDestRegs() > 0) {
                portBusy[pi] |= 1ll << scheduler->getOutputDistance(inst);
            }

            toIssue->push(inst, info.independentDivSibling);
            scheduler->fpPublished(inst);
            scheduler->specWakeUpDependents(inst, this);
            cpu->perfCCT->updateInstPos(inst->seqNum, PerfRecord::AtIssueArb);
        }
        inst->clearArbFailed();
    }
}

void
IssueQue::tick()
{
    iqstats->avgInsts = instNum;

    if (instNumInsert > 0) {
        iqstats->insertDist[instNumInsert]++;
    }
    instNumInsert = 0;
    enqueuedThisCycle.clear();

    scheduleInst();
    processVectorReadyQ();
    inflightIssues.advance();

    for (auto& t : portBusy) {
        t = t >> 1;
    }
}

bool
IssueQue::ready(ThreadID tid)
{
    bool bwFull = instNumInsert >= inports;
    bool globalFull = (instNum >= iqsize) || (replayQ.size() > replayQsize);
    if (bwFull) {
        DPRINTF(Schedule, "can't insert more due to inports exhausted\n");
    }
    if (globalFull) {
        DPRINTF(Schedule, "has full!\n");
    }
    if (bwFull || globalFull) {
        return false;
    }

    if (smtIQPolicy == SMTQueuePolicy::Watermark) {
        uint64_t reserved = 0;
        for (int t = 0; t < numThreads; ++t) {
            if (t != tid) {
                reserved += std::max(
                    static_cast<uint64_t>(smtIQWatermark),
                    static_cast<uint64_t>(threadEntries[t]));
            }
        }
        const uint64_t size = static_cast<uint64_t>(iqsize);
        const uint64_t limit = reserved < size ? size - reserved : 0;
        return threadEntries[tid] < limit;
    }
    return true;
}

void
IssueQue::insert(const DynInstPtr& inst)
{
    assert(instNum < iqsize);
    (*instNumClassify[inst->opClass()])++;
    instNum++;
    instNumInsert++;
    threadEntries[inst->threadNumber]++;
    if (deferNewEnqueueSelection) {
        enqueuedThisCycle.push_back(inst->seqNum);
    }

    cpu->perfCCT->updateInstPos(inst->seqNum, PerfRecord::AtIssueQue);

    DPRINTF(Schedule, "[tid:%u] [sn:%llu] %s insert into %s\n", inst->threadNumber, inst->seqNum, enums::OpClassStrings[inst->opClass()], iqname);
    selector->allocate(inst);
    inst->issueQue = this;
    instList.emplace_back(inst);
    if (hasInstsCounter()) {
        incInIQInstsCounter(inst->threadNumber);
    }
    scheduler->fpInsert(inst);
    bool addToDepGraph = false;
    for (int i = 0; i < inst->numSrcRegs(); i++) {
        auto src = inst->renamedSrcIdx(i);
        if (!inst->readySrcIdx(i) && !src->isFixedMapping()) {
            if (scheduler->scoreboard[src->flatIndex()]) {
                inst->markSrcRegReady(i);
            } else {
                if (scheduler->earlyScoreboard[src->flatIndex()]) {
                    inst->markSrcRegReady(i);
                }
                DPRINTF(Schedule, "[sn:%llu] src p%d add to depGraph\n", inst->seqNum, src->flatIndex());
                subDepGraph[src->flatIndex()].push_back({i, inst});
                addToDepGraph = true;
            }
        }
    }

    if (!addToDepGraph) {
        assert(inst->readyToIssue());
    }


    /** For memory-related instructions, memory dependency prediction is
     * used to determine whether they can be out of order execution.
     * -- pass the dependency check: instruction can be schedule.
     * -- failed in dependency check: schedule in the store address be computered.
     */
    if (inst->isMemRef()) {
        // insert and check memDep
        scheduler->memDepUnit[inst->threadNumber].insert(
            inst, cpu->getDecode()->getBranchHistory(inst->threadNumber));
    } else {
        addIfReady(inst);
    }
}

void
IssueQue::insertNonSpec(const DynInstPtr& inst)
{
    DPRINTF(Schedule, "[sn:%llu] insertNonSpec into %s\n", inst->seqNum, iqname);
    inst->issueQue = this;
    if (inst->isMemRef()) {
        scheduler->memDepUnit[inst->threadNumber].insertNonSpec(inst);
    }
}

DynInstPtr
IssueQue::popReadyVectorInst()
{
    assert(vectorDelayedReadyQ.size() == vectorDelayedReadyQReplay.size());
    while (!vectorDelayedReadyQ.empty() && !vectorDelayedReadyQReplay.empty()) {
        auto inst = vectorDelayedReadyQ.front();
        vectorDelayedReadyQ.pop();
        vectorDelayedReadyQReplay.pop();

        if (!inst) {
            continue;
        }

        vectorReadyQSeqs.erase(inst->seqNum);

        if (inst->isSquashed()) {
            continue;
        }

        scheduleVectorReadyQEvent();
        return inst;
    }

    scheduleVectorReadyQEvent();
    return nullptr;
}

void
IssueQue::doCommit(const InstSeqNum seqNum, ThreadID tid)
{
    for (auto it = instList.begin(); it != instList.end();) {
        const auto &inst = *it;
        // Without the dispatch stage, insertion order is monotonic per thread.
        if (orderedDispatch && inst->threadNumber == tid && inst->seqNum > seqNum) {
            break;
        }
        if (inst->threadNumber == tid && inst->seqNum <= seqNum) {
            assert(inst->isIssued());
            assert(inst->divResGen == 0);
            scheduler->fpForget(inst);
            vectorReadyQSeqs.erase(inst->seqNum);
            eraseVectorSplitBlocker(inst->seqNum);
            it = instList.erase(it);
        } else {
            ++it;
        }
    }
    // while (!instList.empty() && instList.front()->seqNum <= seqNum) {
    //     assert(instList.front()->isIssued());
    //     vectorReadyQSeqs.erase(instList.front()->seqNum);
    //     instList.pop_front();
    // }
}

void
IssueQue::doSquash(SquashInfo squashInfo)
{
    for (auto it = instList.begin(); it != instList.end();) {
        if (((*it)->seqNum > squashInfo.squashSn) && ((*it)->threadNumber == squashInfo.squashTid)) {
            scheduler->fpCancel(*it, true);
            scheduler->fpForget(*it);
            if ((*it)->divResGen != 0) {
                releasePortReservation(*it, /*rollback=*/true);
            }
            if (!(*it)->isIssued()) {
                if (hasInstsCounter()) {
                    decInIQInstsCounter((*it)->threadNumber);
                }
                POPINST((*it));
                (*it)->setIssued();
            }
            if ((*it)->isScheduled() && (*it)->issueportid >= 0 &&
                !opPipelined[(*it)->opClass()] &&
                !isDecoupledPort((*it)->issueportid)) {
                portBusy.at((*it)->issueportid) = 0;
            }

            (*it)->setSquashedInIQ();
            (*it)->setCanCommit();
            (*it)->clearScheduled();
            (*it)->setCancel();
            vectorReadyQSeqs.erase((*it)->seqNum);
            eraseVectorSplitBlocker((*it)->seqNum);
            it = instList.erase(it);
            assert(instList.size() >= instNum);
        } else {
            it++;
        }
    }

    for (int i = 0; i <= getIssueStages(); i++) {
        int size = inflightIssues[-i].size;
        for (int j = 0; j < size; j++) {
            auto& inst = inflightIssues[-i].insts[j];
            if (inst && inst->isSquashed() && (inst->threadNumber == squashInfo.squashTid)) {
                inst = nullptr;
            }
        }
    }

    // clear in depGraph
    for (auto& entrys : subDepGraph) {
        for (auto it = entrys.begin(); it != entrys.end();) {
            if ((*it).second->isSquashed() && ((*it).second->threadNumber == squashInfo.squashTid)) {
                it = entrys.erase(it);
            } else {
                it++;
            }
        }
    }

    for (const auto &port : divPorts) {
        panic_if(port && port->output.hasYounger(squashInfo.squashTid,
                                                 squashInfo.squashSn),
                 "%s: leaked divider/output reservation after squash of "
                 "thread %u past [sn:%llu]", iqname, squashInfo.squashTid,
                 squashInfo.squashSn);
    }

    scheduleVectorReadyQEvent();
}

void
IssueQue::incInIQInstsCounter(ThreadID tid)
{
    if (instsCounter) {
        instsCounter->incCounter(tid);
        DPRINTF(Schedule, "Thread %d: incInIQInstsCounter to %d\n", tid, instsCounter->getCounter(tid));
    }
    if (iqstats) {
        iqstats->instsNum[tid]++;
    }
}

void
IssueQue::decInIQInstsCounter(ThreadID tid)
{
    if (instsCounter) {
        instsCounter->decCounter(tid);
        DPRINTF(Schedule, "Thread %d: decInIQInstsCounter to %d\n", tid, instsCounter->getCounter(tid));
    }
}

Scheduler::SpecWakeupCompletion::SpecWakeupCompletion(const DynInstPtr& inst, IssueQue* to,
                                                      PendingWakeEventsType* owner)
    : Event(Stat_Event_Pri, AutoDelete), inst(inst), owner(owner),
      to_issue_queue(to), attempt(inst->fpWakeAttempt), divResGen(inst->divResGen)
{
}

void
Scheduler::SpecWakeupCompletion::process()
{
    // Reject stale notifications even when FP speculative wakeup is disabled.
    if (!inst->isSquashed() && !inst->canceled() &&
        inst->fpWakeAttempt == attempt &&
        (!divResGen || divResGen == inst->divResGen)) {
        to_issue_queue->wakeUpDependents(inst, true);
    }
    auto it = owner->find(inst->seqNum);
    if (it != owner->end()) {
        it->second.erase(this);
        if (it->second.empty())
            owner->erase(it);
    }
}

const char*
Scheduler::SpecWakeupCompletion::description() const
{
    return "Spec wakeup completion";
}

Scheduler::SchedulerStats::SchedulerStats(statistics::Group* parent)
    : statistics::Group(parent),
      ADD_STAT(fpM2Hits, statistics::units::Count::get(), "FP M2 source wakes"),
      ADD_STAT(fpM4Hits, statistics::units::Count::get(), "FP M4 addend wakes"),
      ADD_STAT(fpM4ArbFailed, statistics::units::Count::get(), "FP M4 endpoint arbitration losses"),
      ADD_STAT(fpConfirmFailed, statistics::units::Count::get(), "FP confirmation failures before IQ release"),
      ADD_STAT(fpRetries, statistics::units::Count::get(), "FP local replay attempts"),
      ADD_STAT(fpOutputConflicts, statistics::units::Count::get(), "FP output reservation conflicts"),
      ADD_STAT(fpStatePeak, statistics::units::Count::get(), "Peak live FP instruction records"),
      ADD_STAT(exec_stall_cycle, "SUM(OpsExecuted[= FEW])"),
      ADD_STAT(memstall_any_load,
               "Cycles with no uops executed and at least X in-flight load that is not completed yet"),
      ADD_STAT(memstall_any_store, "Cycles with few uops executed and no more stores can be issued"),
      ADD_STAT(memstall_l1miss,
               "Cycles with no uops executed and at least X in-flight load that has missed the L1-cache"),
      ADD_STAT(memstall_l2miss,
               "Cycles with no uops executed and at least X in-flight load that has missed the L2-cache"),
      ADD_STAT(memstall_l3miss,
               "Cycles with no uops executed and at least X in-flight load that has missed the L3-cache"),
      ADD_STAT(lldpWakeups, statistics::units::Count::get(),
               "IQ source operands successfully woken"),
      ADD_STAT(lldpChains, statistics::units::Count::get(),
               "Complete load-arithmetic-load dependency chains"),
      ADD_STAT(lldpSingleSrcImmediateArithmetic,
               statistics::units::Count::get(),
               "Single-source immediate occurrences summed over complete LLDP chains"),
      ADD_STAT(lldpDualSrcRegisterArithmetic,
               statistics::units::Count::get(),
               "Dual-register occurrences summed over complete LLDP chains"),
      ADD_STAT(lldpChainLengths, statistics::units::Count::get(),
               "Complete LLDP chains by length"),
      ADD_STAT(lldpArithmeticTypes, statistics::units::Count::get(),
               "Arithmetic operation classes in LLDP chains")
{
    lldpChainLengths.init(1, 64, 1).flags(statistics::nozero);
    lldpArithmeticTypes.init(5).flags(statistics::nozero);
    const char *names[] = {"add_sub", "shift", "logic", "mul_div", "other"};
    for (unsigned i = 0; i < 5; ++i)
        lldpArithmeticTypes.subname(i, names[i]);
}

bool
Scheduler::disp_policy::operator()(IssueQue* a, IssueQue* b) const
{
    // initNum smaller first
    int p0 = *a->instNumClassify[disp_op];
    int p1 = *b->instNumClassify[disp_op];
    return p0 < p1;
}

Scheduler::Scheduler(const SchedulerParams& params)
    : SimObject(params),
      old_disp(params.useOldDisp),
      intRegfileBanks(params.intRegfileBanks),
      stats(this),
      issueQues(params.IQs),
      enableFpSpecWakeup(params.enableFpSpecWakeup),
      enableFpDivSqrtPipelining(params.enableFpDivSqrtPipelining)
{
    dispTable.resize(MaxThreads, std::vector<IQGroup>(enums::OpClass::Num_OpClass));
    opExecTimeTable.resize(enums::OpClass::Num_OpClass, 1);
    opPipelined.resize(enums::OpClass::Num_OpClass, false);

    boost::dynamic_bitset<> opChecker(enums::Num_OpClass, 0);
    std::vector<int> rdRfportChecker(MAXVAL_TYPEPORTID, 0);
    std::vector<int> wrRfportChecker(MAXVAL_TYPEPORTID, 0);
    int maxRdTypePortId = 0;
    int maxWrTypePortId = 0;
    int nextLoadPipeId = 0;
    for (int i = 0; i < issueQues.size(); i++) {
        issueQues[i]->setIQID(i);
        issueQues[i]->scheduler = this;
        combinedFus += issueQues[i]->outports;

        unsigned iq_load_ports = 0;
        unsigned iq_store_ports = 0;
        for (const auto& opbits : issueQues[i]->portFuDescs) {
            bool is_load = false;
            bool is_store = opbits.test(StoreDataOp);
            for (int op = static_cast<int>(MemReadOp);
                 op <= static_cast<int>(VectorWholeRegisterLoadOp); ++op) {
                if (opbits.test(op)) {
                    is_load = true;
                    break;
                }
            }
            for (int op = static_cast<int>(MemWriteOp);
                 op <= static_cast<int>(VectorWholeRegisterStoreOp); ++op) {
                if (opbits.test(op)) {
                    is_store = true;
                    break;
                }
            }
            if (is_load) {
                ++iq_load_ports;
            }
            if (is_store) {
                ++iq_store_ports;
            }
        }
        panic_if(iq_load_ports != static_cast<unsigned>(issueQues[i]->numLoadPipe),
                 "%s: derived load ports (%u) != IssueQue load pipes (%d)\n",
                 issueQues[i]->getName(), iq_load_ports,
                 issueQues[i]->numLoadPipe);
        if (iq_load_ports > 0) {
            issueQues[i]->loadPipeId = nextLoadPipeId++;
        }
        loadPipeCount += iq_load_ports;
        storePipeCount += iq_store_ports;
        panic_if(issueQues[i]->fuDescs.size() == 0, "Empty config IssueQue: " + issueQues[i]->getName());
        std::bitset<Num_OpClasses> registeredOpClasses;
        for (auto fu : issueQues[i]->fuDescs) {
            for (auto op : fu->opDescList) {
                opExecTimeTable[op->opClass] = op->opLat;
                opPipelined[op->opClass] = op->pipelined;
                if (!registeredOpClasses.test(op->opClass)) {
                    if (params.enableSpMT) {
                        dispTable[i % 2][op->opClass].push_back(issueQues[i]);
                    } else {
                        for (int j = 0; j < MaxThreads; j++) {
                            dispTable[j][op->opClass].push_back(issueQues[i]);
                        }
                    }
                    registeredOpClasses.set(op->opClass);
                }
                opChecker.set(op->opClass);
            }
        }

        // read port check
        for (auto& rfTypePortId : issueQues[i]->intRdRfTPI) {
            for (auto& typePortId : rfTypePortId) {
                maxRdTypePortId = std::max(maxRdTypePortId, typePortId.first);
                rdRfportChecker[typePortId.first] += 1;
            }
        }
        for (auto& rfTypePortId : issueQues[i]->fpRdRfTPI) {
            for (auto& typePortId : rfTypePortId) {
                maxRdTypePortId = std::max(maxRdTypePortId, typePortId.first);
                rdRfportChecker[typePortId.first] += 1;
            }
        }
#if GEM5_ENABLE_MATRIX
        for (auto& rfTypePortId : issueQues[i]->rMiscRdRfTPI) {
            for (auto& typePortId : rfTypePortId) {
                maxRdTypePortId = std::max(maxRdTypePortId, typePortId.first);
                rdRfportChecker[typePortId.first] += 1;
            }
        }
#endif

        // write port check
        for (auto& rfTypePortId : issueQues[i]->intWrRfTPI) {
            for (auto& typePortId : rfTypePortId) {
                maxWrTypePortId = std::max(maxWrTypePortId, typePortId.first);
                wrRfportChecker[typePortId.first] += 1;
            }
        }
#if GEM5_ENABLE_MATRIX
        for (auto& rfTypePortId : issueQues[i]->rMiscWrRfTPI) {
            for (auto& typePortId : rfTypePortId) {
                maxWrTypePortId = std::max(maxWrTypePortId, typePortId.first);
                wrRfportChecker[typePortId.first] += 1;
            }
        }
#endif
    }

    // check whether equality
    if (params.enableSpMT) {
        for (auto opClass = 0; opClass < enums::OpClass::Num_OpClass; opClass++) {
            bool check_fail = false;
            if (dispTable[0][opClass].size() != dispTable[1][opClass].size()) {
                check_fail = true;
            }
            for (int j = 0; j < dispTable[0][opClass].size() && !check_fail; j++) {
                if (dispTable[0][opClass][j]->getId() + 1 != dispTable[1][opClass][j]->getId()) {
                    check_fail = true;
                    break;
                }
            }
            if (check_fail) {
                std::string tid0_str, tid1_str;
                for (size_t k = 0; k < dispTable[0][opClass].size(); k++) {
                    tid0_str += std::to_string(dispTable[0][opClass][k]->getId()) + " ";
                }
                for (size_t k = 0; k < dispTable[1][opClass].size(); k++) {
                    tid1_str += std::to_string(dispTable[1][opClass][k]->getId()) + " ";
                }
                panic("unexpected dispTable in opClass:%d, tid0 IQs: [%s], tid1 IQs: [%s]\n",
                        opClass, tid0_str.c_str(), tid1_str.c_str());
            }
        }
    }

    DPRINTF(Schedule, "Derived LSQ pipes from scheduler: load=%u store=%u\n",
            loadPipeCount, storePipeCount);
    maxRdTypePortId += 1;
    maxWrTypePortId += 1;
    assert(maxRdTypePortId <= MAXVAL_TYPEPORTID);
    assert(maxWrTypePortId <= MAXVAL_TYPEPORTID);

    rdRfPortOccupancy.resize(intRegfileBanks);
    for (int i = 0; i < intRegfileBanks; i++) {
        rdRfPortOccupancy[i].resize(maxRdTypePortId, {nullptr, 0});
    }
    wrRfPortOccupancy.resize(maxWrTypePortId, {nullptr, 0, 0});


    // dispatch distance counter allocate
    dispOpdist.resize(MaxThreads,
                      std::vector<uint8_t*>(Num_OpClasses, nullptr));
    // Keep counter addresses stable when SpMT allocates two per group.
    totalDispCounter.reserve(Num_OpClasses * (params.enableSpMT ? 2 : 1));
    std::vector<std::vector<OpClass>> reuse_table;
    std::vector<int> reuse_group(Num_OpClasses, -1);
    for (int i = 0; i < Num_OpClasses; i++) {
        bool counter_reuse = false;
        int reuse_op = 0;
        for (int j = 0; j < i; j++) {
            if (dispTable[0][i] == dispTable[0][j]) {
                counter_reuse = true;
                reuse_op = j;  // op "i" can reuse the "j" counter
                break;
            }
        }

        if (counter_reuse && dispOpdist[0][reuse_op]) {
            for (int tid = 0; tid < MaxThreads; tid++) {
                dispOpdist[tid][i] = dispOpdist[tid][reuse_op];
            }
            assert(reuse_group[reuse_op] != -1);
            reuse_group[i] = reuse_group[reuse_op];
        } else {
            if (params.enableSpMT) {
                totalDispCounter.push_back(0);
                dispOpdist[0][i] = &totalDispCounter.back();
                totalDispCounter.push_back(0);
                dispOpdist[1][i] = &totalDispCounter.back();
            } else {
                totalDispCounter.push_back(0);
                for (int tid = 0; tid < MaxThreads; tid++) {
                    dispOpdist[tid][i] = &totalDispCounter.back();
                }
            }
            reuse_group[i] = reuse_table.size();
            reuse_table.push_back(std::vector<OpClass>());
        }
        reuse_table[reuse_group[i]].push_back((OpClass)i);
    }

    for (auto it : reuse_table) {
        std::cout << "Dispatch Grouping: ";
        for (auto op : it) {
            std::cout << enums::OpClassStrings[op] << " ";
        }
        std::cout << std::endl;
    }

    // Set TX dynamic read port optimization for all IssueQues
    setMainRdpOpt(params.enableMainRdpOpt);

    if (opChecker.count() != enums::Num_OpClass) {
        for (int i = 0; i < enums::Num_OpClass; i++) {
            if (!opChecker[i]) {
                warn("No config for opClass: %s\n", enums::OpClassStrings[i]);
            }
        }
    }

    wakeMatrix.resize(issueQues.size());
    auto findIQbyname = [this](std::string name) -> IssueQue* {
        IssueQue* ret = nullptr;
        for (auto it : this->issueQues) {
            if (it->getName().compare(name) == 0) {
                if (ret) {
                    panic("has duplicate IQ name: %s\n", name);
                }
                ret = it;
            }
        }
        warn_if(!ret, "can't find IQ by name: %s\n", name);
        return ret;
    };
    if (params.xbarWakeup) {
        for (auto srcIQ : issueQues) {
            for (auto dstIQ : issueQues) {
                wakeMatrix[srcIQ->getId()].push_back(dstIQ);
                DPRINTF(Schedule, "build wakeup channel: %s -> %s\n", srcIQ->getName(), dstIQ->getName());
            }
        }
    } else {
        for (auto it : params.specWakeupNetwork) {
            for (auto src : it->srcIQs) {
                auto srcIQ = findIQbyname(src);
                if (srcIQ) {
                    for (auto dstIQname : it->dstIQs) {
                        auto dstIQ = findIQbyname(dstIQname);
                        if (dstIQ) {
                            wakeMatrix[srcIQ->getId()].push_back(dstIQ);
                            DPRINTF(Schedule, "build wakeup channel: %s -> %s\n", srcIQ->getName(), dstIQ->getName());
                        }
                    }
                }
            }
        }
    }

    for (int i = 0; i < MaxThreads; i++) {
        assert(dispTable[i][MemWriteOp].size() == dispTable[i][StoreDataOp].size());
    }

    dispSeqVec.resize(64);
}

/** Connect the CPU, LSQ, and IEW stage and initialize issue-queue CPU bindings. */
void
Scheduler::setCPU(CPU* cpu, LSQ* lsq, IEW* iew)
{
    this->cpu = cpu;
    this->lsq = lsq;
    this->iew = iew;
    const auto& cpuParams =
        dynamic_cast<const BaseO3CPUParams&>(cpu->params());
#if GEM5_ENABLE_MATRIX
    if (cpuParams.enableMatrixBackend) {
        for (OpClass op : {MatrixIntOp, MatrixReleaseOp, MatrixCsrOp,
                           MatrixMmaOp, MatrixArithOp, MatrixSyncOp,
                           MatrixMemOp}) {
            fatal_if(dispTable[0][op].empty(),
                     "Matrix backend requires an issue queue for %s",
                     enums::OpClassStrings[op]);
        }
    }
#endif
    smtIQPolicy = cpuParams.smtIQPolicy;
    enableSpMT = cpuParams.enableSpMT;
    if (enableSpMT) {
        panic_if(cpuParams.numThreads != 2,
                 "enableSpMT requires exactly two hardware threads, got %u",
                 cpuParams.numThreads);
        panic_if(cpuParams.numPhysIntRegs % 2 != 0,
                 "enableSpMT requires an even number of integer physical "
                 "registers, got %u", cpuParams.numPhysIntRegs);
        panic_if((cpuParams.numPhysIntRegs / intRegfileBanks) % 2 != 0,
                 "enableSpMT requires an even number of integer physical "
                 "registers per bank, got %u", 
                 cpuParams.numPhysIntRegs / intRegfileBanks);
        spmtIntRegsPerThread = cpuParams.numPhysIntRegs / 2;
    }
    panic_if(enableFpSpecWakeup &&
                 (opExecTimeTable[FloatMultOp] != 3 ||
                  opExecTimeTable[FloatMultAccOp] != 4 ||
                  !opPipelined[FloatMultOp] || !opPipelined[FloatMultAccOp]),
             "FP speculative wakeup requires three-cycle pipelined FMUL and "
             "four-cycle pipelined FMA");
    if (enableFpDivSqrtPipelining) {
        opPipelined[FloatDivOp] = true;
        opPipelined[FloatSqrtOp] = true;
    }
    decoupledIQs.clear();
    for (auto it : issueQues) {
        if (enableFpDivSqrtPipelining) {
            // Keep IQ reservations and scheduler wakeups on the same policy.
            for (auto op : {FloatDivOp, FloatSqrtOp}) {
                if (it->readyQclassify[op]) {
                    it->opPipelined[op] = true;
                }
            }
        }
        panic_if(enableFpSpecWakeup && it->getIssueStages() != 2 &&
                     (it->readyQclassify[FloatMultOp] || it->readyQclassify[FloatMultAccOp] ||
                      it->readyQclassify[FloatAddOp] || it->readyQclassify[FloatDivOp] ||
                      it->readyQclassify[FloatCmpOp] || it->readyQclassify[FloatCvtOp] ||
                      it->readyQclassify[FloatMvOp] || it->readyQclassify[FloatMiscOp] ||
                      it->readyQclassify[FloatSqrtOp]),
                 "FP speculative wakeup requires two issue stages");
        it->setCPU(cpu);
        it->selector->setparent(this, it);
        if (it->configureDecoupledPorts()) {
            decoupledIQs.push_back(it);
        }
    }
}

void
Scheduler::resetDepGraph(uint64_t numPhysRegs)
{
    scoreboard.resize(numPhysRegs, true);
    bypassScoreboard.resize(numPhysRegs, true);
    earlyScoreboard.resize(numPhysRegs, true);
    for (auto it : issueQues) {
        it->resetDepGraph(numPhysRegs);
    }
}

void
Scheduler::setAllScoreBoard(PhysRegIdPtr reg) {
    scoreboard[reg->flatIndex()] = true;
    bypassScoreboard[reg->flatIndex()] = true;
    earlyScoreboard[reg->flatIndex()] = true;
}

void
Scheduler::addToFU(const DynInstPtr& inst)
{
#if TRACING_ON
    inst->issueTick = curTick() - inst->fetchTick;
#endif
    inst->clearCancel();
    DPRINTF(Schedule, "%s [sn:%llu] add to FUs\n", enums::OpClassStrings[inst->opClass()], inst->seqNum);
    if (inst->isLoad() && !inst->isSquashed() && !inst->lldpIssued) {
        inst->lldpIssued = true;
        auto &meta = *inst->xsMeta;
        meta.instAddr = inst->pcState().instAddr();
        meta.lldpContext = inst->contextId();
        meta.lldpChain = inst->lldpChain;
        meta.lldpLoadImm = inst->staticInst->supportsLldp() ?
            inst->staticInst->getImm() : 0;
        const std::string name = inst->staticInst->getName();
        meta.lldpLoad = inst->staticInst->supportsLldp() &&
            !inst->isVector() && !inst->isFloating() &&
            !inst->isAtomic() && !inst->isLoadReserved();
        meta.lldpSize = (name == "ld" || name == "c_ld" || name == "c_ldsp") ? 8 :
            (name == "lw" || name == "lwu" || name == "c_lw" || name == "c_lwsp") ? 4 :
            (name == "lh" || name == "lhu") ? 2 : (name == "lb" || name == "lbu") ? 1 : 0;
        meta.lldpSigned = name == "lb" || name == "lh" || name == "lw" ||
            name == "c_lw" || name == "c_lwsp";
        meta.lldpLoad &= meta.lldpSize != 0;
        if (meta.lldpChain.valid)
            cpu->ppLldpDependenceTrain->notify(inst->xsMeta);
    }
    instsToFu.push_back({inst, inst->fpWakeAttempt, inst->divResGen});
}

void
Scheduler::tick()
{
    // we need to update portBusy counter each cycle
    cpu->activateStage(CPU::IEWIdx);
    for (auto it : issueQues) {
        it->tick();
    }
}

/** Try late predictions, select and issue instructions, then record stall stats. */
void
Scheduler::issueAndSelect()
{
    fpProcessWakes();
    // must wait for all insts was issued
    iew->processLatePredictions();
    for (auto it : issueQues) {
        it->selectInst();
    }

    for (auto &it : rdRfPortOccupancy) {
        std::fill(it.begin(), it.end(), std::make_pair(nullptr, 0));
    }
    std::fill(wrRfPortOccupancy.begin(), wrRfPortOccupancy.end(), std::make_tuple(nullptr, 0, 0));

    for (auto iq : issueQues)
        iq->issueToFu();
    if (instsToFu.size() < intel_fewops) {
        stats.exec_stall_cycle++;
    }
    if (instsToFu.size() == 0) {
        int misslevel = lsq->anyInflightLoadsNotComplete();
        if (misslevel != 0)
            stats.memstall_any_load++;
        if ((misslevel & ((1 << 1) - 1)) == ((1 << 1) - 1))
            stats.memstall_l1miss++;
        if ((misslevel & ((1 << 2) - 1)) == ((1 << 2) - 1))
            stats.memstall_l2miss++;
        if ((misslevel & ((1 << 3) - 1)) == ((1 << 3) - 1))
            stats.memstall_l3miss++;
    } else if (instsToFu.size() < intel_fewops) {
        if (lsq->anyStoreNotExecute())
            stats.memstall_any_store++;
    }
}

/**
 * Collect eligible unissued loads and ask IEW to apply late predictions.
 * Snapshot the candidates before prediction can wake dependent instructions.
 */
void
Scheduler::lookahead(std::deque<DynInstPtr>& insts)
{
    if (old_disp) {
        // donothing
    } else {
        std::fill(totalDispCounter.begin(), totalDispCounter.end(), 0);
        int i = 0;
        for (auto& it : insts) {
            auto& iqs = dispTable[it->threadNumber][it->opClass()];
            std::sort(iqs.begin(), iqs.end(), disp_policy(it->opClass()));
            if (it->isSplitStoreAddr()) {
                auto& iqs = dispTable[it->threadNumber][StoreDataOp];
                std::sort(iqs.begin(), iqs.end(), disp_policy(StoreDataOp));
            }

            auto& counter = *dispOpdist[it->threadNumber][it->opClass()];
            dispSeqVec[i] = counter % iqs.size();
            counter++;
            i++;
        }
    }
}

bool
Scheduler::ready(const DynInstPtr& inst, int disp_seq)
{
    ThreadID tid = inst->threadNumber;
    if (inst->staticInst->isSplitStoreAddr() &&
        !ready(StoreDataOp, tid, disp_seq)) {
        return false;
    }

    auto& iqs = dispTable[inst->threadNumber][inst->opClass()];
    assert(!iqs.empty());

    if (old_disp) [[unlikely]] {
        for (auto iq : iqs) {
            if (iq->ready(tid)) {
                return true;
            }
        }
    } else {
        if (iqs[dispSeqVec.at(disp_seq)]->ready(tid)) {
            return true;
        }
    }

    DPRINTF(Schedule, "IQ not ready, opclass: %s\n", enums::OpClassStrings[inst->opClass()]);
    return false;
}

std::pair<int, uint8_t>
Scheduler::dispatchBlock(const DynInstPtr& inst, int disp_seq)
{
    const ThreadID tid = inst->threadNumber;
    const OpClass op = inst->isSplitStoreAddr() &&
        !ready(StoreDataOp, tid, disp_seq) ? StoreDataOp : inst->opClass();
    const auto& iqs = dispTable[tid][op];
    IssueQue* selected = old_disp ? nullptr : iqs[dispSeqVec.at(disp_seq)];
    uint8_t flags = 0;
    for (auto iq : iqs) {
        if (selected && iq != selected) {
            if (iq->ready(tid)) {
                flags |= Dip::IQReadyPeer;
            }
            continue;
        }
        uint8_t gates = 0;
        if (iq->instNumInsert >= iq->inports) gates |= Dip::IQInports;
        if (iq->instNum >= iq->iqsize) gates |= Dip::IQEntries;
        if (iq->replayQ.size() > iq->replayQsize) gates |= Dip::IQReplay;
        if (!gates && !iq->ready(tid)) gates |= Dip::IQQuota;
        flags |= gates;
    }
    return {selected ? selected->getId() : -1, flags};
}

bool
Scheduler::ready(OpClass op, ThreadID tid, int disp_seq)
{
    auto& iqs = dispTable[tid][op];
    assert(!iqs.empty());

    if (old_disp) {
        for (auto iq : iqs) {
            if (iq->ready(tid)) {
                return true;
            }
        }
    } else {
        if (iqs[dispSeqVec.at(disp_seq)]->ready(tid)) {
            return true;
        }
    }

    DPRINTF(Schedule, "IQ not ready, opclass: %s\n", enums::OpClassStrings[op]);
    return false;
}

DynInstPtr
Scheduler::getInstByDstReg(RegIndex flatIdx, ThreadID tid,
                           InstSeqNum consumerSeqNum)
{
    DynInstPtr candidate = nullptr;

    for (auto iq : issueQues) {
        for (auto &inst : iq->instList) {
            if (inst->threadNumber != tid || inst->seqNum >= consumerSeqNum) {
                continue;
            }
            for (int i = 0; i < inst->numDestRegs(); i++) {
                if (inst->renamedDestIdx(i)->flatIndex() != flatIdx) {
                    continue;
                }
                if (!candidate || inst->seqNum > candidate->seqNum) {
                    candidate = inst;
                }
            }
        }
    }

    return candidate;
}

void
Scheduler::addProducer(const DynInstPtr& inst)
{
    if (enableFpSpecWakeup) {
        for (int i = 0; i < inst->numDestRegs(); ++i) {
            auto reg = inst->renamedDestIdx(i);
            auto it = fpRegisters.find(reg->flatIndex());
            if (it != fpRegisters.end()) {
                fpWakeState.clearRegister(it->first, it->second);
                fpRegisters.erase(it);
            }
        }
    }
    DPRINTF(Schedule, "[sn:%llu] addProdecer\n", inst->seqNum);
    for (int i = 0; i < inst->numDestRegs(); i++) {
        auto dst = inst->renamedDestIdx(i);
        if (dst->isFixedMapping()) {
            continue;
        }
        scoreboard[dst->flatIndex()] = false;
        bypassScoreboard[dst->flatIndex()] = false;
        earlyScoreboard[dst->flatIndex()] = false;
        DPRINTF(Schedule, "mark scoreboard p%lu not ready\n", dst->flatIndex());
    }
}

void
Scheduler::insert(const DynInstPtr& inst, int disp_seq)
{
    if (inst->isSplitStoreAddr()) {
        // Split a decoded store into STD + STA after rename/LSQ insertion.
        // Create STD first so it can copy the original store's data source and
        // SQ entry before buildStoreAddrUop() removes the data dependency from
        // the original store.
        auto stduop = inst->createStoreDataUop();
        this->insert(stduop, disp_seq);
        inst->buildStoreAddrUop();
    }

    auto& iqs = dispTable[inst->threadNumber][inst->opClass()];
    ThreadID tid = inst->threadNumber;

    if (old_disp) {
        bool insert = false;
        std::sort(iqs.begin(), iqs.end(), disp_policy(inst->opClass()));
        for (auto iq : iqs) {
            if (iq->ready(tid)) {
                insert = true;
                iq->insert(inst);
                break;
            }
        }
        panic_if(!insert, "can't find ready IQ to insert");
    } else {
        assert(iqs[dispSeqVec.at(disp_seq)]->ready(tid));
        iqs[dispSeqVec.at(disp_seq)]->insert(inst);
    }

    DPRINTF(Schedule, "[sn:%llu] scheduler insert: %s\n", inst->seqNum, inst->staticInst->disassemble(0));
}

void
Scheduler::insertNonSpec(const DynInstPtr& inst)
{
    auto& iqs = dispTable[inst->threadNumber][inst->opClass()];
    ThreadID tid = inst->threadNumber;

    for (auto iq : iqs) {
        if (iq->ready(tid)) {
            iq->insertNonSpec(inst);
            break;
        }
    }
}

void
Scheduler::specWakeUpDependents(const DynInstPtr& inst, IssueQue* from_issue_queue)
{
    if (!opPipelined[inst->opClass()] || inst->numDestRegs() == 0 ||
        inst->isLoad() || inst->isStore()) {
        return;
    }

    for (auto to : wakeMatrix[from_issue_queue->getId()]) {
        uint32_t oplat = getCorrectedOpLat(inst);
        panic_if(oplat == 0, "[sn:%d] opClass:%d lat:%d\n",
            inst->seqNum, (int)(inst->opClass()), oplat);
        int wakeDelay = oplat - 1;
        assert(oplat < 64);
        int diff = std::abs(from_issue_queue->getIssueStages() - to->getIssueStages());
        if (from_issue_queue->getIssueStages() > to->getIssueStages()) {
            wakeDelay += diff;
        } else if (wakeDelay >= diff) {
            wakeDelay -= diff;
        }

        DPRINTF(Schedule, "[sn:%llu] %s create wakeupEvent to %s, delay %d cycles\n", inst->seqNum,
                from_issue_queue->getName(), to->getName(), wakeDelay);
        if (wakeDelay == 0) {
            to->wakeUpDependents(inst, true);
            if (!(inst->isFloating() || inst->isVector())) {
                for (int i = 0; i < inst->numDestRegs(); i++) {
                    PhysRegIdPtr dst = inst->renamedDestIdx(i);
                    if (dst->isFixedMapping()) [[unlikely]] {
                        continue;
                    }
                    earlyScoreboard[dst->flatIndex()] = true;
                }
            }
        } else {
            auto wakeEvent = new SpecWakeupCompletion(inst, to, &specWakeEvents);
            // track these pending events
            specWakeEvents[inst->seqNum].insert(wakeEvent);
            cpu->schedule(wakeEvent, cpu->clockEdge(Cycles(wakeDelay)) - 1);
        }
    }
}

void
Scheduler::specWakeUpFromDiv(const DynInstPtr& inst, uint32_t latency)
{
    const auto op = inst->opClass();
    if ((op != IntDivOp && op != FloatDivOp &&
         !(op == FloatSqrtOp && !opPipelined[FloatSqrtOp])) ||
        inst->numDestRegs() == 0 || inst->isSquashed() || inst->canceled()) {
        return;
    }

    assert(latency > 0);
    // The native latency includes the current AtFU cycle.
    wakeDivDependents(inst, latency - 1);
}

void
Scheduler::wakeUpFromDivGrant(const DynInstPtr &inst, uint64_t grant_cycle)
{
    const uint64_t now = static_cast<uint64_t>(cpu->curCycle());
    assert(grant_cycle == now + DividerOutput::GrantLead);
    if (inst->numDestRegs() > 0 && !inst->isSquashed() && !inst->canceled()) {
        wakeDivDependents(inst, grant_cycle - now);
    }
}

void
Scheduler::wakeDivDependents(const DynInstPtr &inst, uint32_t cycles_to_bypass)
{
    for (auto to : wakeMatrix[inst->issueQue->getId()]) {
        // A consumer must not reach the bypass check before the result.
        const unsigned lead = std::min<unsigned>(DividerOutput::GrantLead,
                                                  to->getIssueStages());
        const unsigned delay = cycles_to_bypass > lead ?
            cycles_to_bypass - lead : 0;
        DPRINTF(Schedule,
                "[sn:%llu] div wakeup to %s, lead %u, delay %u, "
                "wake %llu, data %llu\n",
                inst->seqNum, to->getName(), lead, delay,
                cpu->clockEdge(Cycles(delay)),
                cpu->clockEdge(Cycles(cycles_to_bypass)));
        if (!delay) {
            to->wakeUpDependents(inst, true);
        } else {
            auto *event = new SpecWakeupCompletion(inst, to, &specWakeEvents);
            specWakeEvents[inst->seqNum].insert(event);
            cpu->schedule(event, cpu->clockEdge(Cycles(delay)) - 1);
        }
    }
}

bool
Scheduler::isDecoupledDivInst(const DynInstPtr& inst) const
{
    if (!inst || !inst->issueQue) {
        return false;
    }
    return inst->issueQue->isDecoupledDivOp(inst->issueportid, inst->opClass());
}

bool
Scheduler::hasPendingDivGrants() const
{
    for (auto iq : decoupledIQs) {
        if (iq->hasPendingDivGrants()) {
            return true;
        }
    }
    return false;
}

void
Scheduler::registerDivOutputGrant(const DynInstPtr& inst,
                                  uint64_t native_data_cycle)
{
    assert(inst && inst->issueQue);
    inst->issueQue->registerDivOutputGrant(inst, native_data_cycle);
    cpu->activityThisCycle();
}

void
Scheduler::processDivOutputGrants()
{
    bool hadPending = false;
    for (auto iq : decoupledIQs) {
        if (iq->hasPendingDivGrants()) {
            hadPending = true;
            iq->processDivOutputGrants();
        }
    }
    if (hadPending) {
        cpu->activityThisCycle();
    }
}

void
Scheduler::specWakeUpFromVP(const DynInstPtr& inst)
{
    DPRINTF(Schedule, "[sn:%llu] VP speculative wakeup dependents\n", inst->seqNum);
    // Wake consumers already in IQ via speculative wakeup (preserves subDepGraph)
    for (auto to : issueQues) {
        to->wakeUpDependents(inst, true);  // speculative=true -> depgraph preserved
    }
    // Set earlyScoreboard + bypassScoreboard (but NOT scoreboard) so that
    // future consumers entering IQ via insert() will:
    //   - see scoreboard[src]=false -> enter the else branch
    //   - see earlyScoreboard[src]=true -> markSrcRegReady AND added to subDepGraph
    // This ensures loadCancel DFS can find them.
    for (int i = 0; i < inst->numDestRegs(); i++) {
        PhysRegIdPtr dst = inst->renamedDestIdx(i);
        if (dst->isFixedMapping()) [[unlikely]] {
            continue;
        }
        earlyScoreboard[dst->flatIndex()] = true;
        bypassScoreboard[dst->flatIndex()] = true;
        // NOTE: intentionally NOT setting scoreboard[dst] = true
        // so consumers go through the earlyScoreboard path in insert()
        // which adds them to subDepGraph
    }
}

void
Scheduler::specWakeUpFromLoadPipe(const DynInstPtr& inst)
{
    assert(inst->isLoad());
    auto from_issue_queue = inst->issueQue;
    for (auto to : wakeMatrix[from_issue_queue->getId()]) {

        DPRINTF(Schedule, "[sn:%llu] %s create wakeupEvent to %s at loadpipe, no delay\n", inst->seqNum,
                from_issue_queue->getName(), to->getName());
        to->wakeUpDependents(inst, true);

        for (int i = 0; i < inst->numDestRegs(); i++) {
            PhysRegIdPtr dst = inst->renamedDestIdx(i);
            if (dst->isFixedMapping()) [[unlikely]] {
                continue;
            }
            earlyScoreboard[dst->flatIndex()] = true;
        }
    }
}

DynInstPtr
Scheduler::getInstToFU()
{
    while (!instsToFu.empty()) {
        auto ret = std::move(instsToFu.back());
        instsToFu.pop_back();
        if (ret.divResGen &&
            (ret.inst->divResGen != ret.divResGen || ret.inst->canceled())) {
            continue;
        }
        if (fpAttemptCurrent(ret.inst, ret.attempt)) {
            return ret.inst;
        }
    }
    return DynInstPtr(nullptr);
}

void
Scheduler::useRfRdPort(const DynInstPtr& inst, const PhysRegIdPtr& regid, int typePortId, int pri)
{
    if (regid->is(IntRegClass) && accessRegCache(inst, regid)) {
        return;
    }

    int bankid = 0;
    if (regid->isIntReg()) {
        bankid = regid->index() % intRegfileBanks;
    }

    auto& occupancy = rdRfPortOccupancy[bankid];

    assert(typePortId < occupancy.size());
    auto& t_inst = occupancy[typePortId].first;
    auto& t_pri = occupancy[typePortId].second;

    if (t_inst) {
        if (t_pri < pri) {  // smaller is higher priority
            // inst arbitration failure
            inst->setArbFailed();
            DPRINTF(Schedule, "[sn:%llu] arbitration failure, typePortId %d occupied by [sn:%llu]\n", inst->seqNum,
                    typePortId, t_inst->seqNum);
            return;
        } else {
            // t_inst arbitration failure
            t_inst->setArbFailed();
            DPRINTF(Schedule, "[sn:%llu] arbitration failure, typePortId %d occupied by [sn:%llu]\n", t_inst->seqNum,
                    typePortId, inst->seqNum);
        }
    }

    t_inst = inst;
    t_pri = pri;
}

Scheduler::RegCache &
Scheduler::regCacheFor(ThreadID tid)
{
    if (!enableSpMT)
        return regCache;
    assert(tid < 2);
    return tid == 0 ? spmtRegCache0 : spmtRegCache1;
}

void
Scheduler::insertRegCache(const DynInstPtr& inst, PhysRegIdPtr reg)
{
    if (!enableSpMT || reg->isIntReg())
        regCacheFor(inst->threadNumber).insert(reg->flatIndex(), {});
}

bool
Scheduler::containsRegCache(const DynInstPtr& inst, PhysRegIdPtr reg)
{
    if (enableSpMT && !reg->isIntReg())
        return false;
    return regCacheFor(inst->threadNumber).contains(reg->flatIndex());
}

bool
Scheduler::accessRegCache(const DynInstPtr& inst, PhysRegIdPtr reg)
{
    auto &cache = regCacheFor(inst->threadNumber);
    if (!cache.contains(reg->flatIndex()))
        return false;
    cache.get(reg->flatIndex());
    return true;
}

void
Scheduler::useRfWrPort(const DynInstPtr& inst, const PhysRegIdPtr& regid, int typePortId, int pri)
{
    assert(typePortId < wrRfPortOccupancy.size());

    auto& t_inst = std::get<0>(wrRfPortOccupancy[typePortId]);
    auto& t_pri = std::get<1>(wrRfPortOccupancy[typePortId]);
    auto& t_lat = std::get<2>(wrRfPortOccupancy[typePortId]);
    uint32_t lat = getCorrectedOpLat(inst);

    if (t_inst) {
        if ((t_lat == lat) && (t_pri < pri)) {  // smaller is higher priority
            // inst arbitration failure
            inst->setArbFailed();
            DPRINTF(Schedule, "[sn:%llu] arbitration failure, typePortId %d occupied by [sn:%llu]\n", inst->seqNum,
                    typePortId, t_inst->seqNum);
            return;
        } else {
            // t_inst arbitration failure
            t_inst->setArbFailed();
            DPRINTF(Schedule, "[sn:%llu] arbitration failure, typePortId %d occupied by [sn:%llu]\n", t_inst->seqNum,
                    typePortId, inst->seqNum);
        }
    }

    t_inst = inst;
    t_pri = pri;
    t_lat = lat;
}

bool
Scheduler::loadCancel(const DynInstPtr& inst)
{
    DPRINTF(Schedule, "[sn:%llu] %s cache miss, cancel consumers\n", inst->seqNum,
            enums::OpClassStrings[inst->opClass()]);
    if (inst->issueQue) {
        inst->issueQue->iqstats->loadmiss++;
    }

    bool needSquashFallback = false;

    // For VP load: if prediction is correct (no misprediction), skip cancel.
    // If VP misprediction detected, allow DFS to cancel dependent consumers.
    if (inst->vpResult.speculative && !inst->vpMisprediction) {
        return false;
    }

    dfs.push(inst);
    while (!dfs.empty()) {
        auto top = dfs.top();
        dfs.pop();
        needSquashFallback |= fpCancel(top, inst->vpMisprediction);
        if (top->canceled() && top->divResGen) {
            // An issued VP consumer can have no FP cancellation record.
            top->issueQue->releasePortReservation(top, /*rollback=*/true);
        }
        // clear pending wake events scheduled by top
        auto& pendingEvents = specWakeEvents[top->seqNum];
        for (auto it = pendingEvents.begin(); it != pendingEvents.end(); it++) {
            cpu->deschedule(*it);
        }
        specWakeEvents.erase(top->seqNum);
        for (int i = 0; i < top->numDestRegs(); i++) {
            auto dst = top->renamedDestIdx(i);
            if (dst->isFixedMapping()) {
                continue;
            }
            earlyScoreboard[dst->flatIndex()] = false;
            for (auto iq : issueQues) {
                for (auto& it : iq->subDepGraph[dst->flatIndex()]) {
                    int srcIdx = it.first;
                    auto& depInst = it.second;
                    if (depInst->threadNumber == inst->threadNumber) {
                        if (depInst->readySrcIdx(srcIdx)) {
                            DPRINTF(Schedule, "cancel [sn:%llu], clear src p%d ready\n", depInst->seqNum,
                                    depInst->renamedSrcIdx(srcIdx)->flatIndex());
                            if (depInst->isIssued()) {
                                if (inst->vpMisprediction) {
                                    // VP misprediction: consumer may already be in-flight.
                                    // Mark canceled and propagate to its dependents.
                                    depInst->setCancel();
                                    depInst->clearSrcRegReady(srcIdx);
                                    if (!depInst->lldpInputs.empty()) {
                                        depInst->lldpInputs[srcIdx] = {};
                                        depInst->selectLldpChain();
                                    }
                                    dfs.push(depInst);
                                    needSquashFallback = true;
                                }
                                continue;
                            }

                            // Preserve VP recovery through the FP cancellation
                            // closure before the IQ's local cancel callback.
                            needSquashFallback |=
                                fpCancel(depInst, inst->vpMisprediction);
                            depInst->issueQue->cancel(depInst);
                            if (depInst->readySrcIdx(srcIdx))
                                depInst->clearSrcRegReady(srcIdx);
                            if (!depInst->lldpInputs.empty()) {
                                depInst->lldpInputs[srcIdx] = {};
                                depInst->selectLldpChain();
                            }
                            dfs.push(depInst);
                        }
                    }
                }
            }
        }
    }

    for (auto iq : issueQues) {
        for (int i = 0; i <= iq->getIssueStages(); i++) {
            int size = iq->inflightIssues[-i].size;
            for (int j = 0; j < size; j++) {
                auto& inst = iq->inflightIssues[-i].insts[j];
                if (inst && inst->canceled()) {
                    inst = nullptr;
                }
            }
        }
    }

    return needSquashFallback;
}

void
Scheduler::writebackWakeup(const DynInstPtr& inst)
{
    DPRINTF(Schedule, "[sn:%llu] was writeback\n", inst->seqNum);
    inst->setWriteback();  // clear in issueQue
    cpu->perfCCT->updateInstPos(inst->seqNum, PerfRecord::AtWriteVal);
    for (int i = 0; i < inst->numDestRegs(); i++) {
        auto dst = inst->renamedDestIdx(i);
        if (dst->isFixedMapping()) {
            continue;
        }
        scoreboard[dst->flatIndex()] = true;
    }
    // One destination cannot be evicted by a later destination in this
    // broadcast. Preserve repeated insertion order for multi-dest producers.
    const bool cache_once = inst->numDestRegs() == 1 && !issueQues.empty();
    if (cache_once) {
        auto dst = inst->renamedDestIdx(0);
        if (!dst->isFixedMapping() && dst->getNumPinnedWritesToComplete() == 1) {
            insertRegCache(inst, dst);
        }
    }
    for (auto iq : issueQues) {
        iq->wakeUpDependents(inst, false, !cache_once);
    }
}

/**
 * Release execution resources and mark bypass destinations ready.
 * For unsquashed eligible loads, report the actual value and verify any
 * speculative prediction, notifying IEW on a mismatch.
 */
void
Scheduler::bypassWriteback(const DynInstPtr& inst)
{
    if (inst->divResGen) {
        inst->issueQue->releasePortReservation(
            inst, /*rollback=*/inst->isSquashed() || inst->canceled());
    } else if (!opPipelined[inst->opClass()] && inst->issueportid >= 0 &&
               !inst->issueQue->isDecoupledPort(inst->issueportid)) {
        // Ignore a squashed non-pipelined completion whose reservation was
        // already cleared before a younger divider acquired the port.
        if (inst->isSquashed() && !inst->isScheduled() &&
            (inst->opClass() == FloatDivOp || inst->opClass() == FloatSqrtOp)) {
            return;
        }
        inst->issueQue->portBusy[inst->issueportid] = 0;
    }
    cpu->perfCCT->updateInstPos(inst->seqNum, PerfRecord::AtBypassVal);
    DPRINTF(Schedule, "[sn:%llu] bypass write\n", inst->seqNum);
    for (int i = 0; i < inst->numDestRegs(); i++) {
        auto dst = inst->renamedDestIdx(i);
        if (dst->isFixedMapping()) {
            continue;
        }
        bypassScoreboard[dst->flatIndex()] = true;
        DPRINTF(Schedule, "p%lu in bypassNetwork ready\n", dst->flatIndex());
    }
    if (inst->canLVP() && !inst->isSquashed()) {
        RegVal actualValue = cpu->getReg(inst->extRenamedDestIdx(0));
        inst->actualValue = actualValue;
        iew->notifyValueAvailable(inst, actualValue);
        inst->vpMisprediction = false;
        if (inst->vpResult.speculative && inst->fault == NoFault &&
            actualValue != inst->vpResult.value) {
            DPRINTF(Schedule, "actual value: 0x%lx, predicted value: 0x%lx pc %lx\n", actualValue,
                    inst->vpResult.value, inst->pcState().instAddr());
            inst->vpMisprediction = true;
            inst->vpResult.speculative = false;
            iew->notifyValueMispredicted(inst);
        }
        DPRINTF(EgDiff,
                "[EgDiff][verify-result] tid=%u seq=%llu pc=%#lx "
                "actual=%#llx applied=%d predicted=%#llx mispred=%d\n",
                inst->threadNumber, inst->seqNum,
                inst->pcState().instAddr(),
                static_cast<unsigned long long>(actualValue),
                inst->vpApplied,
                static_cast<unsigned long long>(inst->vpResult.value),
                inst->vpMisprediction);
    } else if (inst->canLVP()) {
        DPRINTF(EgDiff,
                "[EgDiff][value-skip-squashed] tid=%u seq=%llu "
                "pc=%#lx\n",
                inst->threadNumber, inst->seqNum,
                inst->pcState().instAddr());
    }
}

uint32_t
Scheduler::getOpLatency(const DynInstPtr& inst)
{
    if (enableFpDivSqrtPipelining && !inst->isVector() &&
        (inst->opClass() == FloatDivOp || inst->opClass() == FloatSqrtOp)) {
        // Fixed pipeline timing also applies to special values and subnormals.
        const bool div = inst->opClass() == FloatDivOp;
        switch (inst->staticInst->operWid()) {
            case 16:
                return div ? 5 : 4;
            case 32:
                return 7;
            case 64:
                return div ? 12 : 11;
            default:
                panic("Pipelined FP DIV/SQRT requires 16-, 32- or 64-bit operands");
        }
    }
    if (inst->opClass() == FloatDivOp) [[unlikely]] {
        const auto* format = fdivFormat(inst->staticInst->operWid());
        if (format) {
            const int cached = inst->getFdivLatency();
            if (cached >= 0) {
                return cached;
            }

            // Speculative wakeup can make an instruction selectable before a
            // producer has placed its value in the physical register file.
            // Do not classify stale data; use the normal path until both
            // source registers are architecturally available, then cache the
            // semantic result for all subsequent timing decisions.
            for (int i = 0; i < inst->numSrcRegs(); ++i) {
                const auto src = inst->renamedSrcIdx(i);
                if (!src->isFixedMapping() &&
                    !bypassScoreboard[src->flatIndex()]) {
                    return format->normalLatency;
                }
            }

            // Read the renamed physical registers so an out-of-order
            // producer is observed at the same point as normal execution.
            const uint64_t rawOpa = cpu->peekReg(inst->renamedSrcIdx(0));
            const uint64_t rawOpb = cpu->peekReg(inst->renamedSrcIdx(1));
            const auto latency =
                classifyFdivLatency(rawOpa, rawOpb, *format);
            inst->setFdivLatency(latency.cycles);
            DPRINTF(Schedule,
                    "[sn:%llu] semantic fdiv width=%u class=%s opLat=%u "
                    "(AtFU->bypass=%u), raw_opa=%#lx raw_opb=%#lx\n",
                    inst->seqNum, format->width, latency.latencyClass,
                    latency.cycles, latency.cycles - 1, rawOpa, rawOpb);
            return latency.cycles;
        }
    } else if (inst->opClass() == FloatSqrtOp) [[unlikely]] {
        if (!opPipelined[FloatSqrtOp]) {
            const auto* format = fsqrtFormat(inst->staticInst->operWid());
            if (format) {
                const int cached = inst->getFdivLatency();
                if (cached >= 0) {
                    return cached;
                }
                for (int i = 0; i < inst->numSrcRegs(); ++i) {
                    const auto src = inst->renamedSrcIdx(i);
                    if (!src->isFixedMapping() &&
                        !bypassScoreboard[src->flatIndex()]) {
                        return format->normalLatency;
                    }
                }
                if (inst->numSrcRegs() > 0 &&
                    inst->renamedSrcIdx(0)->isFloatReg()) {
                    const uint64_t rawOpa = cpu->peekReg(inst->renamedSrcIdx(0));
                    const auto latency = classifyFsqrtLatency(rawOpa, *format);
                    inst->setFdivLatency(latency.cycles);
                    DPRINTF(Schedule,
                            "[sn:%llu] semantic fsqrt width=%u class=%s "
                            "opLat=%u (AtFU->bypass=%u), raw_opa=%#lx\n",
                            inst->seqNum, format->width, latency.latencyClass,
                            latency.cycles, latency.cycles - 1, rawOpa);
                    return latency.cycles;
                }
                return format->normalLatency;
            }
        }
        if (inst->staticInst->operWid() == 32) {
            return 13;
        }
    }
    return opExecTimeTable[inst->opClass()];
}

uint32_t
Scheduler::getCorrectedOpLat(const DynInstPtr& inst)
{
    uint32_t oplat = getOpLatency(inst);
    return oplat;
}

bool
Scheduler::hasReadyInsts()
{
    for (auto it : issueQues) {
        if (!it->idle()) {
            return true;
        }
    }
    return false;
}

bool
Scheduler::isDrained()
{
    for (auto iq : decoupledIQs) {
        if (!iq->isDivStateDrained()) {
            DPRINTF(Drain, "%s divider port not drained (pending=%d)\n",
                    iq->getName(), iq->hasPendingDivGrants());
            return false;
        }
    }
    for (auto it : issueQues) {
        if (!it->instList.empty()) {
            return false;
        }
    }
    if (!enableFpSpecWakeup) {
        return true;
    }
    if (!fpRecords.empty()) {
        return false;
    }

    // Every live wake or data check has a producer or consumer record.
    // With no records left, queued entries are stale and need not delay drain.
    fpWakeDue.clear();
    fpDataDue.clear();
    return true;
}

void
Scheduler::doCommit(const InstSeqNum seqNum, ThreadID tid)
{
    for (auto it : issueQues) {
        it->doCommit(seqNum, tid);
    }
}

void
Scheduler::doSquash(SquashInfo squashInfo)
{
    DPRINTF(Schedule, "doSquash until seqNum %lu\n", squashInfo.squashSn);
    for (auto it : issueQues) {
        it->doSquash(squashInfo);
    }
}

uint32_t
Scheduler::getIQInsts()
{
    uint32_t total = 0;
    for (auto iq : issueQues) {
        total += iq->instNum;
    }
    return total;
}

uint32_t
Scheduler::getIQInsts(ThreadID tid)
{
    uint32_t total = 0;
    for (auto iq : issueQues) {
        total += iq->getInstsCounter()->getCounter(tid);;
    }
    return total;
}


void
Scheduler::setMainRdpOpt(bool enable)
{
    for (auto iq : issueQues) {
        iq->setMainRdpOpt(enable);
    }
}

}
}
