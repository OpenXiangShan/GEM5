#ifndef __CPU_VALUEPRED_ORACLE_MDP_HH__
#define __CPU_VALUEPRED_ORACLE_MDP_HH__

#include <deque>
#include <map>

#include "cpu/difftest.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/regfile.hh"
#include "cpu/valuepred/valuepred_unit.hh"
#include "params/OracleMDP.hh"

namespace gem5::o3
{
class CPU;
}

namespace gem5::valuepred
{

class OracleNemu;

struct OracleRecord : VPPredictionRecord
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
    o3::DynInstPtr producer;
    o3::VirtRegId dataSource;
    uint64_t appliedCycle = 0;
    uint64_t leadCycles = 0;
};

class OracleMDP : public VPUnit
{
  public:
    PARAMS(OracleMDP);
    explicit OracleMDP(const Params &p);
    ~OracleMDP();
    const std::string mode;
    void annotate(const o3::DynInstPtr &, o3::CPU *);
    struct Relation
    {
        bool known = false;
        o3::DynInstPtr producer;
        bool fullCover = false;
    };
    Relation relation(const o3::DynInstPtr &, bool count = false);
    void verify(const o3::DynInstPtr &, RegVal actual);
    void validateAddress(const o3::DynInstPtr &, bool committed = false);
    void retire(const o3::DynInstPtr &);
    VPPredictionCandidate predict(const VPPredictRequest &) override
    {
        return {};
    }
    VPPredictionCandidate latePredict(const VPLatePredictRequest &,
                                     VPPredictionRecord *) override;
    void update(const VPUpdateInfo &, const VPPredictionRecord *,
                const VPFeedback &) override;
    void specUpdate(const VPSpecUpdateInfo &) override {}
    void squash(ThreadID, uint64_t) override;
    ValuePredType getValuePredictorType() override
    {
        return ValuePredType::MemoryRenaming;
    }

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

  private:
    struct Trace
    {
        Addr pc = 0, address = 0, vaddr = 0;
        bool load = false, translated = false;
    };
    o3::CPU *cpu = nullptr;
    std::unique_ptr<OracleNemu> shadow;
    void *privateMemory = nullptr;
    riscv64_CPU_regfile regs{};
    bool suspended = false;
    bool needsResync = false;
    uint64_t cursor = 0, traceBase = 0;
    std::deque<Trace> trace;
    std::map<uint64_t, uint64_t> positions;
    bool initialize(o3::CPU *);
    void attach(const o3::DynInstPtr &);
    bool translate(Addr va, const riscv64_CPU_regfile &, Addr &pa);
};

} // namespace gem5::valuepred
#endif
