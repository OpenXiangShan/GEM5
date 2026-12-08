#include "cpu/valuepred/mascot_smb.hh"

#include "cpu/o3/dyn_inst.hh"

namespace gem5::valuepred
{

MascotSMB::MascotSMB(const Params &p)
    : VPUnit(p), bypassWidth(p.bypassWidth), registerSource(p.registerSource),
      tables(true, p.bypassCounterBits), smbStats(this)
{
    fatal_if(numThreads != 1, "MASCOT SMB experiment requires one thread");
}

VPPredictionCandidate
MascotSMB::latePredict(const VPLatePredictRequest &, VPPredictionRecord *base)
{
    auto *record = dynamic_cast<SmbRecord *>(base);
    VPPredictionCandidate result;
    if (record && record->valueReady)
        result.result = {true, record->predictedValue};
    return result;
}

void
MascotSMB::predictionApplied(const VPPredictionAppliedInfo &info,
                              VPPredictionRecord *base)
{
    auto *record = dynamic_cast<SmbRecord *>(base);
    if (record && !record->appliedTimeValid) {
        record->appliedCycle = info.cycle;
        record->appliedTimeValid = true;
    }
}

void
MascotSMB::update(const VPUpdateInfo &, const VPPredictionRecord *base,
                  const VPFeedback &)
{
    const auto *record = dynamic_cast<const SmbRecord *>(base);
    if (!record)
        return;
    ++smbStats.updates;
    if (record->bypassable)
        ++smbStats.opportunities;
    auto result = tables.train(record->prediction, record->actualDistance,
                               record->bypassable);
    if (result.allocatedBank >= 0) {
        if (record->actualDistance)
            ++smbStats.dependentAllocations;
        else
            ++smbStats.nondependentAllocations;
    }
}

MascotSMB::Stats::Stats(statistics::Group *parent)
    : statistics::Group(parent),
#define SMB_STAT(field, description) \
      ADD_STAT(field, statistics::units::Count::get(), description)
      SMB_STAT(predictions, "SMB eligible load predictor lookups"),
      SMB_STAT(dependentPredictions, "Nonzero predicted store distances"),
      SMB_STAT(lowConfidence, "Dependent lookups suppressed by u/b confidence"),
      SMB_STAT(nondependenceHits, "Explicit nondependence context hits"),
      SMB_STAT(mapped, "High-confidence predictions mapped to live stores"),
      SMB_STAT(bypasses, "Store data values applied before real load completion"),
      SMB_STAT(correct, "Applied values with matching address and value"),
      SMB_STAT(verified, "Applied predictions verified on nonfaulting load completion"),
      SMB_STAT(squashes, "SMB mispredictions requesting a younger-instruction squash"),
      SMB_STAT(addressSquashes, "SMB squash requests with an address/producer mismatch"),
      SMB_STAT(valueSquashes, "SMB squash requests with a value mismatch"),
      SMB_STAT(addressMismatches, "Applied values failing address/producer checks"),
      SMB_STAT(valueMismatches, "Applied values differing from actual load value"),
      SMB_STAT(dependentAllocations, "Allocated dependence contexts"),
      SMB_STAT(nondependentAllocations, "Allocated nondependence contexts"),
      SMB_STAT(updates, "Committed eligible load training instances"),
      SMB_STAT(opportunities, "Committed full no-offset forwarding opportunities"),
      SMB_STAT(unsupported, "Loads outside ordinary scalar SMB support"),
      SMB_STAT(storeNotReady, "Mapped load cycles waiting for store data"),
      SMB_STAT(registerBypasses, "Bypasses reading a ready uncommitted store source register"),
      SMB_STAT(sqBypasses, "Bypasses reading saved SQ data"),
      SMB_STAT(admissionBypasses, "Bypasses applied during load admission"),
      SMB_STAT(postIssueBypasses, "Bypasses applied after real load issue"),
      SMB_STAT(addressUnknownBypasses, "Bypasses with a load or store address not ready"),
      SMB_STAT(correctLeadCycles, "Completion minus application cycles for verified correct bypasses")
#undef SMB_STAT
{}

} // namespace gem5::valuepred
