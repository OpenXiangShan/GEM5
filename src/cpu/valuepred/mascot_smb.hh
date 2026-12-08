#ifndef __CPU_VALUEPRED_MASCOT_SMB_HH__
#define __CPU_VALUEPRED_MASCOT_SMB_HH__

#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/valuepred/smb_tables.hh"
#include "cpu/valuepred/valuepred_unit.hh"
#include "params/MascotSMB.hh"

namespace gem5::valuepred
{

struct SmbRecord : VPPredictionRecord
{
    SmbTables::Prediction prediction;
    o3::DynInstPtr producer;
    uint64_t storeTail = 0;
    unsigned actualDistance = 0;
    unsigned bytes = 0;
    bool unsignedLoad = false;
    bool floating = false;
    bool bypassable = false;
    bool addressMismatch = false;
    bool valueReady = false;
    bool appliedTimeValid = false;
    uint64_t appliedCycle = 0;
};

class MascotSMB : public VPUnit
{
  public:
    PARAMS(MascotSMB);
    explicit MascotSMB(const Params &p);
    const unsigned bypassWidth;
    const bool registerSource;
    SmbTables tables;
    VPPredictionCandidate predict(const VPPredictRequest &) override
    { return {}; } // Prediction is made at LSQ admission, with store identity.
    VPPredictionCandidate latePredict(const VPLatePredictRequest &,
                                     VPPredictionRecord *) override;
    void update(const VPUpdateInfo &, const VPPredictionRecord *,
                const VPFeedback &) override;
    void predictionApplied(const VPPredictionAppliedInfo &,
                           VPPredictionRecord *) override;
    void specUpdate(const VPSpecUpdateInfo &) override {}
    void squash(ThreadID, uint64_t) override {}
    ValuePredType getValuePredictorType() override
    { return ValuePredType::MemoryRenaming; }

    struct Stats : statistics::Group
    {
        explicit Stats(statistics::Group *parent);
        statistics::Scalar predictions, dependentPredictions, lowConfidence;
        statistics::Scalar nondependenceHits, mapped, bypasses, correct;
        statistics::Scalar verified, squashes, addressSquashes, valueSquashes;
        statistics::Scalar addressMismatches, valueMismatches;
        statistics::Scalar dependentAllocations, nondependentAllocations;
        statistics::Scalar updates, opportunities, unsupported, storeNotReady;
        statistics::Scalar registerBypasses, sqBypasses, admissionBypasses;
        statistics::Scalar postIssueBypasses, addressUnknownBypasses, correctLeadCycles;
    } smbStats;
};

} // namespace gem5::valuepred
#endif
