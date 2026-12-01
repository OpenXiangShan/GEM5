#include <gtest/gtest.h>

#include <memory>

#include "cpu/pred/btb/common.hh"
#include "cpu/pred/btb/microtage.hh"

namespace gem5
{

namespace branch_prediction
{

namespace btb_pred
{

namespace test
{

namespace
{

BTBEntry
makeCondEntry(Addr pc, int ctr = -1)
{
    BTBEntry entry;
    entry.valid = true;
    entry.branch.pc = pc;
    entry.branch.target = pc + 4;
    entry.branch.size = 4;
    entry.branch.isCond = true;
    entry.ctr = ctr;
    return entry;
}

BranchOutcome
makeBranchOutcome(const BTBEntry &entry, bool taken, bool mispredicted)
{
    BranchOutcome outcome;
    outcome.branch = entry.branch;
    outcome.taken = taken;
    outcome.mispredicted = mispredicted;
    return outcome;
}

FullBTBPrediction
makeStagePred(Addr start_pc, const std::vector<BTBEntry> &entries,
              const std::vector<std::pair<Addr, bool>> &directions)
{
    FullBTBPrediction pred;
    pred.tid = 0;
    pred.asidHash = 0;
    pred.bbStart = start_pc;
    pred.btbEntries.assign(entries.begin(), entries.end());
    for (auto &entry : pred.btbEntries) {
        for (const auto &direction : directions) {
            if (entry.branch.pc == direction.first) {
                entry.taken = direction.second;
            }
        }
    }
    return pred;
}

} // namespace

class MicroTAGES3UpdateTest : public ::testing::Test
{
  protected:
    void
    SetUp() override
    {
        tage = std::make_unique<MicroTAGE>(4, 1, 32, 4);
        tage->usingS3Pred = true;
    }

    void
    primePrediction(MicroTAGE *tage, const FullBTBPrediction &seed)
    {
        auto copied = seed;
        std::vector<FullBTBPrediction> stage_preds(1);
        stage_preds[0] = copied;
        tage->putPCHistory(seed.bbStart, boost::dynamic_bitset<>(64), stage_preds);
    }

    bool
    predictTaken(MicroTAGE *predictor, Addr start_pc, const BTBEntry &entry)
    {
        std::vector<FullBTBPrediction> stage_preds(1);
        stage_preds[0].tid = 0;
        stage_preds[0].bbStart = start_pc;
        stage_preds[0].btbEntries = {entry};
        predictor->putPCHistory(start_pc, boost::dynamic_bitset<>(64), stage_preds);
        return stage_preds[0].btbEntries.front().taken;
    }

