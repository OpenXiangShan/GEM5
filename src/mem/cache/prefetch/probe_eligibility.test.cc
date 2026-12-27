#include <gtest/gtest.h>

#include <type_traits>

#include "mem/cache/prefetch/probe_eligibility.hh"
#include "mem/cache/prefetch/temporal_logic.hh"

using namespace gem5::prefetch::probe_eligibility;
namespace temporal = gem5::prefetch::temporal;

namespace
{
Identity
identity(uint16_t ownerSlot, uint8_t set = 0, uint8_t way = 0,
         uint16_t generation = 1)
{
    return {ownerSlot, set, way, generation};
}

temporal::ConfidenceRef
confidenceRefFor(temporal::Engine &engine, uint64_t actualPC, int context,
                 temporal::Confidence *snapshot = nullptr)
{
    const auto pc = temporal::hashPC(actualPC);
    const auto set = temporal::Engine::confidenceSet(pc);
    temporal::ConfidenceRef ref;
    engine.visitTables([&](unsigned, auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, temporal::Confidence>) {
            for (unsigned way = 0; way < table.data[set].size(); ++way) {
                auto &entry = table.data[set][way];
                if (entry.valid &&
                    entry.pcTag ==
                        temporal::indexTag<temporal::Engine::CONF_SETS>(pc) &&
                    entry.context == context) {
                    ref = {entry.generation, uint8_t(way), true};
                    if (snapshot)
                        *snapshot = entry;
                    return;
                }
            }
        }
    });
    return ref;
}

void
setConfidenceIssue(temporal::Engine &engine, uint64_t actualPC, int context,
                   uint8_t issue)
{
    const auto pc = temporal::hashPC(actualPC);
    const auto set = temporal::Engine::confidenceSet(pc);
    bool found = false;
    engine.visitTables([&](unsigned, auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, temporal::Confidence>) {
            for (auto &entry : table.data[set]) {
                if (entry.valid &&
                    entry.pcTag ==
                        temporal::indexTag<temporal::Engine::CONF_SETS>(pc) &&
                    entry.context == context) {
                    entry.issue = issue;
                    entry.meta = issue;
                    found = true;
                    return;
                }
            }
        }
    });
    ASSERT_TRUE(found);
}

bool
setMatchesOwnerPC(const Resolved &resolved, uint64_t actualPC)
{
    return resolved.result == ResolveResult::Hit &&
        resolved.entry.confidenceSet ==
            temporal::Engine::confidenceSet(
                temporal::hashPC(actualPC));
}

temporal::ConfidenceRef
tableRef(const Resolved &resolved)
{
    return {resolved.entry.confidenceGeneration,
            resolved.entry.confidenceWay, true};
}

void
expectEntry(const Resolved &resolved, uint16_t ownerSlot, uint8_t set,
            uint8_t way, uint16_t generation)
{
    ASSERT_EQ(resolved.result, ResolveResult::Hit);
    EXPECT_TRUE(resolved.entry.valid);
    EXPECT_EQ(resolved.entry.ownerSlot, ownerSlot);
    EXPECT_EQ(resolved.entry.confidenceSet, set);
    EXPECT_EQ(resolved.entry.confidenceWay, way);
    EXPECT_EQ(resolved.entry.confidenceGeneration, generation);
}
} // namespace

TEST(ProbeEligibility, EightSlotsFillWithoutOverwritingExistingEntries)
{
    Table<> table;
    for (unsigned owner = 0; owner < DefaultSlots; ++owner)
        EXPECT_EQ(table.allocate(identity(owner, owner % ConfidenceSets,
                                          owner % ConfidenceWays, owner + 1)),
                  AllocateResult::Allocated);
    EXPECT_TRUE(table.full());
    EXPECT_EQ(table.occupancy(), DefaultSlots);
    EXPECT_EQ(table.peakOccupancy(), DefaultSlots);

    const auto overflow = identity(DefaultSlots, 7, 3, 99);
    EXPECT_EQ(table.allocate(overflow), AllocateResult::Full);
    EXPECT_FALSE(table.contains(overflow));
    EXPECT_EQ(table.occupancy(), DefaultSlots);
    for (unsigned owner = 0; owner < DefaultSlots; ++owner)
        EXPECT_TRUE(table.contains(identity(owner, owner % ConfidenceSets,
                                            owner % ConfidenceWays, owner + 1)));

    EXPECT_EQ(table.allocate(identity(3, 3, 3, 4)),
              AllocateResult::AlreadyPresent);
    EXPECT_EQ(table.occupancy(), DefaultSlots);
}

