#include "base/logging.hh"
#include "cpu/pred/btb/btb_ittage.hh"
#include "cpu/pred/btb/btb_ubtb.hh"
#include "sim/eventq.hh"

namespace
{

using namespace gem5;
using namespace gem5::branch_prediction::btb_pred;

constexpr Addr Start = 0x1000;
constexpr Addr BaseTarget = 0x4000;

void
configure(TimedBaseBTBPredictorParams &p, const std::string &name,
          bool partitioned)
{
    p.name = name + (partitioned ? "_partitioned" : "_shared");
    p.eventq_index = 0;
    p.blockSize = 32;
    p.predictWidth = 32;
    p.enabled = true;
    p.numDelay = 0;
    p.trainingStage = TrainingStage::Commit;
    p.smtTidPartitioned = partitioned;
}

BranchInfo
indirect(Addr target)
{
    BranchInfo branch;
    branch.pc = Start + 4;
    branch.size = 4;
    branch.isIndirect = true;
    branch.target = target;
    return branch;
}

FullBTBPrediction
predict(TimedBaseBTBPredictor &predictor, ThreadID tid)
{
    std::vector<FullBTBPrediction> stages(1);
    stages[0].bbStart = Start;
    stages[0].tid = tid;
    stages[0].btbEntries.emplace_back(indirect(BaseTarget));
    predictor.putPCHistory(Start, boost::dynamic_bitset<>(64), stages);
    return stages[0];
}

void
train(TimedBaseBTBPredictor &predictor, ThreadID tid, Addr target,
      bool mispredicted = true)
{
    FetchTarget stream;
    stream.startPC = Start;
    stream.tid = tid;
    stream.predMetas[0] = predictor.getPredictionMeta(tid);
    BranchOutcome outcome;
    outcome.branch = indirect(target);
    outcome.tid = tid;
    outcome.taken = true;
    outcome.mispredicted = mispredicted;
    predictor.update(PredictionUpdateContext(stream), PreparedUpdate({outcome}));
}

void
checkUBTB(bool partitioned)
{
    UBTBParams p{};
    configure(p, "ubtb", partitioned);
    p.usingS3Pred = true;
    p.numEntries = 8;
    p.tagBits = 16;
    UBTB predictor(p);
    for (ThreadID tid : {0, 1}) {
        auto stage = predict(predictor, tid);
        panic_if(!stage.btbEntries.empty(), "Cold thread hit in uBTB");
        stage.btbEntries.emplace_back(indirect(BaseTarget + tid));
        stage.btbEntries.back().taken = true;
        predictor.updateUsingS3Pred(stage);
    }
    for (ThreadID tid : {0, 1}) {
        const auto stage = predict(predictor, tid);
        panic_if(stage.btbEntries.size() != 1 ||
                 stage.btbEntries.front().branch.target != BaseTarget + tid,
                 "Wrong uBTB target for thread %u", tid);
    }
}

void
checkITTAGE(bool partitioned)
{
    BTBITTAGEParams p{};
    configure(p, "ittage", partitioned);
    p.numPredictors = 1;
    p.tableSizes = {16};
    p.TTagBitSizes = {12};
    p.TTagPcShifts = {5};
    p.histLengths = {8};
    p.maxHistLen = 64;
    p.numTablesToAlloc = 1;
    BTBITTAGE predictor(p);
    auto target = [&](ThreadID tid) {
        return predict(predictor, tid).btbEntries.at(0).branch.target;
    };
    for (ThreadID tid : {0, 1}) {
        panic_if(target(tid) != BaseTarget, "Cold thread hit in ITTAGE");
        train(predictor, tid, BaseTarget + 0x100 + tid);
        panic_if(target(tid) != BaseTarget + 0x100 + tid,
                 "ITTAGE missed its trained target");
    }
    if (!partitioned) {
        // Thread 0 predicted its own provider before thread 1 replaced the row.
        // Two mismatches would drain the replacement's initial counter of 2.
        train(predictor, 0, BaseTarget, false);
        train(predictor, 0, BaseTarget, false);
    }
    // One direct-mapped table makes the collision deterministic in shared mode.
    panic_if(target(0) != (partitioned ? BaseTarget + 0x100 : BaseTarget),
             "Unexpected ITTAGE replacement domain");
    panic_if(target(1) != BaseTarget + 0x101, "Wrong ITTAGE replacement target");
}

} // anonymous namespace

int
main()
{
    gem5::curEventQueue(gem5::getEventQueue(0));
    for (bool partitioned : {false, true}) {
        checkUBTB(partitioned);
        checkITTAGE(partitioned);
    }
    return 0;
}
