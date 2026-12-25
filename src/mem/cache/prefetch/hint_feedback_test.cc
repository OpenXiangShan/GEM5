#include <gtest/gtest.h>

#include <utility>
#include <vector>

#include "mem/cache/prefetch/hint_feedback.hh"

namespace gem5
{
namespace prefetch
{
namespace
{

HintFieldGateTable::Key
gateKey(uint8_t field = 0, uint64_t generation = 11,
        uint64_t alias_generation = 17, uint32_t context = 3,
        uint8_t row = 9, uint64_t producer_pc = 0x1000)
{
    HintFieldGateTable::Key key;
    key.producerPC = producer_pc;
    key.generation = generation;
    key.aliasGeneration = alias_generation;
    key.context = context;
    key.row = row;
    key.field = field;
    return key;
}

} // namespace

TEST(HintFeedback, CandidateIdentityKeepsRequestorAndSequence)
{
    constexpr uint64_t requestor = 0x1234;
    constexpr uint64_t sequence = 0x0000abcd1234ffffULL;
    const uint64_t id = hint_feedback::makeCandidateId(requestor, sequence);

    EXPECT_EQ(requestor, hint_feedback::candidateRequestor(id));
    EXPECT_EQ(sequence, hint_feedback::candidateSequence(id));
    EXPECT_TRUE(hint_feedback::matchesRequestor(id, requestor));
    EXPECT_FALSE(hint_feedback::matchesRequestor(id, requestor + 1));
    EXPECT_FALSE(hint_feedback::matchesRequestor(0, 0));
}

TEST(BoundedHintFeedback, PendingOwnerIsNeverOverwritten)
{
    BoundedHintFeedback<4> owners(100);
    const uint64_t first = hint_feedback::makeCandidateId(7, 1);
    const uint64_t collision = hint_feedback::makeCandidateId(7, 5);
    HintFeedbackIdentity identity{};

    EXPECT_EQ(BoundedHintFeedback<4>::AllocateResult::Allocated,
              owners.allocate(first, 3, identity, 100));
    EXPECT_EQ(BoundedHintFeedback<4>::AllocateResult::Full,
              owners.allocate(collision, 3, identity, 101));
    EXPECT_EQ(BoundedHintFeedback<4>::ApplyResult::Stale,
              owners.apply(collision, HintFeedbackEvent::Received, 102));
    ASSERT_NE(nullptr, owners.peek(first, 102));

    EXPECT_EQ(BoundedHintFeedback<4>::ApplyResult::Observed,
              owners.apply(first, HintFeedbackEvent::Demand, 103));
    EXPECT_EQ(BoundedHintFeedback<4>::ApplyResult::AlreadySeen,
              owners.apply(first, HintFeedbackEvent::Demand, 104));
    EXPECT_EQ(BoundedHintFeedback<4>::ApplyResult::AlreadySeen,
              owners.apply(first, HintFeedbackEvent::Unused, 105));
    ASSERT_NE(nullptr, owners.peek(first, 105));
    EXPECT_EQ(BoundedHintFeedback<4>::ApplyResult::Finalized,
              owners.apply(first, HintFeedbackEvent::Timely, 106));

    EXPECT_EQ(BoundedHintFeedback<4>::AllocateResult::Allocated,
              owners.allocate(collision, 3, identity, 107));
    EXPECT_EQ(BoundedHintFeedback<4>::ApplyResult::Stale,
              owners.apply(first, HintFeedbackEvent::Unused, 108));
    EXPECT_EQ(BoundedHintFeedback<4>::ApplyResult::Observed,
              owners.apply(collision, HintFeedbackEvent::Received, 109));
}

TEST(BoundedHintFeedback, LifetimeExpiresWithoutTouchingNewOwners)
{
    BoundedHintFeedback<4> owners(10);
    const uint64_t id = hint_feedback::makeCandidateId(2, 9);
    HintFeedbackIdentity identity{};

    EXPECT_EQ(BoundedHintFeedback<4>::AllocateResult::Allocated,
              owners.allocate(id, 4, identity, 100));
    EXPECT_EQ(BoundedHintFeedback<4>::ApplyResult::Observed,
              owners.apply(id, HintFeedbackEvent::Received, 109));
    EXPECT_EQ(BoundedHintFeedback<4>::ApplyResult::Expired,
              owners.apply(id, HintFeedbackEvent::Sent, 110));
    EXPECT_EQ(nullptr, owners.peek(id, 110));
    EXPECT_EQ(BoundedHintFeedback<4>::ApplyResult::Missing,
              owners.apply(id, HintFeedbackEvent::Sent, 111));
}

TEST(HintFieldGate, LowValueWindowClosesAndProbesRecover)
{
    HintFieldGateTable gates;
    const auto key = gateKey();
    const auto initial = gates.admit(key, 99);
    EXPECT_TRUE(initial.allow);
    EXPECT_FALSE(initial.closed);

    for (unsigned i = 0; i < 15; ++i) {
        const auto result = gates.record(
            key, HintFieldGateTable::Outcome::Unused, 100 + i);
        EXPECT_TRUE(result.matched);
        EXPECT_FALSE(result.closed);
        EXPECT_FALSE(result.closedNow);
    }
    EXPECT_TRUE(gates.admit(key, 200).allow);

    const auto closing = gates.record(
        key, HintFieldGateTable::Outcome::Timely, 201);
    EXPECT_TRUE(closing.matched);
    EXPECT_TRUE(closing.closedNow);
    EXPECT_TRUE(closing.closed);
    EXPECT_EQ(16U, closing.known);
    EXPECT_EQ(1U, closing.useful);

    for (unsigned attempt = 1; attempt < HintFieldGateTable::ProbeInterval;
         ++attempt) {
        EXPECT_FALSE(gates.admit(key, 300 + attempt).allow);
    }
    const auto probe = gates.admit(key, 400);
    EXPECT_TRUE(probe.allow);
    EXPECT_TRUE(probe.probe);

    const auto recovered = gates.record(
        key, HintFieldGateTable::Outcome::Timely, 401);
    EXPECT_TRUE(recovered.matched);
    EXPECT_TRUE(recovered.recovered);
    EXPECT_FALSE(recovered.closed);
    EXPECT_EQ(0U, recovered.known);
    EXPECT_EQ(0U, recovered.useful);
    EXPECT_TRUE(gates.admit(key, 402).allow);
}

TEST(HintFieldGate, HealthyWindowResetsEvenWhenLastIsTimely)
{
    HintFieldGateTable gates;
    const auto key = gateKey();
    EXPECT_TRUE(gates.admit(key, 99).allow);

    HintFieldGateTable::OutcomeResult last;
    for (unsigned i = 0; i < HintFieldGateTable::MinKnown; ++i) {
        last = gates.record(key, HintFieldGateTable::Outcome::Timely, 100 + i);
        EXPECT_TRUE(last.matched);
    }
    EXPECT_FALSE(last.closed);
    EXPECT_FALSE(last.closedNow);
    EXPECT_EQ(0U, last.known);
    EXPECT_EQ(0U, last.useful);

    for (unsigned i = 0; i < HintFieldGateTable::MinKnown - 1; ++i) {
        const auto result = gates.record(
            key, HintFieldGateTable::Outcome::Unused, 200 + i);
        EXPECT_TRUE(result.matched);
        EXPECT_FALSE(result.closed);
    }
    const auto closing = gates.record(
        key, HintFieldGateTable::Outcome::Unused, 300);
    EXPECT_TRUE(closing.matched);
    EXPECT_TRUE(closing.closed);
}

TEST(HintFieldGate, MixedValuesAndConsecutivePointersStayIndependent)
{
    HintFieldGateTable gates;
    const auto numeric = gateKey(0);
    const auto pointer_a = gateKey(1);
    const auto pointer_b = gateKey(2);

    EXPECT_TRUE(gates.admit(numeric, 10).allow);
    EXPECT_TRUE(gates.admit(pointer_a, 10).allow);
    EXPECT_TRUE(gates.admit(pointer_b, 10).allow);

    for (unsigned i = 0; i < HintFieldGateTable::MinKnown; ++i) {
        const auto result = gates.record(
            numeric, HintFieldGateTable::Outcome::Unused, 20 + i);
        EXPECT_TRUE(result.matched);
    }
    for (unsigned i = 0; i < HintFieldGateTable::MinKnown; ++i) {
        EXPECT_TRUE(gates.record(
            pointer_a, HintFieldGateTable::Outcome::Timely, 40 + i).matched);
        EXPECT_TRUE(gates.record(
            pointer_b, HintFieldGateTable::Outcome::Timely, 40 + i).matched);
    }

    const auto skipped = gates.admit(numeric, 400);
    EXPECT_TRUE(skipped.closed);
    EXPECT_FALSE(skipped.allow);
    EXPECT_TRUE(gates.admit(pointer_a, 400).allow);
    EXPECT_TRUE(gates.admit(pointer_b, 400).allow);
}

TEST(HintFieldGate, FieldsStayIndependentAndOutOfRangeBypassesTable)
{
    HintFieldGateTable gates;
    const auto field0 = gateKey(0);
    const auto field1 = gateKey(1);
    const auto field4 = gateKey(4);

    EXPECT_TRUE(gates.admit(field0, 10).allow);
    EXPECT_TRUE(gates.admit(field1, 10).allow);
    for (unsigned i = 0; i < HintFieldGateTable::MinKnown; ++i)
        gates.record(field0, HintFieldGateTable::Outcome::Unused, 20 + i);

    EXPECT_TRUE(gates.admit(field0, 100).closed);
    EXPECT_FALSE(gates.admit(field1, 100).closed);
    EXPECT_EQ(1U, gates.closedCount());

    const auto bypass = gates.admit(field4, 101);
    EXPECT_TRUE(bypass.allow);
    EXPECT_TRUE(bypass.bypass);
    const auto bypassed = gates.record(
        field4, HintFieldGateTable::Outcome::Timely, 102);
    EXPECT_FALSE(bypassed.matched);
    EXPECT_TRUE(bypassed.bypass);
    EXPECT_EQ(1U, gates.closedCount());
    EXPECT_TRUE(gates.admit(field0, 103).closed);
}

TEST(HintFieldGate, StaleRecordDoesNotRecreateOrReplaceRule)
{
    HintFieldGateTable gates;
    const auto old_key = gateKey(0, 11, 17, 3, 9, 0x1000);
    const auto new_key = gateKey(0, 12, 18, 3, 9, 0x1000);

    EXPECT_TRUE(gates.admit(old_key, 10).allow);
    for (unsigned i = 0; i < 5; ++i)
        gates.record(old_key, HintFieldGateTable::Outcome::Unused, 20 + i);

    const auto stale = gates.record(
        new_key, HintFieldGateTable::Outcome::Timely, 30);
    EXPECT_FALSE(stale.matched);
    EXPECT_FALSE(stale.bypass);

    const auto old_result = gates.record(
        old_key, HintFieldGateTable::Outcome::Unused, 31);
    EXPECT_TRUE(old_result.matched);
    EXPECT_EQ(6U, old_result.known);

    EXPECT_EQ(1U, gates.invalidateIf([&](const auto &key) {
        return key.generation == old_key.generation;
    }));
    const auto after_invalidate = gates.record(
        old_key, HintFieldGateTable::Outcome::Unused, 32);
    EXPECT_FALSE(after_invalidate.matched);

    const auto fresh = gates.admit(new_key, 33);
    EXPECT_TRUE(fresh.allow);
    EXPECT_EQ(0U, fresh.known);
    EXPECT_EQ(0U, fresh.useful);
}

TEST(HintFeedbackRoute, MatchesSourceAndRequestorWithoutOverwrite)
{
    class Sink : public HintFeedbackSink
    {
      public:
        std::vector<std::pair<unsigned, uint64_t>> events;
        void onHintFeedback(unsigned source, uint64_t id,
                            HintFeedbackEvent) override
        {
            events.emplace_back(source, id);
        }
    };

    Sink first_sink;
    Sink second_sink;
    Sink replacement_sink;
    HintFeedbackRouteTable<2> routes(5);
    const uint64_t first = hint_feedback::makeCandidateId(5, 1);
    const uint64_t second = hint_feedback::makeCandidateId(6, 2);
    const uint64_t replacement = hint_feedback::makeCandidateId(7, 3);

    EXPECT_TRUE(routes.remember(5, first, &first_sink, 100));
    EXPECT_TRUE(routes.remember(6, second, &second_sink, 100));
    EXPECT_EQ(&first_sink, routes.lookup(5, first, 101));
    EXPECT_EQ(nullptr, routes.lookup(6, first, 101));
    EXPECT_EQ(nullptr, routes.lookup(
        5, hint_feedback::makeCandidateId(8, 1), 101));
    EXPECT_FALSE(routes.remember(7, replacement, &replacement_sink, 101));
    EXPECT_EQ(2U, routes.routeCount());
    EXPECT_EQ(&first_sink, routes.lookup(5, first, 102));

    EXPECT_TRUE(routes.remember(7, replacement, &replacement_sink, 108));
    EXPECT_EQ(&replacement_sink, routes.lookup(7, replacement, 108));

    HintFeedbackSink *sink = &first_sink;
    sink->onHintFeedback(5, first, HintFeedbackEvent::Timely);
    ASSERT_EQ(1U, first_sink.events.size());
    EXPECT_EQ(5U, first_sink.events[0].first);
    EXPECT_EQ(first, first_sink.events[0].second);
}

} // namespace prefetch
} // namespace gem5