TEST(ProbeEligibility, OutOfOrderTerminalsReleaseOnlyTheirOwnSlot)
{
    Table<> table;
    for (unsigned owner = 0; owner < DefaultSlots; ++owner)
        ASSERT_EQ(table.allocate(identity(owner, owner, owner % ConfidenceWays,
                                          owner + 10)),
                  AllocateResult::Allocated);

    expectEntry(table.consumeByOwner(5), 5, 5, 1, 15);
    expectEntry(table.consumeByOwner(1), 1, 1, 1, 11);
    expectEntry(table.consumeByOwner(7), 7, 7, 3, 17);
    EXPECT_EQ(table.occupancy(), 5U);
    EXPECT_EQ(table.peakOccupancy(), DefaultSlots);
    EXPECT_FALSE(table.contains(identity(5, 5, 1, 15)));
    EXPECT_TRUE(table.contains(identity(0, 0, 0, 10)));
    EXPECT_TRUE(table.contains(identity(6, 6, 2, 16)));

    EXPECT_EQ(table.consumeByOwner(5).result, ResolveResult::Miss);
    EXPECT_EQ(table.occupancy(), 5U);
}

TEST(ProbeEligibility, SameCycleClearThenReallocateUsesFreedSlot)
{
    Table<> table;
    for (unsigned owner = 0; owner < DefaultSlots; ++owner)
        ASSERT_EQ(table.allocate(identity(owner, owner, owner % ConfidenceWays,
                                          owner + 20)),
                  AllocateResult::Allocated);

    const auto replacement = identity(DefaultSlots, 31, 2, 44);
    EXPECT_EQ(table.allocate(replacement), AllocateResult::Full);
    expectEntry(table.consumeByOwner(4), 4, 4, 0, 24);
    EXPECT_EQ(table.allocate(replacement), AllocateResult::Allocated);
    EXPECT_EQ(table.occupancy(), DefaultSlots);
    EXPECT_TRUE(table.contains(replacement));
    expectEntry(table.consumeByOwner(DefaultSlots),
                DefaultSlots, 31, 2, 44);
    EXPECT_EQ(table.consumeByOwner(DefaultSlots).result,
              ResolveResult::Miss);
}

TEST(ProbeEligibility, RollingOwnerSlotReuseClearsOldIdentityAtWrap)
{
    uint16_t rolling = 0;
    for (unsigned i = 0; i < MaxOwnerSlots; ++i) {
        ASSERT_EQ(rolling, i);
        rolling = advanceOwnerSlot(rolling);
    }
    EXPECT_EQ(rolling, 0U);

    Table<> table;
    const auto oldIdentity = identity(42, 12, 1, 5);
    const auto newIdentity = identity(42, 12, 1, 6);
    ASSERT_EQ(table.allocate(oldIdentity), AllocateResult::Allocated);

    EXPECT_EQ(table.allocate(newIdentity), AllocateResult::OwnerOccupied);
    EXPECT_TRUE(table.contains(oldIdentity));
    EXPECT_FALSE(table.contains(newIdentity));

    EXPECT_TRUE(table.invalidateOwner(42));
    EXPECT_FALSE(table.invalidateOwner(42));
    EXPECT_EQ(table.allocate(newIdentity), AllocateResult::Allocated);
    expectEntry(table.consumeByOwner(42), 42, 12, 1, 6);
    EXPECT_EQ(table.occupancy(), 0U);

    const uint16_t wrapLast = MaxOwnerSlots - 1;
    const uint16_t wrapFirst = advanceOwnerSlot(wrapLast);
    ASSERT_EQ(wrapFirst, 0U);
    const auto wrapLastIdentity = identity(wrapLast, 2, 2, 7);
    const auto wrapFirstOld = identity(wrapFirst, 3, 1, 8);
    const auto wrapFirstNew = identity(wrapFirst, 4, 3, 9);
    ASSERT_EQ(table.allocate(wrapLastIdentity), AllocateResult::Allocated);
    ASSERT_EQ(table.allocate(wrapFirstOld), AllocateResult::Allocated);
    EXPECT_TRUE(table.invalidateOwner(wrapFirst));
    ASSERT_EQ(table.allocate(wrapFirstNew), AllocateResult::Allocated);
    expectEntry(table.consumeByOwner(wrapFirst), wrapFirst, 4, 3, 9);
    EXPECT_TRUE(table.contains(wrapLastIdentity));
    EXPECT_EQ(table.consumeByOwner(InvalidOwnerSlot).result,
              ResolveResult::Miss);
}

