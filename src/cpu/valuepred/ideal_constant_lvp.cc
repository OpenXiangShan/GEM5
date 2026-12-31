#include "cpu/valuepred/ideal_constant_lvp.hh"

#include <algorithm>
#include <cassert>

#include "base/logging.hh"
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
      matches(params.periodThreshold), slots(params.periodEntries),
      maxLag(params.periodMax), penalty(params.periodPenalty),
      pathThreshold(params.pathThreshold), associative(params.pathAssociative),
      pathIssued(this, "pathIssued", statistics::units::Count::get(),
                 "Applied load path predictions at commit"),
      pathCorrect(this, "pathCorrect", statistics::units::Count::get(),
                  "Correct load path predictions at commit"),
      periodIssued(this, "periodIssued", statistics::units::Count::get(),
                   "Applied period predictions at commit"),
      periodCorrect(this, "periodCorrect", statistics::units::Count::get(),
                    "Correct period predictions at commit"),
      satCounterBits(params.satCounterBits),
      resetConfidence(params.resetConfidence)
{
    fatal_if(pathThreshold && (!matches || pathThreshold > 65535),
             "Invalid path threshold");
    if (pathThreshold)
        paths.resize(numThreads * PathSlots);
    fatal_if(penalty && (!matches || penalty > 32767), "Invalid period penalty");
    if (penalty)
        credits.resize(numThreads * CreditSlots);
    if (matches) {
        fatal_if(threshold || maxLag < 2 || maxLag > 128 || !slots ||
                 slots > 65536 || matches > 65535, "Invalid period parameters");
        pending.resize(numThreads);
        periods.resize(numThreads * slots);
        for (auto &e : periods) {
            e.values.resize(maxLag);
            e.streak.resize(maxLag + 1);
        }
    }
}

static uint64_t
mixPath(uint64_t x)
{
    x ^= x >> 23;
    x *= 0x9e3779b97f4a7c15ULL;
    return x ^ (x >> 32);
}

IdealConstantLVP::PathEntry &
IdealConstantLVP::pathEntry(uint64_t key, ThreadID tid, bool train)
{
    const unsigned ways = associative ? 2 : 1;
    auto *set = &paths[tid * PathSlots + mixPath(key) % (PathSlots / ways) * ways];
    if (!associative || (set[0].count && set[0].key == key))
        return set[0];
    if (set[1].count && set[1].key == key)
        return set[1];
    // Evict the weaker path and age the survivor on allocation.
    const unsigned victim = set[1].count < set[0].count;
    if (train && set[1 - victim].count > 1)
        --set[1 - victim].count;
    return set[victim];
}

IdealConstantLVP::Credit &
IdealConstantLVP::credit(Addr pc, ThreadID tid)
{
    return credits[tid * CreditSlots + (((pc >> 1) ^ (pc >> 13)) % CreditSlots)];
}

IdealConstantLVP::PeriodEntry &
IdealConstantLVP::periodEntry(Addr pc, ThreadID tid)
{
    return periods[tid * slots + (((pc >> 1) ^ (pc >> 9)) % slots)];
}

void
IdealConstantLVP::Pending::remove(Addr pc)
{
    auto it = counts.find(pc);
    fatal_if(it == counts.end(), "Untracked periodic load at %#lx", pc);
    if (--it->second == 0)
        counts.erase(it);
}

void
IdealConstantLVP::trainPeriod(const VPUpdateInfo &info)
{
    auto &q = pending[info.tid];
    fatal_if(q.loads.empty() || q.loads.front().seq != info.seqNo ||
             q.loads.front().pc != info.pc,
             "Periodic load retirement mismatch at %#lx sn=%llu", info.pc, info.seqNo);
    q.remove(info.pc);
    q.loads.pop_front();

    auto &e = periodEntry(info.pc, info.tid);
    if (e.pc != info.pc) {
        e.pc = info.pc;
        e.filled = e.next = 0;
        std::fill(e.streak.begin(), e.streak.end(), 0);
    }
    e.best = 0;
    for (unsigned n = 2; n <= e.filled; ++n) {
        auto &run = e.streak[n];
        if (e.values[(e.next + maxLag - n) % maxLag] != info.actualValue)
            run = 0;
        else if (run < std::max(matches, n))
            ++run;
        if (!e.best && run >= matches && run >= n)
            e.best = n;
    }
    e.values[e.next] = info.actualValue;
    e.next = (e.next + 1) % maxLag;
    e.filled = std::min(maxLag, e.filled + 1);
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
    if (matches) {
        // Track every supported instance, including misses and Constant hits.
        // Keep this independent of table replacement and committed history.
        auto &q = pending[request.tid];
        const unsigned ahead = q.counts[request.pc]++;
        q.loads.push_back({request.seqNo, request.pc, q.history});
        auto &load = q.loads.back();
        const auto &e = periodEntry(request.pc, request.tid);
        if (!candidate.result.speculative && e.pc == request.pc && e.best) {
            const unsigned offset = e.best - ahead % e.best;
            const RegVal value = e.values[(e.next + maxLag - offset) % maxLag];
            load.hasPeriod = true;
            load.periodValue = value;
            if (!penalty || (credit(request.pc, request.tid).tag == creditTag(request.pc) &&
                             credit(request.pc, request.tid).score >= penalty)) {
                candidate.record = std::make_unique<PeriodRecord>();
                candidate.result = {true, value};
            }
        }
        if (pathThreshold) {
            const uint64_t pc = mixPath(request.pc);
            const uint64_t key = q.history ^ pc;
            q.history = (q.history << (associative ? 4 : 2)) ^ pc;
            if (!candidate.result.speculative) {
                const auto &p = pathEntry(key, request.tid, false);
                if (p.key == key && p.count >= pathThreshold) {
                    load.usedPath = true;
                    candidate.result = {true, p.value};
                }
            }
        }
    }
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
        if (!candidate.record)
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
    if (matches) {
        const auto &q = pending[updateInfo.tid];
        fatal_if(q.loads.empty(), "Missing pending load");
        const auto &load = q.loads.front();
        if (pathThreshold) {
            const auto key = load.history ^ mixPath(updateInfo.pc);
            auto &p = pathEntry(key, updateInfo.tid, true);
            if (p.key != key || p.value != updateInfo.actualValue)
                p = {key, updateInfo.actualValue, 1};
            else if (p.count < (associative ? std::max(4096u, pathThreshold) : pathThreshold))
                ++p.count;
            if (load.usedPath && feedback.applied) {
                ++pathIssued;
                if (feedback.wouldHaveBeenCorrect)
                    ++pathCorrect;
            }
        }
        if (penalty && load.hasPeriod) {
            auto &c = credit(updateInfo.pc, updateInfo.tid);
            const auto tag = creditTag(updateInfo.pc);
            if (c.tag != tag)
                c = {tag, 0};
            if (load.periodValue == updateInfo.actualValue)
                c.score = std::min(2 * penalty - 1, c.score + 1);
            else
                c.score -= std::min(penalty, c.score);
        }
        if (feedback.applied && isPeriod(record)) {
            ++periodIssued;
            if (feedback.wouldHaveBeenCorrect)
                ++periodCorrect;
        }
        trainPeriod(updateInfo);
    }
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
    if (!matches)
        return;
    auto &q = pending[tid];
    while (!q.loads.empty() && q.loads.back().seq > seq_no) {
        q.history = q.loads.back().history;
        q.remove(q.loads.back().pc);
        q.loads.pop_back();
    }
}

} // namespace valuepred

} // namespace gem5
