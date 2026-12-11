#ifndef __CPU_O3_MDP_ORACLE_MDP_HH__
#define __CPU_O3_MDP_ORACLE_MDP_HH__

#include <deque>
#include <map>
#include <vector>

#include "cpu/difftest.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/regfile.hh"
#include "cpu/valuepred/valuepred_unit.hh"
#include "enums/MDPOracleMode.hh"
#include "params/OracleMDP.hh"

namespace gem5::o3
{
class CPU;
class LSQUnit;
class OracleNemu;

class OracleMDP : public valuepred::VPUnit
{
  public:
    PARAMS(OracleMDP);
    explicit OracleMDP(const Params &p);
    ~OracleMDP() override;

    // Optional O3 hooks. The VP base supplies late writeback and recovery.
    void adjustPrediction(const DynInstPtr &, bool loadBarrier,
                          std::vector<InstSeqNum> &, bool &strictWait,
                          bool &predicted);
    void insertStore(const DynInstPtr &);
    void prepareLoad(const DynInstPtr &, bool normalLoad);
    void tick(LSQUnit &);
    void notifyViolation(const DynInstPtr &load, const DynInstPtr &store);
    void recordReplay() { ++oracleStats.mdpReplays; }
    void annotate(const DynInstPtr &, CPU *);
    void verify(const DynInstPtr &, RegVal actual);
    void validateAddress(const DynInstPtr &, bool committed = false);
    void retire(const DynInstPtr &);
    valuepred::VPPredictionCandidate predict(const valuepred::VPPredictRequest &) override
    {
        return {};
    }
    valuepred::VPPredictionCandidate latePredict(
        const valuepred::VPLatePredictRequest &,
        valuepred::VPPredictionRecord *) override;
    void update(const valuepred::VPUpdateInfo &, const valuepred::VPPredictionRecord *,
                const valuepred::VPFeedback &) override;
    void specUpdate(const valuepred::VPSpecUpdateInfo &) override {}
    void squash(ThreadID, uint64_t) override;
    ValuePredType getValuePredictorType() override
    {
        return ValuePredType::MemoryRenaming;
    }

  private:
    const MDPOracleMode mode;

    struct Record : valuepred::VPPredictionRecord
    {
        Addr address = 0;
        unsigned bytes = 0;
        bool known = false;
        bool dependencyKnown = false;
        bool hadRaw = false;
        bool addressMismatchCounted = false;
        bool fullCover = false;
        bool valueReady = false;
        std::vector<uint64_t> nativeStores;
        DynInstPtr producer;
        VirtRegId dataSource;
        uint64_t appliedCycle = 0;
        uint64_t leadCycles = 0;
    };

    struct Relation
    {
        bool known = false;
        DynInstPtr producer;
        bool fullCover = false;
    };
    Relation relation(const DynInstPtr &, bool count = false);

    struct Stats : statistics::Group
    {
        explicit Stats(statistics::Group *);
        statistics::Scalar queries, known, unknown;
        statistics::Scalar unknownLoadAddress, unknownOlderStoreAddress;
        statistics::Scalar committedLoads, committedKnownAddress, committedKnownDependencies;
        statistics::Scalar raw, noRaw;
        statistics::Scalar committedRawLoads, committedBypasses, committedBypassLeadCycles;
        statistics::Scalar addressLoads, knownAddressLoads, wrongPathLoads;
        statistics::Scalar ssPredictions, ssTrue, ssFalse, ssUnknown;
        statistics::Scalar ssBlocks, ssTrueBlocks, ssFalseBlocks, ssUnknownBlocks;
        statistics::Scalar suppressed, exactWaits, disabledPredictions;
        statistics::Scalar bypasses, registerBypasses, sqBypasses;
        statistics::Scalar preAddressBypasses, verified, valueMismatches;
        statistics::Scalar addressMismatches, earlyCycles, rawViolations;
        statistics::Scalar knownRawViolations, uncoveredRawViolations;
        statistics::Scalar mdpReplays, privateSnapshots, resyncs, retiredUnmatched;
    } oracleStats;

    struct Trace
    {
        Addr pc = 0, address = 0, vaddr = 0;
        bool load = false, translated = false;
    };
    CPU *cpu = nullptr;
    std::unique_ptr<OracleNemu> shadow;
    void *privateMemory = nullptr;
    riscv64_CPU_regfile regs{};
    bool suspended = false;
    bool needsResync = false;
    uint64_t cursor = 0, traceBase = 0;
    std::deque<Trace> trace;
    std::map<uint64_t, uint64_t> positions;
    bool initialize(CPU *);
    void attach(const DynInstPtr &);
    bool translate(Addr va, const riscv64_CPU_regfile &, Addr &pa);
};

} // namespace gem5::o3
#endif
