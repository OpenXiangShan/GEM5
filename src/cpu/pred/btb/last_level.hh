#ifndef __CPU_PRED_BTB_LAST_LEVEL_HH__
#define __CPU_PRED_BTB_LAST_LEVEL_HH__

#include <unordered_map>

#include "cpu/pred/btb/btb_tage.hh"
#include "cpu/pred/btb/last_level_store.hh"
#include "params/BTBTAGELastLevel.hh"

namespace gem5::branch_prediction::btb_pred
{

struct LastLevelMeta
{
    ContextHistory checkpoint;
    uint16_t id;
    std::unordered_map<Addr, LastLevelStore::Pattern> votes;
};

// Extend the predicted direction while preserving the native TAGE metadata
// and training path. The last-level patterns train separately at commit.
class BTBTAGELastLevel : public BTBTAGE
{
    using History = boost::dynamic_bitset<>;
    using Store = LastLevelStore;

    Store store;
    std::vector<ContextHistory> contexts;
    const ClockDomain *clock;
    static constexpr unsigned FetchCycles = 6;
    static constexpr unsigned ContextDistance = 4;

    struct Counters : public statistics::Group
    {
        explicit Counters(statistics::Group *parent);
        statistics::Scalar advances, recoveries, early, demand, fills, dropped;
        statistics::Scalar resident, late, candidates, served, fixed, broken;
        statistics::Scalar learned, evictedUpdates, skipped;
    } llbp;

    Store::Tags tags(const TageMeta &meta, Addr pc) const;
    void advance(ThreadID tid, Addr pc);
    void checkpoint(TageMeta &meta, ThreadID tid);
    void completeFetches();
    void request(uint16_t id, bool ahead);

  public:
    explicit BTBTAGELastLevel(const BTBTAGELastLevelParams &p);
    void putPCHistory(Addr pc, const History &hist,
                      std::vector<FullBTBPrediction> &preds) override;
    void refreshPredictionMeta(Addr pc, const History &hist,
                               FullBTBPrediction &pred) override;
    void specUpdatePHist(const History &hist, FullBTBPrediction &pred,
                         const PathHistoryUpdate &update) override;
    void recoverPHist(const History &hist, const HistoryRecoveryContext &ctx,
                      const PathHistoryUpdate &update) override;
    void commitBranch(const PredictionUpdateContext &ctx,
                      const BranchOutcome &outcome) override;
};

} // namespace gem5::branch_prediction::btb_pred
#endif
