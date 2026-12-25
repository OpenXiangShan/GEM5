#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "mem/cache/prefetch/temporal_logic.hh"
#include "mem/cache/prefetch/temporal_tail.hh"

namespace
{

using namespace gem5::prefetch;
using namespace gem5::prefetch::temporal_tail;

constexpr uint64_t Pc = 0x1234;
constexpr uint32_t Context = 7;
constexpr uint64_t IdBase = uint64_t(1) << 48;

uint64_t
id(unsigned sequence)
{
    return IdBase | sequence;
}

Controller::Group
openGroup(Controller &controller, uint64_t pc = Pc, bool fifth = true)
{
    return controller.beginGroup(pc, Context, fifth);
}

bool
hasFifthCandidate(const std::vector<uint64_t> &lines, uint64_t trigger,
                  unsigned degree)
{
    if (degree < 5)
        return false;
    unsigned unique = 0;
    for (std::size_t position = 0; position < lines.size(); ++position) {
        if (lines[position] == trigger)
            continue;
        bool duplicate = false;
        for (std::size_t earlier = 0; earlier < position; ++earlier)
            if (lines[earlier] != trigger &&
                lines[earlier] == lines[position]) {
                duplicate = true;
                break;
            }
        if (!duplicate && ++unique == 5)
            return true;
    }
    return false;
}

void
sendCandidate(Controller &controller, Controller::Group group, uint64_t cid,
              uint64_t cycle, bool pressured = false)
{
    controller.associate(cid, group, cycle);
    controller.setPressure(cid, pressured, cycle);
    controller.onFeedback(cid, Event::Received, cycle);
    controller.onFeedback(cid, Event::Sent, cycle + 1);
}

void
qualityWindow(Controller &controller, unsigned &sequence, uint64_t &cycle,
              unsigned timely, uint64_t pc = Pc)
{
    std::vector<uint64_t> pending;
    for (unsigned i = 0; i < QualityWindow; ++i) {
        auto group = openGroup(controller, pc);
        ASSERT_GT(group.limit, 0u);
        controller.associate(id(sequence + i), group, cycle);
        controller.onFeedback(id(sequence + i), Event::Received, cycle);
        controller.onFeedback(id(sequence + i), Event::Sent, cycle + 1);
        pending.push_back(id(sequence + i));
    }
    for (unsigned i = 0; i < QualityWindow; ++i) {
        const unsigned index = (7 - i) % QualityWindow;
        controller.onFeedback(pending[index],
                              index < timely ? Event::Timely : Event::Unused,
                              cycle + 10 + i);
    }
    sequence += 8;
    cycle += 20;
}

void
forceTail(Controller &controller, unsigned target, unsigned &sequence,
          uint64_t &cycle)
{
    unsigned current = 8;
    while (current > target) {
        qualityWindow(controller, sequence, cycle, 0);
        current = current == 8 ? 4 : current == 4 ? 2 : 0;
    }
}

std::vector<temporal::ReplayDecision>
replay(const std::vector<uint64_t> &lines, uint64_t trigger,
       unsigned degree, unsigned l2Limit, unsigned &accepted)
{
    std::vector<temporal::ReplayDecision> decisions;
    accepted = temporal::planReplay(lines, trigger, degree,
        temporal::L1D_REPLAY_LIMIT, l2Limit,
        [](const temporal::ReplayDecision &) { return true; },
        [](const temporal::ReplayDecision &) { return true; },
        [&](const temporal::ReplayDecision &decision) {
            decisions.push_back(decision);
        });
    return decisions;
}

TEST(TemporalTailTest, ColdStartLimitsAndPlanReplayFrontFour)
{
    Controller controller;
    auto limits = Controller::admissionLimits(3, 12, 8);
    EXPECT_EQ(limits.l1, 3u);
    EXPECT_EQ(limits.l2, 0u);
    limits = Controller::admissionLimits(12, 4, 8);
    EXPECT_EQ(limits.l1, 4u);
    EXPECT_EQ(limits.l2, 0u);
    limits = Controller::admissionLimits(12, 8, 2);
    EXPECT_EQ(limits.l1, 4u);
    EXPECT_EQ(limits.l2, 2u);
    limits = Controller::admissionLimits(5, 8, 8);
    EXPECT_EQ(limits.l1, 4u);
    EXPECT_EQ(limits.l2, 1u);
    limits = Controller::admissionLimits(12, 12, 0);
    EXPECT_EQ(limits.l1, 4u);
    EXPECT_EQ(limits.l2, 0u);
    EXPECT_EQ(openGroup(controller).limit, 8u);

    const std::vector<uint64_t> duplicated = {
        99, 1, 2, 1, 2, 3, 99, 3};
    EXPECT_FALSE(hasFifthCandidate(duplicated, 99, 12));
    EXPECT_FALSE(hasFifthCandidate({99, 1, 2, 3, 4, 5, 6}, 99, 4));
    EXPECT_TRUE(hasFifthCandidate({99, 1, 2, 3, 4, 5, 6}, 99, 5));

    unsigned sequence = 1;
    uint64_t cycle = 1;
    forceTail(controller, 2, sequence, cycle);
    auto reduced = openGroup(controller);
    ASSERT_EQ(reduced.limit, 2u);
    const std::vector<uint64_t> lines = {
        99, 1, 2, 99, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    unsigned baselineCount = 0, reducedCount = 0;
    const auto baseline = replay(lines, 99, 12,
        temporal::L2_REPLAY_LIMIT, baselineCount);
    const auto actual = replay(lines, 99, 12, reduced.limit, reducedCount);
    EXPECT_EQ(baselineCount, 11u);
    EXPECT_EQ(reducedCount, 6u);
    unsigned front = 0;
    for (const auto &decision : actual) {
        if (decision.disposition != temporal::ReplayDisposition::Admitted)
            continue;
        const auto &reference = baseline[decision.originalPosition - 1];
        if (front < 4) {
            EXPECT_EQ(decision.originalPosition,
                      reference.originalPosition);
            EXPECT_EQ(decision.line, reference.line);
            EXPECT_EQ(decision.target, temporal::ReplayTarget::L1D);
        } else {
            EXPECT_EQ(decision.target, temporal::ReplayTarget::L2);
        }
        ++front;
    }
    EXPECT_EQ(front, 6u);
}

TEST(TemporalTailTest, ReceivedQueuedThenDuplicateStillCounts)
{
    Controller controller;
    auto group = openGroup(controller);
    ASSERT_EQ(group.limit, 8u);
    controller.associate(id(1), group, 10);
    controller.setPressure(id(1), true, 10);
    controller.onFeedback(id(1), Event::Received, 10);
    controller.onFeedback(id(1), Event::Queued, 11);
    EXPECT_EQ(controller.getStats().receiveUnresolved, 1u);
    EXPECT_EQ(controller.getStats().duplicateWindows, 0u);
    controller.onFeedback(id(1), Event::DuplicateCache, 12);
    EXPECT_EQ(controller.getStats().receiveUnresolved, 0u);
    EXPECT_EQ(controller.getStats().unresolved, 0u);

    for (unsigned i = 1; i < DuplicateWindow; ++i) {
        const uint64_t cid = id(i + 1);
        controller.associate(cid, group, 20 + i);
        controller.setPressure(cid, i < DuplicateMinPressure, 20 + i);
        controller.onFeedback(cid, Event::Received, 20 + i);
        controller.onFeedback(cid, Event::Queued, 21 + i);
        controller.onFeedback(cid, Event::DuplicateCache, 22 + i);
    }
    EXPECT_EQ(openGroup(controller).limit, 4u);
    EXPECT_EQ(controller.getStats().duplicateCache, DuplicateWindow);
    EXPECT_EQ(controller.getStats().sent, 0u);
}

TEST(TemporalTailTest, DuplicateWindowNeedsResidencyAndPressure)
{
    auto run = [](unsigned resident, unsigned pressure,
                  unsigned mshr, unsigned wb) {
        Controller controller;
        auto group = openGroup(controller);
        for (unsigned i = 0; i < DuplicateWindow; ++i) {
            const uint64_t cid = id(i + 1);
            controller.associate(cid, group, i);
            controller.setPressure(cid, i < pressure, i);
            controller.onFeedback(cid, Event::Received, i);
            controller.onFeedback(cid, Event::Queued, i + 1);
            Event terminal = Event::Dropped;
            if (i < resident)
                terminal = Event::DuplicateCache;
            else if (i < resident + mshr)
                terminal = Event::DuplicateMshr;
            else if (i < resident + mshr + wb)
                terminal = Event::DuplicateWb;
            controller.onFeedback(cid, terminal, i + 2);
        }
        return openGroup(controller).limit;
    };
    EXPECT_EQ(run(16, 0, 0, 0), 8u);
    EXPECT_EQ(run(16, 3, 0, 0), 8u);
    EXPECT_EQ(run(11, 4, 5, 0), 8u);
    EXPECT_EQ(run(12, 4, 0, 4), 4u);
    EXPECT_EQ(run(12, 3, 4, 0), 8u);

    Controller shortWindow;
    auto group = openGroup(shortWindow);
    for (unsigned i = 0; i < DuplicateWindow - 1; ++i) {
        const uint64_t cid = id(i + 1);
        shortWindow.associate(cid, group, i);
        shortWindow.setPressure(cid, true, i);
        shortWindow.onFeedback(cid, Event::Received, i);
        shortWindow.onFeedback(cid, Event::DuplicateCache, i + 1);
    }
    EXPECT_EQ(openGroup(shortWindow).limit, 8u);
}

TEST(TemporalTailTest, OverlappingCallbacksAcrossCompletedWindows)
{
    Controller controller;
    auto group = openGroup(controller);
    unsigned next = 1;
    // Window 1 is fully resident but unpressured: no downgrade.
    for (unsigned i = 0; i < DuplicateWindow; ++i) {
        const uint64_t cid = id(next++);
        controller.associate(cid, group, i);
        controller.onFeedback(cid, Event::Received, i);
        controller.onFeedback(cid, Event::Queued, i + 1);
        controller.onFeedback(cid, Event::DuplicateCache, i + 2);
    }
    EXPECT_EQ(openGroup(controller).limit, 8u);

    // A is received before window 2 and resolves only after it completes.
    const uint64_t delayed = id(next++);
    controller.associate(delayed, group, 100);
    controller.setPressure(delayed, true, 100);
    controller.onFeedback(delayed, Event::Received, 100);
    controller.onFeedback(delayed, Event::Queued, 101);

    for (unsigned i = 0; i < DuplicateWindow; ++i) {
        const uint64_t cid = id(next++);
        controller.associate(cid, group, 110 + i);
        controller.setPressure(cid, i < 4, 110 + i);
        controller.onFeedback(cid, Event::Received, 110 + i);
        controller.onFeedback(cid, Event::Queued, 111 + i);
        controller.onFeedback(cid, i < 12 ? Event::DuplicateCache :
                              Event::DuplicateMshr, 112 + i);
    }
    EXPECT_EQ(openGroup(controller).limit, 4u);
    EXPECT_EQ(controller.getStats().receiveUnresolved, 1u);

    // Delayed A must train the next window rather than being discarded.
    controller.onFeedback(delayed, Event::DuplicateCache, 140);
    for (unsigned i = 0; i < DuplicateWindow - 1; ++i) {
        const uint64_t cid = id(next++);
        controller.associate(cid, group, 150 + i);
        controller.setPressure(cid, i < 3, 150 + i);
        controller.onFeedback(cid, Event::Received, 150 + i);
        controller.onFeedback(cid, Event::Queued, 151 + i);
        controller.onFeedback(cid, i < 11 ? Event::DuplicateCache :
                              Event::DuplicateMshr, 152 + i);
    }
    EXPECT_EQ(openGroup(controller).limit, 2u);
    EXPECT_EQ(controller.getStats().receiveUnresolved, 0u);
}

TEST(TemporalTailTest, CancellationAndUnresolvedAreAccountedExactlyOnce)
{
    Controller cancelled;
    auto group = openGroup(cancelled);
    for (unsigned i = 0; i < DuplicateWindow; ++i) {
        const uint64_t cid = id(i + 1);
        cancelled.associate(cid, group, i);
        cancelled.setPressure(cid, i < 4, i);
        cancelled.onFeedback(cid, Event::Received, i);
        cancelled.onFeedback(cid, Event::Queued, i + 1);
        cancelled.onFeedback(cid, i < 12 ? Event::DuplicateCache :
                              Event::Cancelled, i + 2);
    }
    EXPECT_EQ(openGroup(cancelled).limit, 4u);
    EXPECT_EQ(cancelled.getStats().cancelled, 4u);

    Controller beforeReceipt;
    group = openGroup(beforeReceipt);
    beforeReceipt.associate(id(1), group, 0);
    beforeReceipt.onFeedback(id(1), Event::Cancelled, 1);
    for (unsigned i = 0; i < DuplicateWindow - 1; ++i) {
        const uint64_t cid = id(i + 2);
        beforeReceipt.associate(cid, group, i + 2);
        beforeReceipt.setPressure(cid, i < 4, i + 2);
        beforeReceipt.onFeedback(cid, Event::Received, i + 2);
        beforeReceipt.onFeedback(cid, Event::DuplicateCache, i + 3);
    }
    EXPECT_EQ(openGroup(beforeReceipt).limit, 8u);

    Controller unresolved;
    group = openGroup(unresolved);
    unresolved.associate(id(1), group, 0);
    unresolved.setPressure(id(1), true, 0);
    unresolved.onFeedback(id(1), Event::Received, 0);
    unresolved.onFeedback(id(1), Event::Queued, 1);
    for (unsigned i = 0; i < DuplicateWindow - 1; ++i) {
        const uint64_t cid = id(i + 2);
        unresolved.associate(cid, group, i + 2);
        unresolved.setPressure(cid, i < 3, i + 2);
        unresolved.onFeedback(cid, Event::Received, i + 2);
        unresolved.onFeedback(cid, Event::DuplicateCache, i + 3);
    }
    EXPECT_EQ(openGroup(unresolved).limit, 8u);
    unresolved.onFeedback(id(1), Event::DuplicateCache, 30);
    EXPECT_EQ(openGroup(unresolved).limit, 4u);
}

TEST(TemporalTailTest, QualityRequiresSentAndUpperUnusedIsNeutral)
{
    Controller controller;
    auto group = openGroup(controller);
    for (unsigned i = 0; i < QualityWindow; ++i) {
        controller.associate(id(i + 1), group, i);
        controller.onFeedback(id(i + 1), Event::Received, i);
        controller.onFeedback(id(i + 1), Event::Timely, i + 1);
    }
    for (unsigned i = 0; i < QualityWindow; ++i) {
        controller.associate(id(i + 20), group, 20 + i);
        controller.onFeedback(id(i + 20), Event::Received, 20 + i);
        controller.onFeedback(id(i + 20), Event::Unused, 21 + i);
    }
    EXPECT_EQ(controller.getStats().unsentTimely, 8u);
    EXPECT_EQ(controller.getStats().unsentUnused, 8u);
    EXPECT_EQ(controller.getStats().qualityWindows, 0u);
    EXPECT_EQ(openGroup(controller).limit, 8u);

    unsigned sequence = 40;
    uint64_t cycle = 100;
    for (unsigned i = 0; i < QualityWindow; ++i) {
        sendCandidate(controller, group, id(sequence), cycle);
        controller.onFeedback(id(sequence), Event::Demand, cycle + 2);
        controller.onFeedback(id(sequence),
                              i == 0 ? Event::Timely : Event::Unused,
                              cycle + 3);
        ++sequence;
        cycle += 5;
    }
    EXPECT_EQ(controller.getStats().qualityWindows, 1u);
    EXPECT_EQ(openGroup(controller).limit, 4u);

    for (unsigned i = 0; i < QualityWindow; ++i) {
        sendCandidate(controller, group, id(sequence), cycle);
        controller.onFeedback(id(sequence), Event::UpperPrefetch, cycle + 2);
        controller.onFeedback(id(sequence), Event::Unused, cycle + 3);
        ++sequence;
        cycle += 5;
    }
    EXPECT_EQ(controller.getStats().unusedAfterUpper, 8u);
    EXPECT_EQ(controller.getStats().qualityWindows, 1u);
    EXPECT_EQ(openGroup(controller).limit, 4u);
}

TEST(TemporalTailTest, QualityRecoveryUsesIndependentHysteresis)
{
    Controller controller;
    unsigned sequence = 1;
    uint64_t cycle = 10;
    qualityWindow(controller, sequence, cycle, 1);
    EXPECT_EQ(openGroup(controller).limit, 4u);
    qualityWindow(controller, sequence, cycle, 2);
    EXPECT_EQ(openGroup(controller).limit, 4u);
    qualityWindow(controller, sequence, cycle, 6);
    EXPECT_EQ(openGroup(controller).limit, 4u);
    qualityWindow(controller, sequence, cycle, 4);
    EXPECT_EQ(openGroup(controller).limit, 4u);
    qualityWindow(controller, sequence, cycle, 6);
    EXPECT_EQ(openGroup(controller).limit, 4u);
    qualityWindow(controller, sequence, cycle, 6);
    EXPECT_EQ(openGroup(controller).limit, 8u);
    EXPECT_EQ(controller.getStats().upgrades, 1u);
}

TEST(TemporalTailTest, ZeroTailProbeUsesOnlyRealFifthOpportunity)
{
    Controller controller;
    unsigned sequence = 1;
    uint64_t cycle = 1;
    forceTail(controller, 0, sequence, cycle);
    const auto probesAtZero = controller.getStats().probes;
    for (unsigned i = 0; i < 100; ++i)
        EXPECT_EQ(openGroup(controller, Pc, false).limit, 0u);
    EXPECT_EQ(controller.getStats().probes, probesAtZero);

    for (unsigned i = 1; i < ProbeInterval; ++i)
        EXPECT_FALSE(openGroup(controller).probe);
    auto probe = openGroup(controller);
    EXPECT_TRUE(probe.probe);
    EXPECT_EQ(probe.limit, 1u);
    EXPECT_EQ(controller.getStats().probes, probesAtZero + 1);

    controller.associate(id(sequence++), probe, cycle++);
    controller.onFeedback(id(sequence - 1), Event::Received, cycle++);
    for (unsigned i = 1; i < ProbeInterval; ++i)
        EXPECT_FALSE(openGroup(controller).probe);
    EXPECT_TRUE(openGroup(controller).probe);
    EXPECT_EQ(controller.getStats().probes, probesAtZero + 2);

    for (unsigned i = 0; i < 16; ++i) {
        Controller::Group group;
        do {
            group = openGroup(controller);
        } while (!group.probe);
        sendCandidate(controller, group, id(sequence), cycle);
        controller.onFeedback(id(sequence),
                              (i % 8) < 6 ? Event::Timely : Event::Unused,
                              cycle + 2);
        ++sequence;
        cycle += 3;
    }
    EXPECT_EQ(openGroup(controller).limit, 2u);
    EXPECT_EQ(controller.getStats().upgrades, 1u);
}

TEST(TemporalTailTest, FullQualityOwnersStillLearnReceiveAndDuplicate)
{
    Controller controller;
    auto group = openGroup(controller);
    for (unsigned i = 1; i <= OwnerSets * OwnerWays; ++i) {
        sendCandidate(controller, group, id(i), i);
    }
    EXPECT_EQ(controller.getStats().unresolved, 256u);
    EXPECT_EQ(controller.getStats().receiveUnresolved, 0u);
    EXPECT_EQ(controller.getStats().qualitySkipped, 0u);

    for (unsigned i = 0; i < DuplicateWindow; ++i) {
        const uint64_t cid = id(257 + i);
        controller.associate(cid, group, 1000 + i);
        controller.setPressure(cid, i < 4, 1000 + i);
        controller.onFeedback(cid, Event::Received, 1000 + i);
        controller.onFeedback(cid, Event::Queued, 1001 + i);
        controller.onFeedback(cid, Event::DuplicateCache, 1002 + i);
    }
    EXPECT_EQ(controller.getStats().qualitySkipped, DuplicateWindow);
    EXPECT_EQ(openGroup(controller).limit, 4u);

    for (unsigned i = 1; i <= QualityWindow; ++i)
        controller.onFeedback(id(i), Event::Unused, 2000 + i);
    EXPECT_EQ(openGroup(controller).limit, 2u);
}

TEST(TemporalTailTest, SnapshotExpirationAndStaleEpochStayNeutral)
{
    EXPECT_GE(DefaultOwnerMaxAgeCycles, uint64_t(1) << 22);
    Controller snapshotController;
    auto snapshot = openGroup(snapshotController);
    unsigned sequence = 1;
    uint64_t cycle = 1;
    qualityWindow(snapshotController, sequence, cycle, 0);
    EXPECT_EQ(snapshot.limit, 8u);
    EXPECT_EQ(openGroup(snapshotController).limit, 4u);

    Controller expired;
    auto group = openGroup(expired);
    sendCandidate(expired, group, id(1), 0);
    expired.onFeedback(id(1), Event::Timely, DefaultOwnerMaxAgeCycles);
    EXPECT_EQ(expired.getStats().expired, 0u);
    sendCandidate(expired, group, id(2), 0);
    expired.onFeedback(id(2), Event::Unused,
                       DefaultOwnerMaxAgeCycles + 1);
    EXPECT_EQ(expired.getStats().expired, 1u);
    EXPECT_EQ(expired.getStats().qualityWindows, 0u);
    EXPECT_EQ(openGroup(expired).limit, 8u);

    Controller stale;
    auto first = stale.beginGroup(4, Context, true);
    sendCandidate(stale, first, id(1), 10);
    stale.beginGroup(68, Context, true);
    stale.beginGroup(132, Context, true);
    stale.onFeedback(id(1), Event::Unused, 20);
    EXPECT_EQ(stale.getStats().staleEpoch, 1u);
    EXPECT_EQ(stale.getStats().qualityWindows, 0u);
    EXPECT_EQ(stale.getStats().downgrades, 0u);
}

} // namespace