TEST(ProbeEligibility, ConsumeReturnsStoredIdentityForOwnerPCValidation)
{
    constexpr uint64_t pc = 0x1002;
    temporal::Engine engine;
    engine.mark(pc, 0, 1);
    setConfidenceIssue(engine, pc, 0, 30);
    const auto ref = confidenceRefFor(engine, pc, 0);
    ASSERT_TRUE(ref.valid);

    const uint8_t set =
        uint8_t(temporal::Engine::confidenceSet(temporal::hashPC(pc)));
    const auto mismatchedSet = uint8_t((set + 1) % ConfidenceSets);
    Table<> table;
    ASSERT_EQ(table.allocate(identity(9, mismatchedSet, ref.way,
                                      ref.generation)),
              AllocateResult::Allocated);

    const auto resolved = table.consumeByOwner(9);
    expectEntry(resolved, 9, mismatchedSet, ref.way, ref.generation);
    EXPECT_FALSE(setMatchesOwnerPC(resolved, pc));
    EXPECT_EQ(table.consumeByOwner(9).result, ResolveResult::Miss);

    ASSERT_EQ(table.allocate(identity(9, set, ref.way, ref.generation)),
              AllocateResult::Allocated);
    const auto matched = table.consumeByOwner(9);
    EXPECT_TRUE(setMatchesOwnerPC(matched, pc));
    EXPECT_EQ(tableRef(matched).way, ref.way);
    EXPECT_EQ(tableRef(matched).generation, ref.generation);
}

TEST(ProbeEligibility, StaleWayOrGenerationRetainsBaseCreditOnly)
{
    constexpr uint64_t pc = 0x1002;
    temporal::Engine engine;
    engine.mark(pc, 0, 1);
    setConfidenceIssue(engine, pc, 0, 30);
    const auto ref = confidenceRefFor(engine, pc, 0);
    ASSERT_TRUE(ref.valid);
    const uint8_t set =
        uint8_t(temporal::Engine::confidenceSet(temporal::hashPC(pc)));

    Table<> table;
    ASSERT_EQ(table.allocate(identity(9, set, ref.way ^ 1, ref.generation)),
              AllocateResult::Allocated);
    auto charge = engine.chargeAccepted(pc, 0, 1);
    ASSERT_TRUE(charge);
    EXPECT_EQ(charge->after.issue, 29U);
    auto resolved = table.consumeByOwner(9);
    auto update = engine.useful(pc, 0, false, true, tableRef(resolved));
    EXPECT_FALSE(update.identityMatch);
    EXPECT_FALSE(update.bonusApplied);
    EXPECT_EQ(update.after.issue, 30U);

    setConfidenceIssue(engine, pc, 0, 30);
    ASSERT_EQ(table.allocate(identity(9, set, ref.way,
                                      uint16_t(ref.generation + 1))),
              AllocateResult::Allocated);
    charge = engine.chargeAccepted(pc, 0, 1);
    ASSERT_TRUE(charge);
    EXPECT_EQ(charge->after.issue, 29U);
    resolved = table.consumeByOwner(9);
    update = engine.useful(pc, 0, false, true, tableRef(resolved));
    EXPECT_FALSE(update.identityMatch);
    EXPECT_FALSE(update.bonusApplied);
    EXPECT_EQ(update.after.issue, 30U);
}

