#include "cpu/valuepred/ideal_constant_lvp.hh"

#include <algorithm>
#include <cassert>

#include "base/trace.hh"
#include "debug/ContextLVP.hh"

#include "cpu/valuepred/valuepred_metadata.hh"

namespace gem5
{

namespace valuepred
{

IdealConstantLVP::IdealConstantLVP(const Params &params)
    : VPUnit(params),
      idealConstTables(params.numThreads),
      threshold(params.contextThreshold),
      histories(threshold ? params.numThreads * Histories : 0),
      transitions(threshold ? params.numThreads * Transitions : 0),
      contextIssued(this, "contextIssued", statistics::units::Count::get(),
                    "Applied context predictions at commit"),
      contextCorrect(this, "contextCorrect", statistics::units::Count::get(),
                     "Correct applied context predictions at commit"),
      satCounterBits(params.satCounterBits),
      resetConfidence(params.resetConfidence)
{
}

IdealConstantLVP::History &
IdealConstantLVP::history(Addr pc, ThreadID tid)
{
    return histories[tid * Histories + ((pc >> 1) % Histories)];
}

IdealConstantLVP::Transition &
IdealConstantLVP::transition(unsigned index, ThreadID tid)
{
    return transitions[tid * Transitions + index];
}

VPResult
IdealConstantLVP::doPredict(Addr pc, ThreadID tid) const
{
    assertValidTid(tid);
    const auto &idealConstTable = idealConstTables[tid];
    auto it = idealConstTable.find(pc);
    if (it != idealConstTable.end()) {
        if (it->second.confidence.isSaturated()) {
            return {true, it->second.value};
        }
    }
    return {false, 0};
}

VPPredictionCandidate
IdealConstantLVP::predict(const VPPredictRequest &request)
{
    VPPredictionCandidate candidate;
    candidate.result = doPredict(request.pc, request.tid);
    if (threshold && !candidate.result.speculative) {
        const auto &h = history(request.pc, request.tid);
        if (h.count == 2 && h.pc == request.pc) {
            // Save the Rename key even on a miss. Train the exact lookup
            // with the retiring value, including naturally occurring overlap.
            auto r = std::make_unique<ContextRecord>();
            auto fold = [](uint64_t v) { return v ^ (v >> 32) ^ (v >> 16); };
            uint64_t key = fold(request.pc >> 1) ^ (fold(h.prev) * 31) ^
                           (fold(h.last) * 131);
            key ^= key >> 26;
            r->index = key % Transitions;
            r->tag = key >> 10;
            const auto &t = transition(r->index, request.tid);
            if (t.tag == r->tag && t.count >= threshold && t.value != h.last) {
                candidate.result = {true, t.value};
                r->offeredPrediction = true;
                r->predictedValue = t.value;
            }
            candidate.record = std::move(r);
        }
    } else if (candidate.result.speculative) {
        candidate.record = std::make_unique<VPPredictionRecord>();
        candidate.record->offeredPrediction = true;
        candidate.record->predictedValue = candidate.result.value;
    }
    return candidate;
}

void
IdealConstantLVP::doUpdate(Addr pc, ThreadID tid, RegVal actualValue)
{
    assertValidTid(tid);
    auto &idealConstTable = idealConstTables[tid];
    auto it = idealConstTable.find(pc);
    if (it == idealConstTable.end()) {
        // Not found, allocate a new entry
        auto [it, success] = idealConstTable.emplace(std::piecewise_construct,
            std::forward_as_tuple(pc),
            std::forward_as_tuple(satCounterBits, actualValue));

        assert(success);
    } else {
        // Found
        bool validActualValue = actualValue != 0xdeadbeefULL;
        if (validActualValue && actualValue == it->second.value) {
            it->second.confidence++;
        } else {
            if (resetConfidence) {
                it->second.confidence.reset();
            } else {
                it->second.confidence--;
            }
            it->second.value = actualValue;
        }
    }
}

void
IdealConstantLVP::update(const VPUpdateInfo &updateInfo,
        const VPPredictionRecord *record, const VPFeedback &feedback)
{
    if (threshold) {
        auto &h = history(updateInfo.pc, updateInfo.tid);
        const RegVal v = updateInfo.actualValue;
        DPRINTF(ContextLVP, "pc=%#lx value=%#lx\n", updateInfo.pc, v);
        if (auto *r = dynamic_cast<const ContextRecord *>(record)) {
            if (feedback.applied) {
                ++contextIssued;
                if (feedback.wouldHaveBeenCorrect)
                    ++contextCorrect;
            }
            auto &t = transition(r->index, updateInfo.tid);
            if (t.tag != r->tag || t.value != v)
                t = {r->tag, 1, v};
            else
                t.count = std::min(threshold, t.count + 1);
        }
        h.count = h.pc == updateInfo.pc ? std::min(2u, h.count + 1) : 1;
        h.pc = updateInfo.pc;
        h.prev = h.last;
        h.last = v;
    }
    doUpdate(updateInfo.pc, updateInfo.tid, updateInfo.actualValue);
}

void
IdealConstantLVP::specUpdate(const VPSpecUpdateInfo &specUpdateInfo)
{
    (void)specUpdateInfo;
}

void
IdealConstantLVP::squash(ThreadID tid, const uint64_t seq_no)
{
    (void)tid;
    (void)seq_no;
    // Do nothing
}

} // namespace valuepred

} // namespace gem5
