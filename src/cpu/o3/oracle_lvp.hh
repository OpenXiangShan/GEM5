#ifndef __CPU_O3_ORACLE_LVP_HH__
#define __CPU_O3_ORACLE_LVP_HH__

#include <deque>
#include <memory>
#include <unordered_map>

#include "cpu/difftest.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/valuepred/valuepred_unit.hh"
#include "params/OracleLVP.hh"

namespace gem5::valuepred { class IdealConstantLVP; }

namespace gem5::o3
{

class CPU;
class OracleNemu;
class LoadSampler;
class SuccessorSampler;

class OracleLVP final : public valuepred::VPUnit
{
  public:
    PARAMS(OracleLVP);
    explicit OracleLVP(const Params &p);
    ~OracleLVP() override;

    void preDumpStats() override;
    void resetStats() override;
    void observe(CPU &cpu, const DynInstPtr &inst);
    void rewind(InstSeqNum through, bool reset);
    void checkCoverage(const DynInstPtr &inst);
    bool waitingForCommit() const { return serializing != 0; }

    // Fetch snapshots finite candidates. Only Rename advances the shadow.
    valuepred::VPPredictionCandidate
    predict(const valuepred::VPPredictRequest &) override;
    void specUpdate(const valuepred::VPSpecUpdateInfo &) override {}
    void squash(ThreadID, uint64_t) override;
    void commitInstruction(const valuepred::VPCommitInfo &) override;
    void update(const valuepred::VPUpdateInfo &,
                const valuepred::VPPredictionRecord *,
                const valuepred::VPFeedback &) override;
    void valueAvailable(const valuepred::VPValueAvailableInfo &,
                        valuepred::VPPredictionRecord *) override;
    ValuePredType getValuePredictorType() override
    {
        // Filtered candidates still require ordinary O3 verification and
        // recovery, including unfiltered Constant mispredictions.
        return source ? ValuePredType::IdealConstantLVP : ValuePredType::OracleLVP;
    }

  private:
    valuepred::IdealConstantLVP *const source;
    const bool passThrough;
    const bool sampleOnly;
    const bool lastValueOnly;
    std::unordered_map<Addr, RegVal> lastCommitted;

    struct Step
    {
        Addr pc;
        InstSeqNum seq;
        RegVal value = 0;
        bool predicted = false;
    };

    // The prefix is bound to live instructions. The suffix has already
    // executed in NEMU and is available for replay after a squash.
    std::deque<Step> trace;
    size_t bound = 0;
    InstSeqNum diverged = 0;
    InstSeqNum serializing = 0;
    bool syncRegs = false;
    bool syncMemory = false;
    std::unique_ptr<LoadSampler> sampler;
    SuccessorSampler *successor = nullptr;
    std::unique_ptr<OracleNemu> shadow;
    riscv64_CPU_regfile regs{};

    void synchronize(CPU &cpu);
    bool inRam(Addr va) const;
    void step(const DynInstPtr &inst, InstSeqNum seq);

    struct Stats : statistics::Group
    {
        explicit Stats(statistics::Group *parent);
        statistics::Scalar steps, replayed, wrongPathLoads, barriers;
        statistics::Scalar regSyncs, memorySyncs, issued, transientMismatches;
        statistics::Scalar eligibleLoads, mmioLoads, unsupportedLoads;
        statistics::Formula eligibleCoverage;
    } oracleStats;
};

} // namespace gem5::o3
#endif