TEST(ProbeEligibility, ConfidenceWrapClearsOnlyAffectedSetAndWay)
{
    Table<> table;
    constexpr uint8_t wrappedSet = 5;
    constexpr uint8_t wrappedWay = 2;
    for (unsigned owner = 0; owner < DefaultSlots; ++owner) {
        const uint8_t set = owner < 3 ? wrappedSet : uint8_t(owner + 10);
        const uint8_t way = owner < 3 ? wrappedWay : uint8_t(owner % 2);
        ASSERT_EQ(table.allocate(identity(owner, set, way, 0xffff)),
                  AllocateResult::Allocated);
    }

    EXPECT_EQ(table.invalidateConfidence(wrappedSet, wrappedWay), 3U);
    EXPECT_EQ(table.occupancy(), 5U);
    EXPECT_EQ(table.peakOccupancy(), DefaultSlots);
    for (unsigned owner = 0; owner < 3; ++owner)
        EXPECT_FALSE(table.contains(identity(owner, wrappedSet, wrappedWay,
                                             0xffff)));
    for (unsigned owner = 3; owner < DefaultSlots; ++owner)
        EXPECT_TRUE(table.contains(identity(owner, uint8_t(owner + 10),
                                            uint8_t(owner % 2), 0xffff)));

    for (unsigned owner = 0; owner < 3; ++owner) {
        const auto wrapped = identity(owner, wrappedSet, wrappedWay, 0);
        EXPECT_EQ(table.allocate(wrapped), AllocateResult::Allocated);
        expectEntry(table.consumeByOwner(owner), owner, wrappedSet,
                    wrappedWay, 0);
    }
    EXPECT_EQ(table.occupancy(), 5U);
    EXPECT_EQ(table.invalidateConfidence(ConfidenceSets, wrappedWay), 0U);
    EXPECT_EQ(table.invalidateConfidence(wrappedSet, ConfidenceWays), 0U);
}

TEST(ProbeEligibility, InvalidIdentityDoesNotAllocate)
{
    Table<> table;
    EXPECT_EQ(table.allocate(identity(MaxOwnerSlots, 0, 0, 1)),
              AllocateResult::Invalid);
    EXPECT_EQ(table.allocate(identity(0, ConfidenceSets, 0, 1)),
              AllocateResult::Invalid);
    EXPECT_EQ(table.allocate(identity(0, 0, ConfidenceWays, 1)),
              AllocateResult::Invalid);
    EXPECT_EQ(table.occupancy(), 0U);
    EXPECT_EQ(table.peakOccupancy(), 0U);
}

TEST(ProbeEligibility, ConsumedEligibilityIsNotRecreatedByLateEvents)
{
    Table<> table;
    const auto probe = identity(27, 8, 1, 12);
    ASSERT_EQ(table.allocate(probe), AllocateResult::Allocated);

    // A first terminal consumes the entry even when the outcome is late or
    // otherwise ineligible. A later send notification only observes owner
    // state; it has no allocation path and cannot recreate the entry.
    expectEntry(table.consumeByOwner(27), 27, 8, 1, 12);
    EXPECT_FALSE(table.contains(probe));
    EXPECT_EQ(table.consumeByOwner(27).result, ResolveResult::Miss);
    EXPECT_EQ(table.occupancy(), 0U);
}

TEST(ProbeEligibility, FullTableStillRetainsBaseUsefulCredit)
{
    constexpr uint64_t pc = 0x1002;
    temporal::Engine engine;
    engine.mark(pc, 0, 1);
    setConfidenceIssue(engine, pc, 0, 30);
    const auto ref = confidenceRefFor(engine, pc, 0);
    ASSERT_TRUE(ref.valid);

    Table<> table;
    for (unsigned owner = 0; owner < DefaultSlots; ++owner)
        ASSERT_EQ(table.allocate(identity(owner, owner, owner % ConfidenceWays,
                                          owner + 1)),
                  AllocateResult::Allocated);
    const auto overflow = identity(DefaultSlots,
        uint8_t(temporal::Engine::confidenceSet(temporal::hashPC(pc))),
        ref.way, ref.generation);
    EXPECT_EQ(table.allocate(overflow), AllocateResult::Full);

    auto charge = engine.chargeAccepted(pc, 0, 1);
    ASSERT_TRUE(charge);
    EXPECT_EQ(charge->after.issue, 29U);
    const auto resolved = table.consumeByOwner(overflow.ownerSlot);
    ASSERT_EQ(resolved.result, ResolveResult::Miss);

    const bool tableHit = resolved.result == ResolveResult::Hit &&
        setMatchesOwnerPC(resolved, pc);
    const temporal::ConfidenceRef expected;
    const bool probeBonus = temporal::probeBonusEligible(
        tableHit, true, true, true, true);
    const auto update = engine.useful(pc, 0, false, probeBonus, expected);
    EXPECT_FALSE(update.identityMatch);
    EXPECT_FALSE(update.bonusApplied);
    EXPECT_EQ(update.after.issue, 30U);
    EXPECT_EQ(update.before.meta, 29U);
    EXPECT_EQ(update.after.meta, 30U);
}

