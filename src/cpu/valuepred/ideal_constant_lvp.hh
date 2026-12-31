#ifndef __IDEAL_CONSTANT_LVP_HH__
#define __IDEAL_CONSTANT_LVP_HH__

#include <deque>
#include <unordered_map>
#include <vector>

#include "base/sat_counter.hh"
#include "base/types.hh"
#include "cpu/valuepred/valuepred_unit.hh"
#include "params/IdealConstantLVP.hh"

namespace gem5
{

namespace valuepred
{

class IdealConstantLVP : public VPUnit
{
  private:
    using Params = IdealConstantLVPParams;

    struct ICEntry
    {
        SatCounter16 confidence;
        RegVal value;

        ICEntry(unsigned sat_counter_bits, RegVal v)
            : confidence(sat_counter_bits, 0), value(v)
        {
        }
    };

    std::vector<std::unordered_map<Addr, ICEntry>> idealConstTables;

    struct History
    {
        Addr pc = 0;
        RegVal prev = 0, last = 0;
        unsigned count = 0;
    };
    struct Transition
    {
        uint16_t tag = 0;
        unsigned count = 0;
        RegVal value = 0;
    };
    struct ContextRecord : VPPredictionRecord
    {
        unsigned index = 0;
        uint16_t tag = 0;
    };
    static constexpr unsigned Histories = 128, Transitions = 1024;
    const unsigned threshold;
    std::vector<History> histories;
    std::vector<Transition> transitions;
    statistics::Scalar contextIssued, contextCorrect;
    History &history(Addr pc, ThreadID tid);
    Transition &transition(unsigned index, ThreadID tid);

    struct PeriodRecord : VPPredictionRecord {};
    struct PeriodEntry
    {
        Addr pc = 0;
        unsigned next = 0, filled = 0, best = 0;
        std::vector<RegVal> values;
        std::vector<uint16_t> streak;
    };
    struct Pending
    {
        struct Load
        {
            uint64_t seq;
            Addr pc;
            uint64_t history;
            bool usedPath = false;
            bool hasPeriod = false;
            RegVal periodValue = 0;
        };
        uint64_t history = 0;
        std::deque<Load> loads;
        std::unordered_map<Addr, unsigned> counts;
        void remove(Addr pc);
    };
    struct Credit
    {
        uint16_t tag = 0;
        unsigned score = 0;
    };
    static constexpr unsigned CreditSlots = 256;
    struct PathEntry
    {
        uint64_t key = 0;
        RegVal value = 0;
        unsigned count = 0;
    };
    static constexpr unsigned PathSlots = 1024;
    const unsigned matches, slots, maxLag, penalty, pathThreshold;
    const bool associative;
    std::vector<PathEntry> paths;
    statistics::Scalar pathIssued, pathCorrect;
    PathEntry &pathEntry(uint64_t key, ThreadID tid, bool train);
    std::vector<Credit> credits;
    Credit &credit(Addr pc, ThreadID tid);
    static uint16_t creditTag(Addr pc) { return (pc >> 9) ^ (pc >> 25); }
    std::vector<PeriodEntry> periods;
    std::vector<Pending> pending;
    statistics::Scalar periodIssued, periodCorrect;
    PeriodEntry &periodEntry(Addr pc, ThreadID tid);
    void trainPeriod(const VPUpdateInfo &info);

    const unsigned satCounterBits;
    const bool resetConfidence;

    VPResult doPredict(Addr pc, ThreadID tid) const;
    void doUpdate(Addr pc, ThreadID tid, RegVal actualValue);

  public:
    IdealConstantLVP(const Params &params);
    static bool isPeriod(const VPPredictionRecord *record)
    {
        return dynamic_cast<const PeriodRecord *>(record) != nullptr;
    }

    std::string name() const override { return "IdealConstantLVP"; }

    VPPredictionCandidate predict(const VPPredictRequest &request) override;

    void update(const VPUpdateInfo &updateInfo, const VPPredictionRecord *record,
            const VPFeedback &feedback) override;

    void specUpdate(const VPSpecUpdateInfo &specUpdateInfo) override;

    void squash(ThreadID tid, const uint64_t seq_no) override;

    virtual ValuePredType getValuePredictorType() override { return ValuePredType::IdealConstantLVP; }
};

} // namespace valuepred

} // namespace gem5

#endif // __IDEAL_CONSTANT_LVP_HH__