    std::unique_ptr<MicroTAGE> tage;
};

TEST_F(MicroTAGES3UpdateTest, FunctionalUpdateBypassedWhenUsingS3Pred)
{
    BTBEntry entry = makeCondEntry(0x1000, -1);
    FullBTBPrediction seed = makeStagePred(0x1000, {entry}, {{entry.branch.pc, false}});
    primePrediction(tage.get(), seed);

    FetchTarget stream;
    stream.startPC = 0x1000;
    stream.setPredictedBranches({entry});
    const PredictionUpdateContext context(stream);
    PreparedUpdate update(
        std::vector<BranchOutcome>{makeBranchOutcome(entry, true, false)});

    tage->update(context, update);
    EXPECT_FALSE(predictTaken(tage.get(), 0x1000, entry));
}

TEST_F(MicroTAGES3UpdateTest, LearnsFromS3TeacherDirection)
{
    BTBEntry entry = makeCondEntry(0x1000, -1);
    FullBTBPrediction seed = makeStagePred(0x1000, {entry}, {{entry.branch.pc, false}});
    primePrediction(tage.get(), seed);
    bool before = predictTaken(tage.get(), 0x1000, entry);

    FullBTBPrediction teacher = makeStagePred(0x1000, {entry}, {{entry.branch.pc, true}});
    tage->updateUsingS3Pred(teacher);

    bool after = predictTaken(tage.get(), 0x1000, entry);
    EXPECT_FALSE(before);
    EXPECT_TRUE(after);
}

TEST_F(MicroTAGES3UpdateTest, S3NoHitStatsMirrorPredictionAccounting)
{
    BTBEntry entry = makeCondEntry(0x1800, -1);
    FullBTBPrediction seed = makeStagePred(0x1800, {entry}, {{entry.branch.pc, false}});
    primePrediction(tage.get(), seed);

    FullBTBPrediction teacher = makeStagePred(0x1800, {entry}, {{entry.branch.pc, true}});
    tage->updateUsingS3Pred(teacher);

    EXPECT_EQ(tage->tageStats.s3UpdateEntries, 1ULL);
    EXPECT_EQ(tage->tageStats.s3UpdateNoHitUseBim, 1ULL);
    EXPECT_EQ(tage->tageStats.s3UpdateUseAlt, 1ULL);
    EXPECT_EQ(tage->tageStats.updateNoHitUseBim, 0ULL);
    EXPECT_EQ(tage->tageStats.updateUseAlt, 0ULL);
}

TEST_F(MicroTAGES3UpdateTest, S3UpdateOnReadAllocatesOnlyOnMiss)
{
    tage->updateOnRead = true;
    const auto entry = makeCondEntry(0x1800, -1);
    const auto seed = makeStagePred(0x1800, {entry}, {});
    primePrediction(tage.get(), seed);
    const auto meta = tage->threadMeta[0];
    ASSERT_FALSE(meta->preds.at(entry.branch.pc).mainInfo.found);

    auto teacher = seed;
    tage->updateUsingS3Pred(teacher);
    ASSERT_EQ(tage->tageStats.s3UpdateAllocSuccess, 1ULL);
    EXPECT_EQ(tage->tageStats.s3UpdateMispred, 0ULL);
    const auto provider = tage->generateSinglePrediction(entry, seed.bbStart, meta).mainInfo;
    ASSERT_TRUE(provider.found);
    EXPECT_EQ(provider.table, 0);
    EXPECT_EQ(provider.entry.counter, -1);

    // Keep the original prediction snapshot so only a reread sees the new provider.
    teacher = makeStagePred(seed.bbStart, {entry}, {{entry.branch.pc, true}});
    tage->updateUsingS3Pred(teacher);
    EXPECT_EQ(tage->tageStats.s3UpdateMispred, 1ULL);
    EXPECT_EQ(tage->tageStats.s3UpdateAllocSuccess, 1ULL);
    EXPECT_EQ(tage->tageTable[provider.table][provider.index][provider.way].counter, 0);
}

TEST_F(MicroTAGES3UpdateTest, ResolvedUpdateOnReadAllocatesOnlyOnMiss)
{
    tage->usingS3Pred = false;
    tage->updateOnRead = true;
    tage->setTrainingStage(PredictorTrainingStage::Resolve);
    const auto entry = makeCondEntry(0x1800, -1);
    const auto seed = makeStagePred(0x1800, {entry}, {});
    primePrediction(tage.get(), seed);
    const auto meta = tage->threadMeta[0];
    ASSERT_FALSE(meta->preds.at(entry.branch.pc).mainInfo.found);

    FetchTarget stream;
    stream.startPC = seed.bbStart;
    stream.predMetas[tage->getComponentIdx()] = meta;
    const PredictionUpdateContext context(stream);
    const PreparedUpdate correct(
        std::vector<BranchOutcome>{makeBranchOutcome(entry, false, false)});
    tage->doResolveUpdate(context, correct);
    ASSERT_EQ(tage->tageStats.updateAllocSuccess, 1ULL);
    const auto provider = tage->generateSinglePrediction(entry, seed.bbStart, meta).mainInfo;
    ASSERT_TRUE(provider.found);
    EXPECT_EQ(provider.table, 0);
    EXPECT_EQ(provider.entry.counter, -1);

    const PreparedUpdate wrong(
        std::vector<BranchOutcome>{makeBranchOutcome(entry, true, true)});
    tage->doResolveUpdate(context, wrong);
    EXPECT_EQ(tage->tageStats.updateAllocSuccess, 1ULL);
    EXPECT_EQ(tage->tageTable[provider.table][provider.index][provider.way].counter, 0);
}

TEST_F(MicroTAGES3UpdateTest, StopsTrainingAfterFirstTakenControl)
{
    BTBEntry first = makeCondEntry(0x1000, -1);
    BTBEntry second = makeCondEntry(0x1004, -1);
    FullBTBPrediction seed = makeStagePred(0x1000, {first, second},
                                           {{first.branch.pc, false}, {second.branch.pc, false}});
    primePrediction(tage.get(), seed);

    FullBTBPrediction teacher = makeStagePred(0x1000, {first, second},
                                              {{first.branch.pc, true}, {second.branch.pc, true}});
    tage->updateUsingS3Pred(teacher);

    EXPECT_TRUE(predictTaken(tage.get(), 0x1000, first));
    EXPECT_FALSE(predictTaken(tage.get(), 0x1000, second));
}

TEST_F(MicroTAGES3UpdateTest, MissingPredictionMetaSkipsSafely)
{
    FullBTBPrediction teacher = makeStagePred(0x2000, {makeCondEntry(0x2000)},
                                              {{0x2000, true}});
    EXPECT_NO_THROW(tage->updateUsingS3Pred(teacher));
}

TEST_F(MicroTAGES3UpdateTest, S3AllocationCountersStaySplitFromNormalUpdateCounters)
{
    BTBEntry entry = makeCondEntry(0x3000, -1);
    FullBTBPrediction seed = makeStagePred(0x3000, {entry}, {{entry.branch.pc, false}});
    primePrediction(tage.get(), seed);

    auto meta = tage->threadMeta[0];
    ASSERT_NE(meta, nullptr);

    uint64_t allocated_table = 0;
    uint64_t allocated_index = 0;
    uint64_t allocated_way = 0;
    bool allocated = tage->handleNewEntryAllocation(
        seed.bbStart, entry, true, 0, meta, seed.asidHash,
        MicroTAGE::TrainingMode::S3Update,
        allocated_table, allocated_index, allocated_way);

    EXPECT_TRUE(allocated);
    EXPECT_EQ(tage->tageStats.s3UpdateAllocSuccess, 1ULL);
    EXPECT_EQ(tage->tageStats.updateAllocSuccess, 0ULL);
}

TEST_F(MicroTAGES3UpdateTest, S3AllocationFailureAndResetCountersStaySplit)
{
    BTBEntry entry = makeCondEntry(0x3800, -1);
    FullBTBPrediction seed = makeStagePred(0x3800, {entry}, {{entry.branch.pc, false}});
    primePrediction(tage.get(), seed);

    auto meta = tage->threadMeta[0];
    ASSERT_NE(meta, nullptr);

    const unsigned blocked_table = tage->numPredictors - 1;
    Addr blocked_index = tage->getTageIndex(
        seed.bbStart, blocked_table, meta->indexFoldedHist[blocked_table].get(),
        seed.asidHash);
    auto &blocked_way = tage->tageTable[blocked_table][blocked_index][0];
    blocked_way = MicroTAGE::TageEntry(0x55, 3, entry.branch.pc);
    blocked_way.useful = true;

    tage->usefulResetCnt = 255;

    uint64_t allocated_table = 0;
    uint64_t allocated_index = 0;
    uint64_t allocated_way = 0;
    bool allocated = tage->handleNewEntryAllocation(
        seed.bbStart, entry, true, blocked_table, meta, seed.asidHash,
        MicroTAGE::TrainingMode::S3Update,
        allocated_table, allocated_index, allocated_way);

    EXPECT_FALSE(allocated);
    EXPECT_EQ(tage->tageStats.s3UpdateAllocFailure, 1ULL);
    EXPECT_EQ(tage->tageStats.updateAllocFailure, 0ULL);
    EXPECT_EQ(tage->tageStats.s3UpdateResetU, 1ULL);
    EXPECT_EQ(tage->tageStats.updateResetU, 0ULL);
    EXPECT_EQ(tage->tageStats.s3UpdateAllocFailureNoValidTable, 1ULL);
    EXPECT_EQ(tage->tageStats.updateAllocFailureNoValidTable, 0ULL);
}

TEST_F(MicroTAGES3UpdateTest, AllocationPrefersEmptyThenWeakWay)
{
    auto two_way_tage = std::make_unique<MicroTAGE>(4, 2, 32, 4);
    const auto entry = makeCondEntry(0x4000);
    const auto seed = makeStagePred(0x4000, {entry}, {});
    primePrediction(two_way_tage.get(), seed);

    auto meta = two_way_tage->threadMeta[0];
    const Addr index = two_way_tage->getTageIndex(
        seed.bbStart, 0, meta->indexFoldedHist[0].get(), seed.asidHash);
    auto &set = two_way_tage->tageTable[0][index];
    set[0] = MicroTAGE::TageEntry(0x55, 0, 0x5000);

    uint64_t allocated_table = 0;
    uint64_t allocated_index = 0;
    uint64_t allocated_way = 0;
    ASSERT_TRUE(two_way_tage->handleNewEntryAllocation(
        seed.bbStart, entry, true, 0, meta, seed.asidHash,
        MicroTAGE::TrainingMode::S3Update,
        allocated_table, allocated_index, allocated_way));
    EXPECT_EQ(allocated_table, 0);
    EXPECT_EQ(allocated_way, 1);
    EXPECT_EQ(set[0].pc, 0x5000);

    set[0].counter = 2;
    const auto next_entry = makeCondEntry(0x4004);
    ASSERT_TRUE(two_way_tage->handleNewEntryAllocation(
        seed.bbStart, next_entry, false, 0, meta, seed.asidHash,
        MicroTAGE::TrainingMode::S3Update,
        allocated_table, allocated_index, allocated_way));
    EXPECT_EQ(allocated_table, 0);
    EXPECT_EQ(allocated_way, 1);
    EXPECT_EQ(set[0].counter, 2);
    EXPECT_EQ(set[1].pc, next_entry.branch.pc);
    EXPECT_EQ(set[1].counter, -1);
    EXPECT_FALSE(set[1].useful);
}

TEST_F(MicroTAGES3UpdateTest, AllocationReplacesStrongNotUsefulWay)
{
    const auto entry = makeCondEntry(0x4000);
    const auto seed = makeStagePred(0x4000, {entry}, {});
    primePrediction(tage.get(), seed);

    auto meta = tage->threadMeta[0];
    const Addr index = tage->getTageIndex(
        seed.bbStart, 0, meta->indexFoldedHist[0].get(), seed.asidHash);
    auto &way = tage->tageTable[0][index][0];
    way = MicroTAGE::TageEntry(0x55, 3, 0x5000);

    uint64_t allocated_table = 0;
    uint64_t allocated_index = 0;
    uint64_t allocated_way = 0;
    ASSERT_TRUE(tage->handleNewEntryAllocation(
        seed.bbStart, entry, true, 0, meta, seed.asidHash,
        MicroTAGE::TrainingMode::S3Update,
        allocated_table, allocated_index, allocated_way));
    EXPECT_EQ(allocated_table, 0);
    EXPECT_EQ(way.pc, entry.branch.pc);
    EXPECT_EQ(way.counter, 0);
    EXPECT_FALSE(way.useful);
    EXPECT_EQ(tage->tageStats.s3UpdateAllocFailure, 0ULL);
}

TEST_F(MicroTAGES3UpdateTest, HighestTableProviderKeepsUsefulWhenWeakened)
{
    const auto entry = makeCondEntry(0x4000);
    const auto seed = makeStagePred(0x4000, {entry}, {});
    primePrediction(tage.get(), seed);

    auto meta = tage->threadMeta[0];
    const unsigned highest_table = tage->numPredictors - 1;
    uint64_t allocated_table = 0;
    uint64_t allocated_index = 0;
    uint64_t allocated_way = 0;
    ASSERT_TRUE(tage->handleNewEntryAllocation(
        seed.bbStart, entry, true, highest_table, meta, seed.asidHash,
        MicroTAGE::TrainingMode::S3Update,
        allocated_table, allocated_index, allocated_way));
    auto &provider = tage->tageTable[allocated_table][allocated_index][allocated_way];
    provider.counter = 1;
    provider.useful = true;
    primePrediction(tage.get(), seed);

    auto teacher = makeStagePred(seed.bbStart, {entry}, {});
    tage->updateUsingS3Pred(teacher);
    EXPECT_EQ(provider.counter, 0);
    EXPECT_TRUE(provider.useful);
    EXPECT_EQ(tage->tageStats.s3UpdateAllocFailureNoValidTable, 0ULL);

    tage->usingS3Pred = false;
    tage->setTrainingStage(PredictorTrainingStage::Resolve);
    provider.counter = 1;

    FetchTarget stream;
    stream.startPC = seed.bbStart;
    stream.predMetas[tage->getComponentIdx()] = tage->getPredictionMeta(0);
    const PredictionUpdateContext context(stream);
    const PreparedUpdate update(
        std::vector<BranchOutcome>{makeBranchOutcome(entry, false, true)});
    tage->doResolveUpdate(context, update);
    EXPECT_EQ(provider.counter, 0);
    EXPECT_TRUE(provider.useful);
    EXPECT_EQ(tage->tageStats.updateAllocSuccess, 0ULL);
    EXPECT_EQ(tage->tageStats.updateAllocFailureNoValidTable, 0ULL);
}

} // namespace test

} // namespace btb_pred

} // namespace branch_prediction

} // namespace gem5