TEST(ProbeEligibility, PeakOccupancyTracksHighWaterMarkAndReset)
{
    Table<> table;
    for (unsigned owner = 0; owner < 5; ++owner)
        ASSERT_EQ(table.allocate(identity(owner, owner, owner % ConfidenceWays,
                                          owner + 1)),
                  AllocateResult::Allocated);
    EXPECT_EQ(table.occupancy(), 5U);
    EXPECT_EQ(table.peakOccupancy(), 5U);

    EXPECT_EQ(table.consumeByOwner(2).result, ResolveResult::Hit);
    EXPECT_EQ(table.occupancy(), 4U);
    EXPECT_EQ(table.peakOccupancy(), 5U);

    table.resetPeak();
    EXPECT_EQ(table.peakOccupancy(), 4U);

    ASSERT_EQ(table.allocate(identity(5, 5, 1, 6)),
              AllocateResult::Allocated);
    EXPECT_EQ(table.peakOccupancy(), 5U);
    for (unsigned owner = 6; owner <= DefaultSlots; ++owner)
        ASSERT_EQ(table.allocate(identity(owner, owner, owner % ConfidenceWays,
                                          owner + 1)),
                  AllocateResult::Allocated);
    EXPECT_EQ(table.occupancy(), DefaultSlots);
    EXPECT_EQ(table.peakOccupancy(), DefaultSlots);

    EXPECT_EQ(table.consumeByOwner(DefaultSlots - 1).result,
              ResolveResult::Hit);
    EXPECT_EQ(table.occupancy(), DefaultSlots - 1);
    EXPECT_EQ(table.peakOccupancy(), DefaultSlots);
}

TEST(ProbeEligibility, TableGateControlsRecoverySequence)
{
    constexpr uint64_t pc = 0x1002;
    temporal::Engine engine;
    engine.mark(pc, 0, 1);
    setConfidenceIssue(engine, pc, 0, 30);
    const auto ref = confidenceRefFor(engine, pc, 0);
    ASSERT_TRUE(ref.valid);

    const uint8_t set =
        uint8_t(temporal::Engine::confidenceSet(temporal::hashPC(pc)));
    const Identity probe{17, set, ref.way, ref.generation};
    Table<> table;
    ASSERT_EQ(table.allocate(probe), AllocateResult::Allocated);

    auto charge = engine.chargeAccepted(pc, 0, 1);
    ASSERT_TRUE(charge);
    EXPECT_EQ(charge->after.issue, 29U);
    // In bounded mode, the table hit itself authorizes the probe bonus; the
    // per-owner IssueProbe flag is not part of the functional path.
    auto resolved = table.consumeByOwner(probe.ownerSlot);
    ASSERT_EQ(resolved.result, ResolveResult::Hit);
    const bool tableHit = setMatchesOwnerPC(resolved, pc);
    const bool probeBonus = temporal::probeBonusEligible(
        tableHit, true, true, true, true);
    auto first = engine.useful(pc, 0, false, probeBonus,
                               tableRef(resolved));
    EXPECT_TRUE(first.bonusApplied);
    EXPECT_EQ(first.after.issue, 31U);

    ASSERT_EQ(table.allocate(probe), AllocateResult::Allocated);
    charge = engine.chargeAccepted(pc, 0, 1);
    ASSERT_TRUE(charge);
    EXPECT_EQ(charge->after.issue, 30U);
    resolved = table.consumeByOwner(probe.ownerSlot);
    ASSERT_EQ(resolved.result, ResolveResult::Hit);
    auto second = engine.useful(pc, 0, false, true,
                                tableRef(resolved));
    EXPECT_TRUE(second.bonusApplied);
    EXPECT_TRUE(second.recovered);
    EXPECT_EQ(second.after.issue, 32U);

    setConfidenceIssue(engine, pc, 0, 30);
    charge = engine.chargeAccepted(pc, 0, 1);
    ASSERT_TRUE(charge);
    EXPECT_EQ(charge->after.issue, 29U);
    resolved = table.consumeByOwner(probe.ownerSlot);
    ASSERT_EQ(resolved.result, ResolveResult::Miss);
    const temporal::ConfidenceRef missedExpected;
    auto missed = engine.useful(pc, 0, false, false, missedExpected);
    EXPECT_FALSE(missed.identityMatch);
    EXPECT_FALSE(missed.bonusApplied);
    EXPECT_EQ(missed.after.issue, 30U);
}
