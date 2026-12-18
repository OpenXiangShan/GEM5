#include "cpu/pred/btb/last_level.hh"

#include "base/logging.hh"
#include "sim/clock_domain.hh"
#include "sim/cur_tick.hh"

namespace gem5::branch_prediction::btb_pred
{

using Count = statistics::units::Count;

BTBTAGELastLevel::Counters::Counters(statistics::Group *parent)
    : statistics::Group(parent, "llbp"),
      ADD_STAT(advances, Count::get(), "Unconditional history shifts"),
      ADD_STAT(recoveries, Count::get(), "Restored history checkpoints"),
      ADD_STAT(early, Count::get(), "Accepted lookahead requests"),
      ADD_STAT(demand, Count::get(), "Accepted current context requests"),
      ADD_STAT(fills, Count::get(), "Completed pattern fetches"),
      ADD_STAT(dropped, Count::get(), "Canceled requests on redirect"),
      ADD_STAT(resident, Count::get(), "Prediction blocks with a buffered context"),
      ADD_STAT(late, Count::get(), "Known contexts unavailable at prediction"),
      ADD_STAT(candidates, Count::get(), "Committed conditional predictions"),
      ADD_STAT(served, Count::get(), "Committed branches with eligible patterns"),
      ADD_STAT(fixed, Count::get(), "Pattern correct and TAGE direction wrong"),
      ADD_STAT(broken, Count::get(), "Pattern wrong and TAGE direction correct"),
      ADD_STAT(learned, Count::get(), "New patterns at commit"),
      ADD_STAT(evictedUpdates, Count::get(), "Provider lost before commit"),
      ADD_STAT(skipped, Count::get(), "Allocation blocked by a late context")
{
}

BTBTAGELastLevel::BTBTAGELastLevel(const BTBTAGELastLevelParams &p)
    : BTBTAGE(p), contexts(threadHistory.size()), clock(p.coreClock),
      llbp(this)
{
    fatal_if(numPredictors != 8, "LLBP uses the eight Kunminghu TAGE histories");
}

LastLevelStore::Tags
BTBTAGELastLevel::tags(const TageMeta &meta, Addr pc) const
{
    Store::Tags result;
    for (unsigned t = 0; t < result.size(); ++t) {
        result[t] = ((pc >> 1) ^ (pc >> 14) ^ meta.tagFoldedHist[t].get() ^
                     (meta.altTagFoldedHist[t].get() << 1)) & 0x1fff;
    }
    return result;
}

void
BTBTAGELastLevel::completeFetches()
{
    llbp.fills += store.complete(curTick());
}

void
BTBTAGELastLevel::request(uint16_t id, bool ahead)
{
    if (store.request(id, curTick(), FetchCycles * clock->clockPeriod())) {
        if (ahead)
            ++llbp.early;
        else
            ++llbp.demand;
    }
}

void
BTBTAGELastLevel::advance(ThreadID tid, Addr pc)
{
    contexts[tid].push(pc);
    ++llbp.advances;
    request(contexts[tid].id(0), true);
}

void
BTBTAGELastLevel::checkpoint(TageMeta &meta, ThreadID tid)
{
    meta.lastLevel = std::make_shared<LastLevelMeta>();
    meta.lastLevel->checkpoint = contexts[tid];
    meta.lastLevel->id = contexts[tid].id(ContextDistance);
}

void
BTBTAGELastLevel::putPCHistory(Addr pc, const History &hist,
                              std::vector<FullBTBPrediction> &preds)
{
    BTBTAGE::putPCHistory(pc, hist, preds);
    const auto tid = preds.front().tid;
    auto meta = std::static_pointer_cast<TageMeta>(getPredictionMeta(tid));
    checkpoint(*meta, tid);
    auto &extra = *meta->lastLevel;
    completeFetches();
    auto row = store.cached(extra.id);
    if (!row && store.find(extra.id)) {
        request(extra.id, false);
        ++llbp.late;
    }
    if (!row)
        return;
    ++llbp.resident;
    for (unsigned s = getDelay(); s < preds.size(); ++s) {
        for (auto &entry : preds[s].btbEntries) {
            if (!entry.valid || !entry.branch.isCond)
                continue;
            const auto branch = entry.branch.pc;
            const auto &base = meta->preds.at(branch);
            const auto best = row->match(tags(*meta, branch),
                                         std::max(0, base.finalProviderTable));
            if (!best)
                continue;
            extra.votes[branch] = *best;
            entry.taken = best->count >= 0;
            auto &info = preds[s].tageInfoForMgscs.at(branch);
            info.tage_final_provider_table = best->table;
            info.tage_main_taken = info.tage_pred_taken = entry.taken;
            info.tage_pred_conf_high = best->strength() == 3;
            info.tage_pred_conf_mid = best->strength() == 1 ||
                                      best->strength() == 2;
            info.tage_pred_conf_low = best->strength() == 0;
            info.tage_pred_alt_diff = entry.taken != base.taken;
        }
    }
}

void
BTBTAGELastLevel::refreshPredictionMeta(Addr pc, const History &hist,
                                       FullBTBPrediction &pred)
{
    BTBTAGE::refreshPredictionMeta(pc, hist, pred);
    checkpoint(*std::static_pointer_cast<TageMeta>(getPredictionMeta(pred.tid)),
               pred.tid);
}

void
BTBTAGELastLevel::specUpdatePHist(const History &hist, FullBTBPrediction &pred,
                                 const PathHistoryUpdate &u)
{
    BTBTAGE::specUpdatePHist(hist, pred, u);
    const auto taken = pred.getTakenEntry();
    if (taken.valid && !taken.branch.isCond)
        advance(pred.tid, taken.branch.pc);
}

void
BTBTAGELastLevel::recoverPHist(const History &hist,
                              const HistoryRecoveryContext &ctx,
                              const PathHistoryUpdate &u)
{
    BTBTAGE::recoverPHist(hist, ctx, u);
    auto meta = std::static_pointer_cast<TageMeta>(ctx.predMetas[getComponentIdx()]);
    contexts[ctx.tid] = meta->lastLevel->checkpoint;
    completeFetches();
    llbp.dropped += store.squash();
    ++llbp.recoveries;
    if (u.taken && u.unconditional)
        advance(ctx.tid, u.pc);
}

void
BTBTAGELastLevel::commitBranch(const PredictionUpdateContext &ctx,
                              const BranchOutcome &outcome)
{
    BTBTAGE::commitBranch(ctx, outcome);
    if (!outcome.branch.isCond)
        return;
    const auto pc = outcome.branch.pc;
    auto meta = std::static_pointer_cast<TageMeta>(ctx.predMetas[getComponentIdx()]);
    const auto it = meta->preds.find(pc);
    if (it == meta->preds.end())
        return;
    ++llbp.candidates;
    const auto &base = it->second;
    const auto &extra = *meta->lastLevel;
    const auto vote = extra.votes.find(pc);
    const bool provided = vote != extra.votes.end();
    const bool predicted = provided ? vote->second.count >= 0 : base.taken;
    const bool correct = predicted == outcome.taken;
    int table = base.finalProviderTable;
    completeFetches();
    if (provided) {
        ++llbp.served;
        if (predicted != base.taken) {
            if (correct)
                ++llbp.fixed;
            else
                ++llbp.broken;
        }
        table = vote->second.table;
        auto row = store.cached(extra.id);
        auto p = row ? row->match(tags(*meta, pc), table, table) : nullptr;
        if (p)
            p->train(outcome.taken);
        else
            ++llbp.evictedUpdates;
    }
    if (correct || table == 7)
        return;
    auto row = store.cached(extra.id);
    if (!row) {
        if (store.find(extra.id)) {
            ++llbp.skipped;
            return;
        }
        row = &store.create(extra.id);
    }
    const auto keys = tags(*meta, pc);
    if (!row->match(keys, table + 1, table + 1)) {
        row->allocate(keys, table + 1, outcome.taken);
        ++llbp.learned;
    }
}

} // namespace gem5::branch_prediction::btb_pred
