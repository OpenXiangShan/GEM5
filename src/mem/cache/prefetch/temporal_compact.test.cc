#include <gtest/gtest.h>

#include <cstdio>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "mem/cache/prefetch/temporal_logic.hh"

using namespace gem5::prefetch::temporal;

namespace
{
constexpr uint64_t TestPC = 0x1002;

uint64_t
restoreConfidenceTag(uint64_t tag, unsigned set)
{
    const auto high = restoreIndexTag<Engine::CONF_SETS>(tag, 0);
    return high | (set ^ Engine::confidenceSet(high));
}

Replay
learnRecord(Engine &engine)
{
    for (unsigned i = 0; i < 1024; ++i) {
        auto record = engine.observe(TestPC, 0, i % 16);
        if (record)
            return *record;
    }
    ADD_FAILURE() << "No learned record";
    return {};
}

void
replaceRecord(Engine &engine, uint64_t trigger, uint64_t start)
{
    engine.observe(TestPC, 0, trigger);
    engine.visitTables([](unsigned index, auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, Recorder>) {
            if (index == 3)
                for (auto &set : table.data)
                    for (auto &entry : set)
                        entry = {};
        }
    });
    for (unsigned i = 0; i < 12; ++i)
        engine.observe(TestPC, 0, start + i);
}

template <class Mutator>
void
mutateConfidence(Engine &engine, uint64_t pc, int context, Mutator mutate)
{
    const auto set = Engine::confidenceSet(pc);
    bool found = false;
    engine.visitTables([&](unsigned, auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, Confidence>) {
            for (auto &entry : table.data[set])
                if (entry.valid &&
                    entry.pcTag == indexTag<Engine::CONF_SETS>(pc) &&
                    entry.context == context) {
                    mutate(entry);
                    found = true;
                    return;
                }
        }
    });
    ASSERT_TRUE(found);
}

uint64_t
tableAccessSum(Engine &engine, unsigned wanted)
{
    uint64_t total = 0;
    engine.visitTables([&](unsigned index, const auto &table) {
        if (index == wanted)
            for (const auto accesses : table.setAccesses)
                total += accesses;
    });
    return total;
}

std::vector<uint64_t>
sameConfidenceSetPCs(unsigned set, std::size_t count)
{
    std::vector<uint64_t> pcs;
    for (uint64_t pc = 0x1000; pcs.size() < count; pc += 2) {
        const auto hash = hashPC(pc);
        if (Engine::confidenceSet(hash) != set)
            continue;
        bool duplicate = false;
        for (const auto prior : pcs) {
            const auto priorHash = hashPC(prior);
            if (priorHash == hash ||
                indexTag<Engine::CONF_SETS>(priorHash) ==
                    indexTag<Engine::CONF_SETS>(hash)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
            pcs.push_back(pc);
    }
    return pcs;
}

ConfidenceRef
confidenceRefForHash(Engine &engine, uint64_t hash, int context)
{
    const auto set = Engine::confidenceSet(hash);
    ConfidenceRef ref;
    engine.visitTables([&](unsigned, auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, Confidence>) {
            for (unsigned way = 0; way < table.data[set].size(); ++way) {
                const auto &entry = table.data[set][way];
                if (entry.valid &&
                    entry.pcTag == indexTag<Engine::CONF_SETS>(hash) &&
                    entry.context == context) {
                    ref = {entry.generation, uint8_t(way), true};
                    break;
                }
            }
        }
    });
    return ref;
}

Replay
learnRecordForPC(Engine &engine, uint64_t actualPC, uint64_t firstLine)
{
    for (unsigned i = 0; i < 1024; ++i) {
        auto record = engine.observe(actualPC, 0, firstLine + i % 16);
        if (record)
            return *record;
    }
    ADD_FAILURE() << "No learned record for pc " << actualPC;
    return {};
}

Confidence
confidenceSnapshot(Engine &engine, uint64_t actualPC, int context)
{
    const auto confidence =
        engine.confidenceForHash(hashPC(actualPC), context, false);
    if (!confidence) {
        ADD_FAILURE() << "No confidence entry for pc " << actualPC;
        return {};
    }
    return *confidence;
}

enum class ProbeOutcome { Timely, Unused, Late };

const char *
probeOutcomeName(ProbeOutcome outcome)
{
    switch (outcome) {
      case ProbeOutcome::Timely:
        return "Timely";
      case ProbeOutcome::Unused:
        return "Unused";
      case ProbeOutcome::Late:
        return "Late";
    }
    return "Unknown";
}

std::optional<Replay>
nextRealIssueProbe(Engine &engine, uint64_t actualPC, int context,
                   uint64_t trigger, const char *tag)
{
    const auto blockedBefore = engine.counters.issueBlocked;
    const auto probesBefore = engine.counters.issueProbes;
    unsigned blocked = 0;
    std::optional<Replay> probe;
    for (unsigned i = 0; i < 64 && !probe; ++i) {
        auto replay = engine.query(actualPC, context, trigger);
        if (replay)
            probe = replay;
        else
            ++blocked;
    }
    EXPECT_EQ(blocked, 63U) << tag;
    EXPECT_EQ(engine.counters.issueBlocked - blockedBefore, 63U) << tag;
    EXPECT_EQ(engine.counters.issueProbes - probesBefore, 1U) << tag;
    if (!probe) {
        ADD_FAILURE() << "No real IssueProbe for " << tag;
        return std::nullopt;
    }
    EXPECT_EQ(probe->gate, ReplayGate::IssueProbe) << tag;
    EXPECT_EQ(probe->degree, 1U) << tag;
    EXPECT_LT(unsigned(probe->confidence.issue), 32U) << tag;
    EXPECT_TRUE(probe->confidenceRef.valid) << tag;
    std::printf("p0-extra %s step=query gate=IssueProbe degree=%u "
                "issue=%u meta=%u cid=g%u.way%u\n",
                tag, unsigned(probe->degree),
                unsigned(probe->confidence.issue),
                unsigned(probe->confidence.meta),
                unsigned(probe->confidenceRef.generation),
                unsigned(probe->confidenceRef.way));
    return probe;
}

Confidence
settleProbe(Engine &engine, uint64_t actualPC, int context,
            const Replay &probe, ProbeOutcome outcome, bool bonusMode,
            const char *tag, uint8_t expectedIssue, uint8_t expectedMeta,
            bool expectRecovered)
{
    const auto charge = engine.chargeAccepted(actualPC, context, 1);
    EXPECT_TRUE(charge) << tag;
    if (charge) {
        std::printf("p0-extra %s.charge accepted=1 issue=%u->%u "
                    "meta=%u->%u\n", tag,
                    unsigned(charge->before.issue),
                    unsigned(charge->after.issue),
                    unsigned(charge->before.meta),
                    unsigned(charge->after.meta));
    }

    if (outcome == ProbeOutcome::Unused) {
        const auto after = confidenceSnapshot(engine, actualPC, context);
        const auto ref = confidenceRefForHash(engine, hashPC(actualPC),
                                               context);
        EXPECT_TRUE(ref == probe.confidenceRef) << tag;
        EXPECT_EQ(after.issue, expectedIssue) << tag;
        EXPECT_EQ(after.meta, expectedMeta) << tag;
        std::printf("p0-extra %s.settle outcome=Unused issue=%u meta=%u "
                    "bonus=0 recovered=0\n", tag, unsigned(after.issue),
                    unsigned(after.meta));
        return after;
    }

    const auto update = engine.useful(actualPC, context,
        outcome == ProbeOutcome::Late, bonusMode, probe.confidenceRef);
    const bool expectBonus =
        bonusMode && outcome == ProbeOutcome::Timely;
    EXPECT_TRUE(update.identityMatch) << tag;
    EXPECT_EQ(update.bonusApplied, expectBonus) << tag;
    EXPECT_EQ(update.recovered, expectRecovered) << tag;
    EXPECT_EQ(update.after.issue, expectedIssue) << tag;
    EXPECT_EQ(update.after.meta, expectedMeta) << tag;
    std::printf("p0-extra %s.settle outcome=%s issue=%u meta=%u bonus=%u "
                "recovered=%u identity=%u\n", tag,
                probeOutcomeName(outcome), unsigned(update.after.issue),
                unsigned(update.after.meta), unsigned(update.bonusApplied),
                unsigned(update.recovered), unsigned(update.identityMatch));
    return update.after;
}
} // anonymous namespace

TEST(TemporalFeedback, LifecycleKeepsSendAfterEarlyDemandAndDeduplicates)
{
    RecordRef owner(24575, 32767);
    EXPECT_FALSE(owner.sent());
    EXPECT_FALSE(owner.settled());
    owner.settle();
    EXPECT_TRUE(owner.settled());
    EXPECT_FALSE(owner.sent());
    owner.markSent();
    EXPECT_TRUE(owner.sent());
    EXPECT_TRUE(owner.settled());
    owner.markSent();
    owner.settle();
    EXPECT_EQ(owner.slot(), 24575);
    EXPECT_EQ(owner.generation(), 32767);
}

TEST(TemporalFeedback, ChangedContentsRejectOldReferences)
{
    auto engine = std::make_unique<Engine>();
    const auto record = learnRecord(*engine);
    ASSERT_TRUE(engine->inspect(record.reference));
    replaceRecord(*engine, record.trigger, 1000);
    EXPECT_FALSE(engine->inspect(record.reference));
    EXPECT_FALSE(engine->feedback(record.reference, FeedbackKind::Timely));
    EXPECT_EQ(engine->counters.staleFeedback, 1);
}

TEST(TemporalFeedback, SameContentsPreserveGeneration)
{
    auto engine = std::make_unique<Engine>();
    replaceRecord(*engine, 0, 1000);
    // Prime Filter frequency, then install this exact record twice.
    for (unsigned i = 0; i < 64; ++i)
        engine->observe(TestPC, 0, 2000 + i);
    replaceRecord(*engine, 0, 1000);
    const auto first = engine->observe(TestPC, 0, 0);
    ASSERT_TRUE(first);
    ASSERT_TRUE(engine->feedback(first->reference, FeedbackKind::Timely));
    const auto before = engine->inspect(first->reference);
    ASSERT_TRUE(before);
    replaceRecord(*engine, 0, 1000);
    const auto after = engine->inspect(first->reference);
    ASSERT_TRUE(after);
    EXPECT_EQ(before->bits, after->bits);
    EXPECT_GT(engine->counters.recordRefreshes, 0);
}

TEST(TemporalFeedback, WrapInvalidatesOwnersBeforeGenerationReuse)
{
    auto engine = std::make_unique<Engine>();
    auto record = learnRecord(*engine);
    auto owner = record.reference;
    unsigned wraps = 0;
    engine->setInvalidationHandler([&](unsigned slot) {
        ++wraps;
        if (owner.slot() == slot)
            owner.settle();
    });
    for (unsigned i = 0; i < 65537 && !wraps; ++i)
        replaceRecord(*engine, record.trigger, 1000 + (i & 1) * 100);
    EXPECT_GT(wraps, 0);
    EXPECT_TRUE(owner.settled());
    EXPECT_GT(engine->counters.generationWraps, 0);
}

TEST(TemporalHash, DistinguishesAdjacentCompressedInstructions)
{
    for (uint64_t base : {0ULL, 0x10000ULL, 0x80000000ULL,
                          0xffffffffffff0000ULL}) {
        for (unsigned offset = 0; offset < 4096; offset += 4) {
            EXPECT_NE(hashPC(base + offset), hashPC(base + offset + 2));
            EXPECT_LT(hashPC(base + offset), 1ULL << 22);
        }
    }
}

TEST(TemporalReplacement, FirstUseControlsRripAndLookupDoesNotPromote)
{
    auto engine = std::make_unique<Engine>();
    const auto record = learnRecord(*engine);
    ASSERT_TRUE(engine->replacementPriority(record.reference));
    EXPECT_EQ(*engine->replacementPriority(record.reference), 2);
    engine->feedback(record.reference, FeedbackKind::Timely);
    EXPECT_EQ(*engine->replacementPriority(record.reference), 0);
    engine->feedback(record.reference, FeedbackKind::Late);
    EXPECT_EQ(*engine->replacementPriority(record.reference), 1);
    engine->observe(TestPC, 0, record.trigger);
    EXPECT_EQ(*engine->replacementPriority(record.reference), 1);
    engine->feedback(record.reference, FeedbackKind::Unused);
    EXPECT_EQ(*engine->replacementPriority(record.reference), 3);
    replaceRecord(*engine, record.trigger, 1000);
    EXPECT_FALSE(engine->feedback(record.reference, FeedbackKind::Timely));
    EXPECT_FALSE(engine->replacementPriority(record.reference));
}

TEST(TemporalReplacement, SameContentsKeepPriorityAndPcConfidence)
{
    auto engine = std::make_unique<Engine>();
    engine->mark(TestPC, 0, 2);
    for (unsigned i = 0; i < 64; ++i)
        engine->observe(TestPC, 0, 2000 + i);
    replaceRecord(*engine, 0, 1000);
    const auto record = engine->observe(TestPC, 0, 0);
    ASSERT_TRUE(record);
    EXPECT_EQ(*engine->replacementPriority(record->reference), 2);
    engine->feedback(record->reference, FeedbackKind::Timely);
    replaceRecord(*engine, 0, 1000);
    EXPECT_EQ(*engine->replacementPriority(record->reference), 0);
    engine->visitTables([](unsigned, const auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, Confidence>)
            for (const auto &set : table.data)
                for (const auto &entry : set)
                    if (entry.valid) {
                        EXPECT_EQ(entry.issue, 32);
                        EXPECT_EQ(entry.meta, 32);
                    }
    });
}

TEST(TemporalPlacement, FixedMappingKeepsPcAndContextIdentity)
{
    auto engine = std::make_unique<Engine>();
    unsigned replays = 0;
    for (unsigned i = 0; i < 4096; ++i) {
        const unsigned pcIndex = (i / 32) % 2;
        const uint64_t pc = TestPC + pcIndex * 2;
        const int context = (i / 256) % 2;
        const uint64_t base = 1000 + (pcIndex * 2 + context) * 100000;
        engine->mark(pc, context, 1);
        const auto record = engine->observe(pc, context, base + i % 16);
        if (record) {
            ++replays;
            EXPECT_EQ(record->pc, hashPC(pc));
            EXPECT_EQ(record->context, context);
            for (auto line : record->lines) {
                EXPECT_GE(line, base);
                EXPECT_LT(line, base + 16);
            }
        }
    }
    EXPECT_GT(replays, 0);
    engine->visitTables([](unsigned index, const auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        for (unsigned set = 0; set < table.data.size(); ++set) {
            for (const auto &entry : table.data[set]) {
                if (!entryValid(entry))
                    continue;
                uint64_t pc;
                if constexpr (std::is_same_v<Entry, Filter>) {
                    pc = restorePlacementTag<Engine::FILTER_SETS>(
                        entry.pcTag, set);
                } else if constexpr (std::is_same_v<Entry, Confidence>) {
                    pc = restoreConfidenceTag(
                        entry.pcTag, set);
                } else if constexpr (std::is_same_v<Entry, Recorder>) {
                    pc = restoreIndexTag<Engine::RECORDER_SETS>(
                        entry.pcTag, set);
                } else if constexpr (std::is_same_v<Entry, IndexedPCEntry>) {
                    pc = restoreIndexTag<256>(entry.pcTag, set);
                } else {
                    pc = entry.pc;
                }
                EXPECT_TRUE(pc == hashPC(TestPC) || pc == hashPC(TestPC + 2));
                EXPECT_TRUE(entry.context == 0 || entry.context == 1);
                if constexpr (std::is_same_v<Entry, Filter>) {
                    EXPECT_EQ(set, placementPC(pc) &
                              (Engine::FILTER_SETS - 1));
                } else if constexpr (std::is_same_v<Entry, Confidence>) {
                    EXPECT_EQ(set, Engine::confidenceSet(pc));
                } else if constexpr (std::is_same_v<Entry, Sample>) {
                    const auto base = restoreIndexTag<Engine::SAMPLER_SETS>(
                        entry.baseTag, set);
                    EXPECT_GE(base, 1000);
                    EXPECT_LT(base, 301016);
                } else if constexpr (std::is_same_v<Entry, Recorder>) {
                    EXPECT_EQ(set, pc & (Engine::RECORDER_SETS - 1));
                } else if constexpr (std::is_same_v<Entry, MetaEntry>) {
                    const auto trigger = restoreMetaTrigger<Engine::META_SETS>(
                        entry.triggerTag, pc, set);
                    const auto rotated = ((pc << 5) | (pc >> 37)) &
                        ((1ULL << 42) - 1);
                    EXPECT_EQ(set, (trigger ^ (trigger >> 10) ^
                        (trigger >> 20) ^ (trigger >> 30) ^ rotated ^
                        (pc >> 6)) % Engine::META_SETS);
                } else {
                    EXPECT_EQ(set, pc & 255);
                }
            }
        }
    });
}

TEST(TemporalPlacement, IndexedPcKeysRecoverEveryHashIdentity)
{
    for (uint64_t pc = 0; pc < (1ULL << 22); ++pc) {
        ASSERT_EQ(restorePlacementTag<Engine::FILTER_SETS>(
            indexTag<Engine::FILTER_SETS>(pc),
            placementPC(pc) & (Engine::FILTER_SETS - 1)), pc);
        ASSERT_EQ(restoreConfidenceTag(
            indexTag<Engine::CONF_SETS>(pc),
            Engine::confidenceSet(pc)), pc);
        ASSERT_EQ(restoreIndexTag<Engine::RECORDER_SETS>(
            indexTag<Engine::RECORDER_SETS>(pc),
            pc & (Engine::RECORDER_SETS - 1)), pc);
        ASSERT_EQ(restoreIndexTag<256>(indexTag<256>(pc), pc & 255), pc);
    }
}

TEST(TemporalPlacement, IndexedSamplerPreservesAddressAndContext)
{
    auto engine = std::make_unique<Engine>();
    constexpr uint64_t Limit = (1ULL << 42) - 1;
    for (uint64_t line : std::array<uint64_t, 8>{
             0, 1, 126, 127, 128, 129, Limit - 1, Limit})
    {
        for (int context : {0, 1}) {
            // Reset only the Filter so each pair has the chosen base.
            engine->visitTables([](unsigned, auto &table) {
                using Entry = std::decay_t<decltype(table.data[0][0])>;
                if constexpr (std::is_same_v<Entry, Filter>)
                    for (auto &row : table.data)
                        for (auto &entry : row)
                            entry = {};
            });
            engine->observe(TestPC, context, line);
            engine->observe(TestPC, context, line);
            unsigned found = 0;
            engine->visitTables([&](unsigned, const auto &table) {
                using Entry = std::decay_t<decltype(table.data[0][0])>;
                if constexpr (std::is_same_v<Entry, Sample>) {
                    const unsigned set = line & (Engine::SAMPLER_SETS - 1);
                    for (const auto &entry : table.data[set]) {
                        if (!entry.valid || entry.context != context ||
                            entry.baseTag != indexTag<Engine::SAMPLER_SETS>(line))
                            continue;
                        ++found;
                        EXPECT_EQ(entry.target, line);
                        EXPECT_EQ(entry.pc, hashPC(TestPC));
                        EXPECT_EQ(restoreIndexTag<Engine::SAMPLER_SETS>(
                            entry.baseTag, set), line);
                    }
                }
            });
            EXPECT_EQ(found, 1);
        }
    }
}

TEST(TemporalPlacement, RecorderVictimRestoresItsOwnPcBeforeInstall)
{
    auto engine = std::make_unique<Engine>();
    const auto victimPc = hashPC(TestPC);
    const unsigned set = victimPc & (Engine::RECORDER_SETS - 1);
    uint64_t incomingPc = 0;
    while ((hashPC(incomingPc) & (Engine::RECORDER_SETS - 1)) != set ||
           hashPC(incomingPc) == victimPc ||
           indexTag<Engine::RECORDER_SETS>(hashPC(incomingPc)) ==
               indexTag<Engine::RECORDER_SETS>(victimPc) + 1)
        incomingPc += 2;
    const std::vector<uint64_t> targets{1, 2, 3, 4, 5, 6, 7, 8, 9};
    engine->visitTables([&](unsigned, auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, Recorder>) {
            for (unsigned way = 0; way < Engine::RECORDER_WAYS; ++way) {
                auto &entry = table.data[set][way];
                entry.valid = true;
                entry.pcTag = indexTag<Engine::RECORDER_SETS>(victimPc) + way;
                entry.context = 0;
                entry.roles = 3;
                entry.trigger = 12345;
                entry.lines = targets;
            }
        }
    });
    for (unsigned i = 0; i < 3; ++i)
        engine->observe(incomingPc, 0, 999);
    const auto installed = engine->peek(TestPC, 0, 12345);
    ASSERT_TRUE(installed);
    EXPECT_EQ(installed->pc, victimPc);
    EXPECT_EQ(installed->roles, 3);
    EXPECT_EQ(installed->lines, targets);
    EXPECT_EQ(engine->counters.replacements, 1);
    EXPECT_FALSE(engine->peek(incomingPc, 0, 12345));
}

TEST(TemporalPlacement, MetaTriggerRecoveryPreservesEveryLowBit)
{
    uint64_t random = 0x342abc;
    constexpr uint64_t Limit = (1ULL << 42) - 1;
    for (uint64_t high : std::array<uint64_t, 6>{
             0, 1, 2, (1ULL << 24), (1ULL << 33) - 2, (1ULL << 33) - 1})
    {
        for (uint64_t low = 0; low < 512; ++low) {
            const auto trigger = (high << 9) | low;
            for (uint64_t pc : {0ULL, 1ULL, (1ULL << 22) - 1}) {
                const unsigned set = metaHash(pc, trigger) % Engine::META_SETS;
                ASSERT_EQ(restoreMetaTrigger<Engine::META_SETS>(
                    metaTriggerTag<Engine::META_SETS>(trigger), pc, set), trigger);
            }
        }
    }
    for (unsigned i = 0; i < 100000; ++i) {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        const auto trigger = random & Limit;
        const auto pc = (random >> 42) & ((1ULL << 22) - 1);
        const unsigned set = metaHash(pc, trigger) % Engine::META_SETS;
        ASSERT_EQ(restoreMetaTrigger<Engine::META_SETS>(
            metaTriggerTag<Engine::META_SETS>(trigger), pc, set), trigger);
    }
}

TEST(TemporalCompression, MetaReferenceKeepsAllCompletedLengthsAndInvalidity)
{
    MetaPoolRef invalid;
    EXPECT_FALSE(invalid.valid());
    EXPECT_FALSE(invalid.reference().valid());
    EXPECT_EQ(invalid.reference().length, 0);
    for (unsigned slot : {0U, 1U, 6143U, 18431U, 32766U}) {
        for (unsigned length = 9; length <= 16; ++length) {
            for (bool compact : {false, true}) {
                const MetaPoolRef packed(PoolRef{slot, uint8_t(length), compact});
                ASSERT_TRUE(packed.valid());
                const auto reference = packed.reference();
                EXPECT_EQ(reference.slot, slot);
                EXPECT_EQ(reference.length, length);
                EXPECT_EQ(reference.compact, compact);
            }
        }
    }
    EXPECT_THROW((MetaPoolRef(PoolRef{32767, 12, true})), std::invalid_argument);
    EXPECT_THROW((MetaPoolRef(PoolRef{0, 8, true})), std::invalid_argument);
    EXPECT_THROW((MetaPoolRef(PoolRef{0, 17, false})), std::invalid_argument);
    EXPECT_FALSE(MetaPoolRef(PoolRef{PoolRef::Invalid, 12, true}).valid());
}

TEST(TemporalPlacement, MetaSeparatesSameSetTagsAndPreservesExistingHashAliases)
{
    auto engine = std::make_unique<Engine>();
    const auto pc = hashPC(TestPC);
    const unsigned set = metaHash(pc, 0) % Engine::META_SETS;
    uint64_t other = 0;
    for (uint64_t tag = 1; !other; ++tag) {
        const auto trigger = restoreMetaTrigger<Engine::META_SETS>(tag, pc, set);
        if (metaHash(pc, trigger) % Engine::META_SETS == set)
            other = trigger;
    }
    for (unsigned i = 0; i < 64; ++i)
        engine->observe(TestPC, 0, 10000 + i);
    replaceRecord(*engine, 0, 100);
    replaceRecord(*engine, other, 100000);
    const auto first = engine->peek(TestPC, 0, 0);
    const auto second = engine->peek(TestPC, 0, other);
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    EXPECT_NE(first->lines, second->lines);
    const uint64_t alias = TestPC ^ 2 ^ (1ULL << 23);
    ASSERT_EQ(hashPC(alias), pc);
    const auto aliased = engine->query(alias, 0, other);
    ASSERT_TRUE(aliased);
    EXPECT_EQ(aliased->pc, pc);
    EXPECT_EQ(aliased->trigger, other);
    EXPECT_EQ(aliased->lines, second->lines);
    EXPECT_FALSE(engine->peek(TestPC, 1, other));
    uint64_t unrelated = 0;
    while (hashPC(unrelated) == pc ||
           metaHash(hashPC(unrelated), other) % Engine::META_SETS != set)
        unrelated += 2;
    EXPECT_FALSE(engine->peek(unrelated, 0, other));
}

TEST(TemporalCompression, ExhaustedFullPoolRetainsMetaPayloadAndGeneration)
{
    auto engine = std::make_unique<Engine>();
    for (unsigned i = 0; i < 64; ++i)
        engine->observe(TestPC, 0, 10000 + i);
    replaceRecord(*engine, 0, 100);
    const auto before = engine->query(TestPC, 0, 0);
    ASSERT_TRUE(before);
    const auto state = engine->inspect(before->reference);
    ASSERT_TRUE(state);
    for (unsigned i = 0; i < Engine::FULL_SLOTS; ++i)
        replaceRecord(*engine, 1000 + i, (1ULL << 35) + i * 16);
    ASSERT_EQ(engine->recordPools().fullOccupancy(), Engine::FULL_SLOTS);
    const auto installed = engine->counters.records;
    const auto failures = engine->recordPools().failures;
    replaceRecord(*engine, 0, 1ULL << 40);
    const auto after = engine->peek(TestPC, 0, 0);
    ASSERT_TRUE(after);
    EXPECT_EQ(after->pc, before->pc);
    EXPECT_EQ(after->trigger, before->trigger);
    EXPECT_EQ(after->lines, before->lines);
    ASSERT_TRUE(engine->inspect(before->reference));
    EXPECT_EQ(engine->inspect(before->reference)->bits, state->bits);
    EXPECT_EQ(engine->counters.records, installed);
    EXPECT_EQ(engine->recordPools().failures, failures + 1);
}

TEST(TemporalEngine, FixedCapacitySupportsTheExistingRecordLengths)
{
    for (unsigned length = 9; length <= 16; ++length) {
        auto engine = std::make_unique<Engine>(length);
        engine->visitTables([](unsigned index, const auto &table) {
            if (index == 4)
                EXPECT_EQ(table.data.size() * table.data[0].size(), Engine::META_ENTRIES);
        });
        EXPECT_EQ(engine->recordPools().allocatedBytes(),
            uint64_t(length) * (Engine::COMPACT_SLOTS * sizeof(uint16_t) +
                                Engine::FULL_SLOTS * sizeof(uint64_t)));
    }
    EXPECT_THROW(Engine(8), std::invalid_argument);
    EXPECT_THROW(Engine(17), std::invalid_argument);
}

TEST(TemporalCompression, SignedBoundariesAndCrossPageOrderAreLossless)
{
    RecordPools pools(12, 2, 2);
    PoolRef reference;
    const uint64_t trigger = 65536;
    const std::vector<uint64_t> lines = {
        trigger - 32768, trigger + 32767, trigger, trigger - 65,
        trigger + 65, trigger - 1, trigger + 1, trigger + 4096,
        trigger - 4096};
    ASSERT_TRUE(pools.store(reference, trigger, lines));
    EXPECT_TRUE(reference.compact);
    EXPECT_EQ(pools.load(reference, trigger), lines);
    EXPECT_EQ(pools.compactOccupancy(), 1);
    EXPECT_EQ(pools.fullOccupancy(), 0);
}

TEST(TemporalCompression, OutOfRangeAndUint64LimitsUseFullAddresses)
{
    RecordPools pools(12, 2, 2);
    PoolRef reference;
    for (auto lines : {std::vector<uint64_t>{0, 32768},
                       std::vector<uint64_t>{0, UINT64_MAX}}) {
        ASSERT_TRUE(pools.store(reference, 0, lines));
        EXPECT_FALSE(reference.compact);
        EXPECT_EQ(pools.load(reference, 0), lines);
    }
    const std::vector<uint64_t> high = {UINT64_MAX, UINT64_MAX - 32768};
    ASSERT_TRUE(pools.store(reference, UINT64_MAX, high));
    EXPECT_TRUE(reference.compact);
    EXPECT_EQ(pools.load(reference, UINT64_MAX), high);
    EXPECT_EQ(pools.formatSwitches, 1);
}

TEST(TemporalCompression, SupportsEveryConfiguredRecordLength)
{
    for (unsigned length = 9; length <= 16; ++length) {
        RecordPools pools(length, 1, 1);
        PoolRef reference;
        std::vector<uint64_t> lines;
        for (unsigned n = 1; n <= length; ++n) {
            lines.push_back(4000 + n * 2);
            ASSERT_TRUE(pools.store(reference, 4000, lines));
            EXPECT_EQ(pools.load(reference, 4000), lines);
        }
        lines.push_back(0);
        EXPECT_THROW(pools.store(reference, 4000, lines), std::invalid_argument);
    }
}

TEST(TemporalCompression, DecodeRejectsRelativeAddressOverflow)
{
    RecordPools pools(12, 1, 1);
    PoolRef reference;
    ASSERT_TRUE(pools.store(reference, 65536, {32768}));
    EXPECT_THROW(pools.load(reference, 0), std::overflow_error);
    ASSERT_TRUE(pools.store(reference, 65536, {98303}));
    EXPECT_THROW(pools.load(reference, UINT64_MAX), std::overflow_error);
}

TEST(TemporalCompression, FullPoolsPreserveVictimAndReleasedSlotsAreReusable)
{
    RecordPools pools(12, 1, 1);
    PoolRef compact, full, third;
    ASSERT_TRUE(pools.store(compact, 100, {101, 102}));
    ASSERT_TRUE(pools.store(full, 100, {100000, 1}));
    EXPECT_FALSE(pools.store(third, 100, {103}));
    EXPECT_FALSE(third.valid());
    EXPECT_FALSE(pools.store(compact, 100, {1000000}));
    EXPECT_EQ(pools.load(compact, 100), (std::vector<uint64_t>{101, 102}));
    // A compact update can fall back to its already allocated full slot.
    ASSERT_TRUE(pools.store(full, 100, {103, 104}));
    EXPECT_FALSE(full.compact);
    EXPECT_EQ(pools.load(full, 100), (std::vector<uint64_t>{103, 104}));
    EXPECT_EQ(pools.compactOccupancy() + pools.fullOccupancy(), 2);

    RecordPools switching(12, 1, 1);
    PoolRef moving, reused;
    ASSERT_TRUE(switching.store(moving, 100, {101}));
    ASSERT_TRUE(switching.store(moving, 100, {100000}));
    ASSERT_TRUE(switching.store(reused, 100, {102}));
    EXPECT_EQ(switching.load(moving, 100), (std::vector<uint64_t>{100000}));
    EXPECT_EQ(switching.load(reused, 100), (std::vector<uint64_t>{102}));
}

TEST(TemporalCompression, ExpandedSlotsPreserveFeedbackIdentity)
{
    auto engine = std::make_unique<Engine>();
    const auto record = learnRecord(*engine);
    EXPECT_TRUE(engine->inspect(record.reference));
    EXPECT_TRUE(engine->feedback(record.reference, FeedbackKind::Timely));
    const auto copy = engine->peek(TestPC, 0, record.trigger);
    ASSERT_TRUE(copy);
    EXPECT_EQ(copy->lines, record.lines);
    RecordRef upper(24575, 32767);
    upper.markSent();
    upper.settle();
    EXPECT_EQ(upper.slot(), 24575);
    EXPECT_EQ(upper.generation(), 32767);
    EXPECT_THROW(RecordRef(32768, 1), std::out_of_range);
    EXPECT_THROW(RecordRef(0, 32768), std::out_of_range);
}

TEST(TemporalHash, EveryHalfwordIn22BitWindowIsUnique)
{
    std::vector<bool> seen(1 << 22);
    for (uint64_t pc = 0; pc < (1ULL << 23); pc += 2) {
        const auto hash = hashPC(pc);
        ASSERT_LT(hash, seen.size());
        ASSERT_FALSE(seen[hash]) << "PC " << pc;
        seen[hash] = true;
    }
}

TEST(TemporalHash, AlignedStridesReachEveryPcIndexedSet)
{
    for (const auto stride : {2, 4, 16, 64, 4096}) {
        std::array<unsigned, 256> counts{};
        for (uint64_t i = 0; i < 65536; ++i)
            ++counts[hashPC(0x400000 + i * stride) & 255];
        const auto min = *std::min_element(counts.begin(), counts.end());
        const auto max = *std::max_element(counts.begin(), counts.end());
        EXPECT_GT(min, 0) << stride;
        EXPECT_LE(max, 2 * min) << stride;
    }
}

TEST(TemporalRoles, HalfwordPcsAndContextsStayIndependent)
{
    auto engine = std::make_unique<Engine>();
    engine->mark(0x1000, 0, 1);
    engine->mark(0x1002, 0, 2);
    EXPECT_EQ(engine->roles(0x1000, 0), 1);
    EXPECT_EQ(engine->roles(0x1002, 0), 2);
    EXPECT_EQ(engine->roles(0x1000, 1), 0);
    engine->mark(0x1000, 1, 2);
    EXPECT_EQ(engine->roles(0x1000, 0),
              Engine::ROLE_WAYS == 1 ? 0 : 1);
    EXPECT_EQ(engine->roles(0x1000, 1), 2);
    const auto oldContext =
        engine->confidenceForHash(hashPC(0x1000), 0, false);
    const auto newContext =
        engine->confidenceForHash(hashPC(0x1000), 1, false);
    ASSERT_TRUE(oldContext);
    ASSERT_TRUE(newContext);
    EXPECT_TRUE(oldContext->dependent);
    EXPECT_TRUE(newContext->dependent);
    engine->mark(0x1000, 0, 2);
    EXPECT_EQ(engine->roles(0x1000, 0),
              Engine::ROLE_WAYS == 1 ? 2 : 3);
}

TEST(TemporalTables, ReadMissDoesNotEvictOrAllocate)
{
    Table<PCEntry, 1, 2> table;
    for (uint64_t pc : {2, 4}) {
        bool hit;
        auto &entry = table.access(0,
            [pc](const auto &e) { return e.pc == pc; }, hit);
        EXPECT_FALSE(hit);
        entry.valid = true;
        entry.pc = pc;
    }
    bool hit;
    table.access(0, [](const auto &e) { return e.pc == 6; }, hit, false);
    EXPECT_FALSE(hit);
    EXPECT_EQ(table.setEvictions[0], 0);
    EXPECT_TRUE(table.data[0][0].valid);
    EXPECT_TRUE(table.data[0][1].valid);
    table.access(0, [](const auto &e) { return e.pc == 6; }, hit);
    EXPECT_EQ(table.setEvictions[0], 1);
    EXPECT_EQ(table.setAccesses[0], 4);
}

TEST(TemporalEngine, RepeatedSequenceProducesContextLocalReplay)
{
    auto engine = std::make_unique<Engine>();
    bool replay = false;
    for (unsigned i = 0; i < 1024; ++i) {
        const auto output = engine->observe(0x1002, 0, i % 16);
        if (output) {
            replay = true;
            EXPECT_EQ(output->context, 0);
            EXPECT_FALSE(output->lines.empty());
            EXPECT_LE(output->lines.size(), 12);
        }
    }
    EXPECT_TRUE(replay);
    EXPECT_GT(engine->counters.records, 0);
    EXPECT_FALSE(engine->observe(0x1002, 1, 0));
}

TEST(TemporalEngine, MeasureAllTablesWithHalfwordPcTraffic)
{
    auto engine = std::make_unique<Engine>();
    for (uint64_t index = 0; index < 4096; ++index) {
        const uint64_t pc = 0x400000 + index * 2;
        engine->mark(pc, 0, 1);
        for (uint64_t i = 0; i < 64; ++i)
            engine->observe(pc, 0, (index * 131 + i * 17) & 16383);
    }
    engine->visitTables([](unsigned index, const auto &table) {
        const auto used = std::count_if(table.setAccesses.begin(),
            table.setAccesses.end(), [](auto count) { return count != 0; });
        EXPECT_GE(used, table.data.size() * 9 / 10) << index;
        for (const auto &set : table.data) {
            const auto occupied = std::count_if(set.begin(), set.end(),
                [](const auto &entry) { return entryValid(entry); });
            EXPECT_LE(occupied, set.size());
        }
    });
}

TEST(TemporalOutcome, FirstLoadAndResidencyAreIndependentOfLegacySettlement)
{
    RecordRef legacy(1, 1);
    OutcomeState outcome;
    EXPECT_EQ(outcome.advance(OutcomeEvent::Sent), OutcomeState::Send);
    legacy.settle(); // A store or another legacy terminal event.
    EXPECT_EQ(outcome.advance(OutcomeEvent::HitReady),
              OutcomeState::Useful | OutcomeState::Timely);
    EXPECT_TRUE(legacy.settled());
    EXPECT_TRUE(outcome.resolved());
    EXPECT_EQ(outcome.advance(OutcomeEvent::HitReady), 0);
    EXPECT_EQ(outcome.advance(OutcomeEvent::Late), 0);
    EXPECT_EQ(outcome.advance(OutcomeEvent::Evicted), 0);
}

TEST(TemporalOutcome, UnsentEventsDoNotCreditAndEarlyLateSendIsCountedOnce)
{
    OutcomeState outcome;
    EXPECT_EQ(outcome.advance(OutcomeEvent::Late), 0);
    EXPECT_FALSE(outcome.sent());
    EXPECT_EQ(outcome.advance(OutcomeEvent::Sent),
              OutcomeState::Send | OutcomeState::Late);
    EXPECT_EQ(outcome.advance(OutcomeEvent::Sent), 0);
    EXPECT_EQ(outcome.advance(OutcomeEvent::HitReady), OutcomeState::Useful);
    EXPECT_EQ(outcome.advance(OutcomeEvent::Evicted), 0);
}

TEST(TemporalOutcome, LateMshrAloneIsNotAProvenLoadHit)
{
    OutcomeState outcome;
    outcome.advance(OutcomeEvent::Sent);
    EXPECT_EQ(outcome.advance(OutcomeEvent::Late), OutcomeState::Late);
    EXPECT_EQ(outcome.advance(OutcomeEvent::Evicted), OutcomeState::Unused);
    EXPECT_EQ(outcome.advance(OutcomeEvent::HitReady), 0);
    EXPECT_EQ(outcome.advance(OutcomeEvent::Evicted), 0);
}

TEST(TemporalOutcome, DataNotReadyHitIsUsefulButNotTimely)
{
    OutcomeState outcome;
    outcome.advance(OutcomeEvent::Sent);
    EXPECT_EQ(outcome.advance(OutcomeEvent::HitDelayed),
              OutcomeState::Useful | OutcomeState::Late);
    EXPECT_EQ(outcome.advance(OutcomeEvent::HitReady), 0);
    EXPECT_EQ(outcome.advance(OutcomeEvent::Evicted), 0);
}

TEST(TemporalOutcome, EvictionBeforeSendRetainsPendingOutcome)
{
    OutcomeState outcome;
    EXPECT_EQ(outcome.advance(OutcomeEvent::Evicted), 0);
    EXPECT_EQ(outcome.advance(OutcomeEvent::Sent),
              OutcomeState::Send | OutcomeState::Unused);
    EXPECT_EQ(outcome.advance(OutcomeEvent::HitReady), 0);
}

TEST(TemporalDegree, ConfidenceBoundariesAndGates)
{
    Confidence confidence;
    confidence.sentEvidence = 0;
    confidence.usefulness = 63;
    EXPECT_EQ(dynamicReplayDegree(confidence), 4);
    confidence.sentEvidence = 3;
    EXPECT_EQ(dynamicReplayDegree(confidence), 4);

    confidence.sentEvidence = 4;
    confidence.usefulness = 0;
    EXPECT_EQ(dynamicReplayDegree(confidence), 2);
    confidence.usefulness = 23;
    EXPECT_EQ(dynamicReplayDegree(confidence), 2);
    confidence.usefulness = 24;
    EXPECT_EQ(dynamicReplayDegree(confidence), 4);
    confidence.usefulness = 39;
    EXPECT_EQ(dynamicReplayDegree(confidence), 4);
    confidence.usefulness = 40;
    EXPECT_EQ(dynamicReplayDegree(confidence), 8);
    confidence.usefulness = 51;
    EXPECT_EQ(dynamicReplayDegree(confidence), 8);
    confidence.usefulness = 52;
    EXPECT_EQ(dynamicReplayDegree(confidence), 8);
    confidence.sentEvidence = 7;
    EXPECT_EQ(dynamicReplayDegree(confidence), 8);
    confidence.sentEvidence = 8;
    EXPECT_EQ(dynamicReplayDegree(confidence), 12);

    EXPECT_EQ(replayDegree(confidence, ReplayGate::Allowed, 6), 6);
    EXPECT_EQ(replayDegree(confidence, ReplayGate::IssueProbe, 6), 1);
    EXPECT_EQ(replayDegree(confidence, ReplayGate::IssueBlocked), 0);
    EXPECT_EQ(replayDegree(confidence, ReplayGate::Paused), 0);
    EXPECT_EQ(replayDegree(confidence, ReplayGate::Allowed, 0), 0);
    EXPECT_EQ(replayDegree(confidence, ReplayGate::IssueProbe, 0), 0);
    EXPECT_EQ(replayDegree(confidence, ReplayGate::Allowed), 12);
}

TEST(TemporalReplayPlan, StableFilteringAndFixedDegrees)
{
    const std::vector<uint64_t> lines = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    for (const unsigned degree : {2u, 4u, 6u, 8u, 12u}) {
        std::vector<ReplayDecision> decisions;
        unsigned visibleCalls = 0;
        unsigned admitCalls = 0;
        const unsigned accepted = planReplay(lines, 0, degree, 4, 8,
            [&](const ReplayDecision &) {
                ++visibleCalls;
                return true;
            },
            [&](const ReplayDecision &) {
                ++admitCalls;
                return true;
            },
            [&](const ReplayDecision &decision) {
                decisions.push_back(decision);
            });
        ASSERT_EQ(decisions.size(), lines.size());
        EXPECT_EQ(accepted, degree);
        EXPECT_EQ(visibleCalls, degree);
        EXPECT_EQ(admitCalls, degree);
        unsigned l1d = 0;
        unsigned l2 = 0;
        for (unsigned i = 0; i < decisions.size(); ++i) {
            const auto &decision = decisions[i];
            EXPECT_EQ(decision.originalPosition, i + 1);
            if (i < degree) {
                EXPECT_EQ(decision.disposition,
                          ReplayDisposition::Admitted);
                EXPECT_EQ(decision.untriggeredPosition, i + 1);
                EXPECT_EQ(decision.filteredPosition, i + 1);
                EXPECT_EQ(decision.admissionPosition, i + 1);
                const auto expected = i < 4 ? ReplayTarget::L1D :
                                              ReplayTarget::L2;
                EXPECT_EQ(decision.target, expected);
                ++(i < 4 ? l1d : l2);
            } else {
                EXPECT_EQ(decision.disposition,
                          ReplayDisposition::NotChecked);
                EXPECT_EQ(decision.admissionPosition, 0);
                EXPECT_EQ(decision.target, ReplayTarget::None);
            }
        }
        EXPECT_EQ(l1d, std::min(degree, 4u));
        EXPECT_EQ(l2, degree > 4 ? degree - 4 : 0);
    }
}

TEST(TemporalReplayPlan, RetainedCountBoundaries)
{
    const std::vector<uint64_t> lines = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    EXPECT_EQ(planReplay(std::vector<uint64_t>{}, 0, 12, 4, 8,
        [](const ReplayDecision &) { return true; },
        [](const ReplayDecision &) { return true; },
        [](const ReplayDecision &) {}), 0);
    for (const unsigned retained : {0u, 1u, 4u, 8u, 12u}) {
        std::vector<ReplayDecision> decisions;
        const unsigned accepted = planReplay(lines, 0, 12, 4, 8,
            [&](const ReplayDecision &decision) {
                return decision.line <= retained;
            },
            [](const ReplayDecision &) { return true; },
            [&](const ReplayDecision &decision) {
                decisions.push_back(decision);
            });
        ASSERT_EQ(decisions.size(), lines.size());
        EXPECT_EQ(accepted, retained);
        unsigned l1d = 0;
        unsigned l2 = 0;
        for (const auto &decision : decisions) {
            if (decision.disposition != ReplayDisposition::Admitted)
                continue;
            ++(decision.target == ReplayTarget::L1D ? l1d : l2);
        }
        EXPECT_EQ(l1d, std::min(retained, 4u));
        EXPECT_EQ(l2, retained > 4 ? retained - 4 : 0);
    }
}

TEST(TemporalReplayPlan, StableFilteringPreservesRawPositions)
{
    const std::vector<uint64_t> lines = {
        999, 10, 10, 20, 30, 40, 50, 60, 70, 80};
    std::vector<ReplayDecision> decisions;
    unsigned visibleCalls = 0;
    unsigned admitCalls = 0;
    const unsigned accepted = planReplay(lines, 999, 6, 4, 8,
        [&](const ReplayDecision &decision) {
            ++visibleCalls;
            return decision.line != 20;
        },
        [&](const ReplayDecision &) {
            ++admitCalls;
            return true;
        },
        [&](const ReplayDecision &decision) {
            decisions.push_back(decision);
        });
    ASSERT_EQ(decisions.size(), lines.size());
    EXPECT_EQ(accepted, 6);
    EXPECT_EQ(visibleCalls, 7);
    EXPECT_EQ(admitCalls, 6);

    EXPECT_EQ(decisions[0].disposition, ReplayDisposition::Trigger);
    EXPECT_EQ(decisions[1].originalPosition, 2);
    EXPECT_EQ(decisions[1].untriggeredPosition, 1);
    EXPECT_EQ(decisions[1].filteredPosition, 1);
    EXPECT_EQ(decisions[1].admissionPosition, 1);
    EXPECT_EQ(decisions[1].target, ReplayTarget::L1D);
    EXPECT_EQ(decisions[2].disposition, ReplayDisposition::Duplicate);
    EXPECT_EQ(decisions[2].untriggeredPosition, 2);
    EXPECT_EQ(decisions[2].filteredPosition, 0);
    EXPECT_EQ(decisions[3].disposition, ReplayDisposition::Filtered);
    EXPECT_EQ(decisions[3].originalPosition, 4);
    for (unsigned i = 4; i <= 8; ++i) {
        EXPECT_EQ(decisions[i].disposition, ReplayDisposition::Admitted);
        EXPECT_EQ(decisions[i].admissionPosition, i - 2);
        EXPECT_EQ(decisions[i].originalPosition, i + 1);
        EXPECT_EQ(decisions[i].target,
                  i <= 6 ? ReplayTarget::L1D : ReplayTarget::L2);
    }
    EXPECT_EQ(decisions[9].disposition, ReplayDisposition::NotChecked);
    EXPECT_EQ(decisions[9].originalPosition, 10);
}

TEST(TemporalReplayPlan, FilteredPrefixKeepsLateAdmissionsOnL1D)
{
    const std::vector<uint64_t> lines = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    std::vector<ReplayDecision> decisions;
    const unsigned accepted = planReplay(lines, 0, 12, 4, 8,
        [](const ReplayDecision &decision) {
            return decision.line > 8;
        },
        [](const ReplayDecision &) { return true; },
        [&](const ReplayDecision &decision) {
            decisions.push_back(decision);
        });
    EXPECT_EQ(accepted, 4);
    for (unsigned i = 0; i < 8; ++i)
        EXPECT_EQ(decisions[i].disposition, ReplayDisposition::Filtered);
    for (unsigned i = 8; i < 12; ++i) {
        EXPECT_EQ(decisions[i].disposition, ReplayDisposition::Admitted);
        EXPECT_EQ(decisions[i].originalPosition, i + 1);
        EXPECT_EQ(decisions[i].untriggeredPosition, i + 1);
        EXPECT_EQ(decisions[i].filteredPosition, i - 7);
        EXPECT_EQ(decisions[i].admissionPosition, i - 7);
        EXPECT_EQ(decisions[i].target, ReplayTarget::L1D);
    }
}

TEST(TemporalReplayPlan, LateFourEntriesRespectD2)
{
    const std::vector<uint64_t> lines = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    std::vector<ReplayDecision> decisions;
    unsigned visibleCalls = 0;
    const unsigned accepted = planReplay(lines, 0, 2, 4, 8,
        [&](const ReplayDecision &decision) {
            ++visibleCalls;
            return decision.line >= 9;
        },
        [](const ReplayDecision &) { return true; },
        [&](const ReplayDecision &decision) {
            decisions.push_back(decision);
        });
    EXPECT_EQ(accepted, 2);
    EXPECT_EQ(visibleCalls, 10);
    for (unsigned i = 0; i < 8; ++i)
        EXPECT_EQ(decisions[i].disposition, ReplayDisposition::Filtered);
    for (unsigned i = 8; i < 10; ++i) {
        EXPECT_EQ(decisions[i].disposition, ReplayDisposition::Admitted);
        EXPECT_EQ(decisions[i].originalPosition, i + 1);
        EXPECT_EQ(decisions[i].admissionPosition, i - 7);
        EXPECT_EQ(decisions[i].target, ReplayTarget::L1D);
    }
    for (unsigned i = 10; i < 12; ++i)
        EXPECT_EQ(decisions[i].disposition, ReplayDisposition::NotChecked);
}

TEST(TemporalReplayPlan, NonContiguousTwoFiveSevenNineTwelve)
{
    const std::vector<uint64_t> lines = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    const std::vector<uint64_t> retained = {2, 5, 7, 9, 12};
    std::vector<ReplayDecision> decisions;
    const unsigned accepted = planReplay(lines, 0, 12, 4, 8,
        [&](const ReplayDecision &decision) {
            return std::find(retained.begin(), retained.end(),
                             decision.line) != retained.end();
        },
        [](const ReplayDecision &) { return true; },
        [&](const ReplayDecision &decision) {
            decisions.push_back(decision);
        });
    EXPECT_EQ(accepted, retained.size());
    for (unsigned i = 0; i < decisions.size(); ++i) {
        const auto expected = std::find(retained.begin(), retained.end(),
                                        decisions[i].line);
        if (expected == retained.end()) {
            EXPECT_EQ(decisions[i].disposition,
                      ReplayDisposition::Filtered);
            continue;
        }
        const unsigned index = expected - retained.begin();
        EXPECT_EQ(decisions[i].disposition, ReplayDisposition::Admitted);
        EXPECT_EQ(decisions[i].originalPosition, i + 1);
        EXPECT_EQ(decisions[i].filteredPosition, index + 1);
        EXPECT_EQ(decisions[i].admissionPosition, index + 1);
        EXPECT_EQ(decisions[i].target, index < 4 ? ReplayTarget::L1D :
                                                    ReplayTarget::L2);
    }
}

TEST(TemporalReplayPlan, FourthRejectionLetsNextCandidateInheritL1D)
{
    const std::vector<uint64_t> lines = {1, 2, 3, 4, 5, 6, 7};
    std::vector<ReplayDecision> decisions;
    const unsigned accepted = planReplay(lines, 0, 5, 4, 8,
        [](const ReplayDecision &) { return true; },
        [](const ReplayDecision &decision) { return decision.line != 4; },
        [&](const ReplayDecision &decision) {
            decisions.push_back(decision);
        });
    EXPECT_EQ(accepted, 5);
    EXPECT_EQ(decisions[3].disposition, ReplayDisposition::Rejected);
    EXPECT_EQ(decisions[3].target, ReplayTarget::L1D);
    EXPECT_EQ(decisions[4].disposition, ReplayDisposition::Admitted);
    EXPECT_EQ(decisions[4].admissionPosition, 4);
    EXPECT_EQ(decisions[4].target, ReplayTarget::L1D);
    EXPECT_EQ(decisions[5].disposition, ReplayDisposition::Admitted);
    EXPECT_EQ(decisions[5].admissionPosition, 5);
    EXPECT_EQ(decisions[5].target, ReplayTarget::L2);
    EXPECT_EQ(decisions[6].disposition, ReplayDisposition::NotChecked);
}

TEST(TemporalReplayPlan, RejectionDoesNotConsumeDegree)
{
    const std::vector<uint64_t> lines = {1, 2, 3, 4, 5, 6, 7, 8};
    std::vector<ReplayDecision> decisions;
    const unsigned accepted = planReplay(lines, 0, 6, 4, 8,
        [](const ReplayDecision &) { return true; },
        [](const ReplayDecision &decision) { return decision.line != 1; },
        [&](const ReplayDecision &decision) {
            decisions.push_back(decision);
        });
    EXPECT_EQ(accepted, 6);
    EXPECT_EQ(decisions[0].disposition, ReplayDisposition::Rejected);
    EXPECT_EQ(decisions[0].admissionPosition, 0);
    EXPECT_EQ(decisions[0].target, ReplayTarget::L1D);
    for (unsigned i = 1; i <= 4; ++i) {
        EXPECT_EQ(decisions[i].disposition, ReplayDisposition::Admitted);
        EXPECT_EQ(decisions[i].admissionPosition, i);
        EXPECT_EQ(decisions[i].target, ReplayTarget::L1D);
    }
    for (unsigned i = 5; i <= 6; ++i) {
        EXPECT_EQ(decisions[i].disposition, ReplayDisposition::Admitted);
        EXPECT_EQ(decisions[i].admissionPosition, i);
        EXPECT_EQ(decisions[i].target, ReplayTarget::L2);
    }
    EXPECT_EQ(decisions[7].disposition, ReplayDisposition::NotChecked);
}

TEST(TemporalReplayPlan, LegacyTwelvePlusZeroRemainsL1D)
{
    const std::vector<uint64_t> lines = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    std::vector<ReplayDecision> decisions;
    const unsigned accepted = planReplay(lines, 0, 12, 12, 0,
        [](const ReplayDecision &) { return true; },
        [](const ReplayDecision &) { return true; },
        [&](const ReplayDecision &decision) {
            decisions.push_back(decision);
        });
    EXPECT_EQ(accepted, 12);
    for (const auto &decision : decisions) {
        EXPECT_EQ(decision.disposition, ReplayDisposition::Admitted);
        EXPECT_EQ(decision.target, ReplayTarget::L1D);
    }
}

TEST(TemporalQuery, SnapshotDynamicDegreeAndIssueProbe)
{
    auto engine = std::make_unique<Engine>();
    const auto record = learnRecord(*engine);
    const auto pc = hashPC(TestPC);
    mutateConfidence(*engine, pc, 0, [](Confidence &confidence) {
        confidence.issue = 32;
        confidence.dependent = true;
        confidence.usefulness = 24;
        confidence.timeliness = 40;
        confidence.sentEvidence = 4;
    });

    const auto metaBefore = tableAccessSum(*engine, 4);
    const auto confidenceBefore = tableAccessSum(*engine, 5);
    const auto queried = engine->query(TestPC, 0, record.trigger);
    ASSERT_TRUE(queried);
    EXPECT_EQ(queried->degree, 4);
    EXPECT_EQ(queried->confidence.issue, 32);
    EXPECT_TRUE(queried->confidence.dependent);
    EXPECT_EQ(queried->confidence.usefulness, 24);
    EXPECT_EQ(queried->confidence.timeliness, 40);
    EXPECT_EQ(queried->confidence.sentEvidence, 4);
    EXPECT_EQ(tableAccessSum(*engine, 4) - metaBefore, 1);
    EXPECT_EQ(tableAccessSum(*engine, 5) - confidenceBefore, 1);

    mutateConfidence(*engine, pc, 0, [](Confidence &confidence) {
        confidence.usefulness = 63;
        confidence.sentEvidence = 8;
    });
    EXPECT_EQ(queried->confidence.usefulness, 24);
    const auto recovered = engine->query(TestPC, 0, record.trigger);
    ASSERT_TRUE(recovered);
    EXPECT_EQ(recovered->degree, 12);
    EXPECT_EQ(recovered->confidence.usefulness, 63);
    EXPECT_EQ(recovered->confidence.sentEvidence, 8);

    mutateConfidence(*engine, pc, 0, [](Confidence &confidence) {
        confidence.issue = 31;
    });
    const auto blockedBefore = engine->counters.issueBlocked;
    const auto probesBefore = engine->counters.issueProbes;
    for (unsigned i = 0; i < 63; ++i)
        EXPECT_FALSE(engine->query(TestPC, 0, record.trigger));
    EXPECT_EQ(engine->counters.issueBlocked - blockedBefore, 63);
    EXPECT_EQ(engine->counters.issueProbes - probesBefore, 0);
    const auto probe = engine->query(TestPC, 0, record.trigger);
    ASSERT_TRUE(probe);
    EXPECT_EQ(probe->degree, 1);
    EXPECT_EQ(probe->confidence.issue, 31);
    EXPECT_EQ(engine->counters.issueBlocked - blockedBefore, 63);
    EXPECT_EQ(engine->counters.issueProbes - probesBefore, 1);

    mutateConfidence(*engine, pc, 0, [](Confidence &confidence) {
        confidence.issue = 32;
    });
    const auto issueRecovered = engine->query(TestPC, 0, record.trigger);
    ASSERT_TRUE(issueRecovered);
    EXPECT_EQ(issueRecovered->degree, 12);
}

TEST(TemporalBilling, RoundedChargesMatchSuccessfulAdmissions)
{
    struct ChargeCase
    {
        unsigned count;
        unsigned issue;
        unsigned meta;
    };
    for (const auto &test : {ChargeCase{0, 0, 0}, ChargeCase{1, 1, 1},
                             ChargeCase{2, 1, 1}, ChargeCase{4, 1, 2},
                             ChargeCase{8, 2, 4}, ChargeCase{12, 3, 5}}) {
        EXPECT_EQ(issueCharge(test.count), test.issue);
        EXPECT_EQ(metaCharge(test.count), test.meta);
    }

    auto engine = std::make_unique<Engine>();
    engine->mark(TestPC, 0, 1);
    const auto pc = hashPC(TestPC);
    mutateConfidence(*engine, pc, 0, [](Confidence &confidence) {
        confidence.issue = 63;
        confidence.meta = 63;
    });
    engine->issued(TestPC, 0, 4);
    auto confidence = engine->confidenceForHash(pc, 0, false);
    ASSERT_TRUE(confidence);
    EXPECT_EQ(confidence->issue, 62);
    EXPECT_EQ(confidence->meta, 61);
    engine->issued(TestPC, 0, 12);
    confidence = engine->confidenceForHash(pc, 0, false);
    ASSERT_TRUE(confidence);
    EXPECT_EQ(confidence->issue, 59);
    EXPECT_EQ(confidence->meta, 56);
    mutateConfidence(*engine, pc, 0, [](Confidence &confidence) {
        confidence.issue = 1;
        confidence.meta = 2;
    });
    engine->issued(TestPC, 0, 1);
    confidence = engine->confidenceForHash(pc, 0, false);
    ASSERT_TRUE(confidence);
    EXPECT_EQ(confidence->issue, 0);
    EXPECT_EQ(confidence->meta, 1);
}

TEST(TemporalRecovery, BaseProbeScoreIsThirtyTwentyNineThirty)
{
    auto engine = std::make_unique<Engine>();
    const auto record = learnRecord(*engine);
    const auto pc = hashPC(TestPC);
    mutateConfidence(*engine, pc, 0, [](Confidence &confidence) {
        confidence.issue = 30;
    });

    const auto blockedBefore = engine->counters.issueBlocked;
    const auto probesBefore = engine->counters.issueProbes;
    for (unsigned i = 0; i < 63; ++i)
        EXPECT_FALSE(engine->query(TestPC, 0, record.trigger));
    const auto probe = engine->query(TestPC, 0, record.trigger);
    ASSERT_TRUE(probe);
    EXPECT_EQ(probe->degree, 1);
    EXPECT_EQ(probe->confidence.issue, 30);
    EXPECT_EQ(engine->counters.issueBlocked - blockedBefore, 63);
    EXPECT_EQ(engine->counters.issueProbes - probesBefore, 1);

    auto confidence = engine->confidenceForHash(pc, 0, false);
    ASSERT_TRUE(confidence);
    EXPECT_EQ(confidence->issue, 30);
    engine->issued(TestPC, 0, 1);
    confidence = engine->confidenceForHash(pc, 0, false);
    ASSERT_TRUE(confidence);
    EXPECT_EQ(confidence->issue, 29);
    engine->useful(TestPC, 0, false);
    confidence = engine->confidenceForHash(pc, 0, false);
    ASSERT_TRUE(confidence);
    EXPECT_EQ(confidence->issue, 30);
}

TEST(TemporalRecovery, ProbeBonusUsesOneConfidenceWriteAndRestoresToThirtyTwo)
{
    auto engine = std::make_unique<Engine>();
    const auto record = learnRecord(*engine);
    const auto pc = hashPC(TestPC);
    mutateConfidence(*engine, pc, 0, [](Confidence &confidence) {
        confidence.issue = 30;
    });

    std::optional<Replay> probe;
    for (unsigned i = 0; i < 64 && !probe; ++i) {
        auto replay = engine->query(TestPC, 0, record.trigger);
        if (replay && replay->gate == ReplayGate::IssueProbe)
            probe = replay;
    }
    ASSERT_TRUE(probe);
    ASSERT_TRUE(probe->confidenceRef.valid);

    const auto charge = engine->chargeAccepted(TestPC, 0, 1);
    ASSERT_TRUE(charge);
    EXPECT_EQ(charge->after.issue, 29);
    const auto accesses = tableAccessSum(*engine, 5);
    const auto first = engine->useful(TestPC, 0, false, true,
                                      probe->confidenceRef);
    EXPECT_EQ(tableAccessSum(*engine, 5), accesses + 1);
    EXPECT_TRUE(first.identityMatch);
    EXPECT_TRUE(first.bonusApplied);
    EXPECT_FALSE(first.recovered);
    EXPECT_EQ(first.after.issue, 31);

    const auto recharge = engine->chargeAccepted(TestPC, 0, 1);
    ASSERT_TRUE(recharge);
    EXPECT_EQ(recharge->after.issue, 30);
    const auto second = engine->useful(TestPC, 0, false, true,
                                       probe->confidenceRef);
    EXPECT_TRUE(second.identityMatch);
    EXPECT_TRUE(second.bonusApplied);
    EXPECT_TRUE(second.recovered);
    EXPECT_EQ(second.after.issue, 32);

    const auto beyond = engine->useful(TestPC, 0, false, true,
                                       probe->confidenceRef);
    EXPECT_FALSE(beyond.bonusApplied);
    EXPECT_EQ(beyond.after.issue, 33);
}

TEST(TemporalRecovery, ProbeBonusBoundariesAndReinsertedSamePc)
{
    auto engine = std::make_unique<Engine>();
    engine->mark(TestPC, 0, 1);
    const auto pc = hashPC(TestPC);
    const struct Boundary
    {
        uint8_t before;
        uint8_t after;
        bool bonus;
    } boundaries[] = {{0, 2, true}, {1, 3, true}, {31, 32, false},
                      {32, 33, false}, {63, 63, false}};
    for (const auto &boundary : boundaries) {
        mutateConfidence(*engine, pc, 0, [&](Confidence &confidence) {
            confidence.issue = boundary.before;
            confidence.meta = boundary.before;
        });
        const auto ref = confidenceRefForHash(*engine, pc, 0);
        ASSERT_TRUE(ref.valid);
        const auto update = engine->useful(TestPC, 0, false, true, ref);
        EXPECT_TRUE(update.identityMatch);
        EXPECT_EQ(update.after.issue, boundary.after);
        EXPECT_EQ(update.bonusApplied, boundary.bonus);
    }

    mutateConfidence(*engine, pc, 0, [](Confidence &confidence) {
        confidence.issue = 30;
        confidence.meta = 30;
    });
    const auto ref = confidenceRefForHash(*engine, pc, 0);
    const auto late = engine->useful(TestPC, 0, true, true, ref);
    EXPECT_FALSE(late.bonusApplied);
    EXPECT_EQ(late.after.issue, 31);
    EXPECT_EQ(late.after.meta, 30);

    const auto pcs = sameConfidenceSetPCs(0, 5);
    Engine replaced;
    for (unsigned i = 0; i < 4; ++i)
        replaced.issued(pcs[i], 0, 1);
    const auto oldRef = confidenceRefForHash(replaced, hashPC(pcs[0]), 0);
    ASSERT_TRUE(oldRef.valid);
    replaced.visitTables([&](unsigned, auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, Confidence>)
            table.data[0][oldRef.way].valid = false;
    });
    replaced.issued(pcs[4], 0, 1);
    replaced.issued(pcs[0], 0, 1);
    const auto newRef = confidenceRefForHash(replaced, hashPC(pcs[0]), 0);
    ASSERT_TRUE(newRef.valid);
    EXPECT_NE(newRef.generation, oldRef.generation);
    const auto stale = replaced.useful(pcs[0], 0, false, true, oldRef);
    EXPECT_FALSE(stale.identityMatch);
    EXPECT_FALSE(stale.bonusApplied);
    EXPECT_EQ(stale.after.issue, 32);
}

TEST(TemporalRecovery, ConfidenceWrapInvalidatesOldPhysicalSlotIdentity)
{
    constexpr unsigned set = 0;
    const auto pcs = sameConfidenceSetPCs(set, 5);
    Engine engine;
    std::array<ConfidenceRef, 4> refs;
    for (unsigned i = 0; i < refs.size(); ++i) {
        engine.issued(pcs[i], 0, 1);
        refs[i] = confidenceRefForHash(engine, hashPC(pcs[i]), 0);
        ASSERT_TRUE(refs[i].valid);
    }
    engine.visitTables([&](unsigned, auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, Confidence>)
            for (auto &entry : table.data[set])
                entry.generation = 0xffff;
    });

    std::vector<std::pair<unsigned, unsigned>> invalidations;
    engine.setConfidenceInvalidationHandler([&](unsigned wrappedSet,
                                                unsigned way) {
        invalidations.emplace_back(wrappedSet, way);
    });
    engine.issued(pcs[4], 0, 1);
    ASSERT_EQ(invalidations.size(), 1U);
    const auto wrappedSet = invalidations.front().first;
    const auto way = invalidations.front().second;
    EXPECT_EQ(wrappedSet, set);
    EXPECT_EQ(engine.counters.confidenceGenerationWraps, 1U);

    unsigned oldIndex = 0;
    while (oldIndex < refs.size() && refs[oldIndex].way != way)
        ++oldIndex;
    ASSERT_LT(oldIndex, refs.size());
    EXPECT_NE(hashPC(pcs[oldIndex]), hashPC(pcs[4]));
    auto oldRef = refs[oldIndex];
    oldRef.generation = 0xffff;
    EXPECT_TRUE(oldRef.matchesPhysical(hashPC(pcs[oldIndex]), set, way));
    EXPECT_TRUE(invalidateConfidenceRef(oldRef, hashPC(pcs[oldIndex]), set,
                                        way));
    EXPECT_FALSE(oldRef.valid);

    std::optional<Confidence> installed;
    engine.visitTables([&](unsigned, auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, Confidence>)
            installed = table.data[set][way];
    });
    ASSERT_TRUE(installed);
    EXPECT_EQ(installed->generation, 0);
    EXPECT_EQ(installed->pcTag, indexTag<Engine::CONF_SETS>(hashPC(pcs[4])));
}

TEST(TemporalRecovery, DemandReadAndChargeGuards)
{
    EXPECT_FALSE(recoveryTimelyRead(true, false, true, true));
    EXPECT_TRUE(recoveryTimelyRead(true, true, true, true));
    EXPECT_FALSE(recoveryTimelyRead(true, true, false, true));
    EXPECT_FALSE(recoveryTimelyRead(true, true, true, false));

    EXPECT_TRUE(probeBonusEligible(true, true, true, true, true));
    EXPECT_FALSE(probeBonusEligible(false, true, true, true, true));
    EXPECT_FALSE(probeBonusEligible(true, false, true, true, true));
    EXPECT_FALSE(probeBonusEligible(true, true, false, true, true));
    EXPECT_FALSE(probeBonusEligible(true, true, true, false, true));
    EXPECT_FALSE(probeBonusEligible(true, true, true, true, false));

    Engine engine;
    engine.mark(TestPC, 0, 1);
    const auto accesses = tableAccessSum(engine, 5);
    EXPECT_FALSE(engine.chargeAccepted(TestPC, 0, 0));
    EXPECT_EQ(tableAccessSum(engine, 5), accesses);
    const auto charged = engine.chargeAccepted(TestPC, 0, 1);
    ASSERT_TRUE(charged);
    EXPECT_EQ(tableAccessSum(engine, 5), accesses + 1);
    EXPECT_EQ(charged->before.issue, 32);
    EXPECT_EQ(charged->after.issue, 31);
}

TEST(TemporalConfidence, DependenceIsStickyPerEntryAndContextSpecific)
{
    auto engine = std::make_unique<Engine>();
    engine->mark(TestPC, 0, 1);
    engine->mark(TestPC + 2, 0, 2);
    const auto a = engine->confidenceForHash(hashPC(TestPC), 0, false);
    const auto b = engine->confidenceForHash(hashPC(TestPC + 2), 0, false);
    ASSERT_TRUE(a);
    ASSERT_TRUE(b);
    EXPECT_TRUE(a->dependent);
    EXPECT_TRUE(b->dependent);
    EXPECT_FALSE(engine->confidenceForHash(hashPC(TestPC), 1, false));
    engine->visitTables([](unsigned index, auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, IndexedPCEntry>)
            if (index == 0)
                for (auto &set : table.data)
                    for (auto &entry : set)
                        entry = {};
    });
    EXPECT_EQ(engine->roles(TestPC, 0), 0);
    EXPECT_TRUE(engine->confidenceForHash(hashPC(TestPC), 0, false)->dependent);
    engine->outcome(hashPC(TestPC), 1, OutcomeState::Send);
    EXPECT_FALSE(engine->confidenceForHash(hashPC(TestPC), 1, false)->dependent);
}

TEST(TemporalConfidence, NewEntryResetsScoresWithoutChangingLegacyCredits)
{
    auto engine = std::make_unique<Engine>();
    const auto pc = hashPC(TestPC);
    engine->mark(TestPC, 0, 2);
    engine->outcome(pc, 0, OutcomeState::Send);
    engine->outcome(pc, 0, OutcomeState::Useful | OutcomeState::Timely);
    const auto c = engine->confidenceForHash(pc, 0, false);
    ASSERT_TRUE(c);
    EXPECT_EQ(c->usefulness, 33);
    EXPECT_EQ(c->timeliness, 33);
    EXPECT_EQ(c->sentEvidence, 1);
    EXPECT_EQ(c->issue, 32);
    EXPECT_EQ(c->meta, 32);
    engine->visitTables([](unsigned index, auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, Confidence>)
            if (index == 5)
                for (auto &set : table.data)
                    for (auto &entry : set)
                        entry = {};
    });
    engine->outcome(pc, 0, OutcomeState::Send);
    const auto reset = engine->confidenceForHash(pc, 0, false);
    ASSERT_TRUE(reset);
    EXPECT_TRUE(reset->dependent); // Still in the bounded role table.
    EXPECT_EQ(reset->usefulness, 31);
    EXPECT_EQ(reset->sentEvidence, 1);
}

TEST(TemporalConfidence, EffectScoresSaturateAndDoNotGateTraining)
{
    auto engine = std::make_unique<Engine>();
    for (unsigned i = 0; i < 100; ++i)
        engine->outcome(hashPC(TestPC), 0, OutcomeState::Send);
    auto c = engine->confidenceForHash(hashPC(TestPC), 0, false);
    ASSERT_TRUE(c);
    EXPECT_EQ(c->usefulness, 0);
    EXPECT_EQ(c->timeliness, 0);
    EXPECT_EQ(c->sentEvidence, 15);
    for (unsigned i = 0; i < 100; ++i)
        engine->outcome(hashPC(TestPC), 0,
                        OutcomeState::Useful | OutcomeState::Timely);
    c = engine->confidenceForHash(hashPC(TestPC), 0, false);
    EXPECT_EQ(c->usefulness, 63);
    EXPECT_EQ(c->timeliness, 63);
    EXPECT_EQ(c->issue, 32);
    EXPECT_EQ(c->meta, 32);
    EXPECT_TRUE(learnRecord(*engine).reference.bits != 0xffffffff);
}

TEST(TemporalHash, ZeroHashIsAValidStoredTriggerIdentity)
{
    constexpr uint64_t pc = (1ULL << 23) + 2;
    ASSERT_EQ(hashPC(pc), 0);
    auto engine = std::make_unique<Engine>();
    engine->mark(pc, 0, 1);
    bool replayed = false;
    for (unsigned i = 0; i < 2048; ++i) {
        const auto replay = engine->observe(pc, 0, i % 16);
        if (replay) {
            EXPECT_EQ(replay->pc, 0);
            replayed = true;
        }
    }
    EXPECT_TRUE(replayed);
    ASSERT_TRUE(engine->confidenceForHash(0, 0, false));
    EXPECT_TRUE(engine->confidenceForHash(0, 0, false)->dependent);
}

TEST(TemporalTraining, BypassUsesFeedbackAndKeepsUnmarkedFallback)
{
    auto engine = std::make_unique<Engine>();
    for (unsigned i = 0; i < 4096; ++i)
        engine->observe(TestPC, 0, i % 128);
    EXPECT_EQ(engine->counters.bypassPairs, 0);
    for (unsigned i = 0; i < 32; ++i)
        engine->outcome(hashPC(TestPC), 0,
            OutcomeState::Send | OutcomeState::Useful | OutcomeState::Timely);
    const auto before = engine->counters.bypassPairs;
    for (unsigned i = 0; i < 4096; ++i)
        engine->observe(TestPC, 0, i % 128);
    EXPECT_GT(engine->counters.bypassPairs, before);
    const auto installed = engine->counters.records;
    for (unsigned i = 0; i < 4096; ++i)
        engine->observe(TestPC + 2, 0, 100000 + i % 128);
    EXPECT_GT(engine->counters.records, installed);
    EXPECT_EQ(engine->samplerSets(), Engine::SAMPLER_SETS);
    EXPECT_EQ(engine->roles(TestPC + 2, 0), 0);
}

TEST(TemporalTraining, LateHistoryAndOtherContextsKeepSamplerValidation)
{
    auto engine = std::make_unique<Engine>();
    engine->mark(TestPC, 0, 3);
    for (unsigned i = 0; i < 64; ++i)
        engine->outcome(hashPC(TestPC), 0,
            OutcomeState::Send | OutcomeState::Useful);
    for (unsigned i = 0; i < 4096; ++i)
        engine->observe(TestPC, 0, i % 128);
    EXPECT_EQ(engine->counters.bypassPairs, 0);
    EXPECT_GT(engine->counters.samplerWrites, 0);
    for (unsigned i = 0; i < 64; ++i)
        engine->outcome(hashPC(TestPC), 0,
            OutcomeState::Send | OutcomeState::Useful | OutcomeState::Timely);
    const auto before = engine->counters.bypassPairs;
    for (unsigned i = 0; i < 4096; ++i)
        engine->observe(TestPC, 1, i % 128);
    EXPECT_EQ(engine->counters.bypassPairs, before);
    for (unsigned i = 0; i < 4096; ++i)
        engine->observe(TestPC, 0, i % 128);
    EXPECT_GT(engine->counters.bypassPairs, before);
}

TEST(TemporalTraining, SaturatedPairKeepsRecorderInputWithoutRewritingSample)
{
    for (unsigned length = 9; length <= 16; ++length) {
        auto engine = std::make_unique<Engine>(length);
        for (unsigned i = 0; i < 32; ++i)
            engine->observe(TestPC, 0, 77);
        EXPECT_EQ(engine->counters.filterHits, 31);
        EXPECT_EQ(engine->counters.pairs, 30);
        EXPECT_EQ(engine->counters.samplerWrites, 8);
        EXPECT_EQ(engine->counters.samplerWriteSkips, 23);
        EXPECT_EQ(engine->counters.bypassPairs, 0);
        engine->visitTables([](unsigned index, const auto &table) {
            using Entry = std::decay_t<decltype(table.data[0][0])>;
            for (const auto &set : table.data) {
                for (const auto &entry : set) {
                    if (!entryValid(entry))
                        continue;
                    if constexpr (std::is_same_v<Entry, Sample>) {
                        EXPECT_EQ(entry.baseTag,
                                  indexTag<Engine::SAMPLER_SETS>(77));
                        EXPECT_EQ(entry.target, 77);
                        EXPECT_EQ(entry.matches, 7);
                    } else if constexpr (std::is_same_v<Entry, Filter>) {
                        EXPECT_EQ(entry.count, 31);
                        EXPECT_EQ(entry.last, 77);
                    } else if constexpr (std::is_same_v<Entry, Recorder>) {
                        if (index == 3) {
                            EXPECT_EQ(entry.trigger, 77);
                            EXPECT_EQ(entry.lines,
                                      (std::vector<uint64_t>{77}));
                        }
                    }
                }
            }
        });
    }
}

TEST(TemporalTraining, ChangedRolesAndTargetsStillUpdateSaturatedSample)
{
    auto engine = std::make_unique<Engine>();
    for (unsigned i = 0; i < 32; ++i)
        engine->observe(TestPC, 0, 77);
    const auto writes = engine->counters.samplerWrites;
    const auto skips = engine->counters.samplerWriteSkips;
    engine->mark(TestPC, 0, 1);
    engine->observe(TestPC, 0, 77);
    EXPECT_EQ(engine->counters.samplerWrites, writes + 1);
    EXPECT_EQ(engine->counters.samplerWriteSkips, skips);
    engine->observe(TestPC, 0, 77);
    EXPECT_EQ(engine->counters.samplerWriteSkips, skips + 1);
    engine->observe(TestPC, 0, 78);
    EXPECT_EQ(engine->counters.samplerWrites, writes + 2);
    engine->visitTables([](unsigned, const auto &table) {
        using Entry = std::decay_t<decltype(table.data[0][0])>;
        if constexpr (std::is_same_v<Entry, Sample>) {
            for (unsigned set = 0; set < table.data.size(); ++set) {
                for (const auto &entry : table.data[set]) {
                    if (entry.valid &&
                        restoreIndexTag<Engine::SAMPLER_SETS>(
                            entry.baseTag, set) == 77)
                    {
                        EXPECT_EQ(entry.target, 78);
                        EXPECT_EQ(entry.matches, 6);
                        EXPECT_EQ(entry.roles, 1);
                    }
                }
            }
        }
    });
}

TEST(TemporalTraining, SaturatedHistoryDoesNotSuppressOtherContextTraining)
{
    auto engine = std::make_unique<Engine>();
    for (unsigned i = 0; i < 32; ++i)
        engine->observe(TestPC, 0, 77);
    const auto writes = engine->counters.samplerWrites;
    const auto skips = engine->counters.samplerWriteSkips;
    engine->observe(TestPC, 1, 77);
    engine->observe(TestPC, 1, 77);
    EXPECT_EQ(engine->counters.samplerWrites, writes + 1);
    EXPECT_EQ(engine->counters.samplerWriteSkips, skips);
    for (unsigned i = 0; i < 2048; ++i)
        engine->observe(TestPC, 1, 1000 + i % 16);
    EXPECT_TRUE(engine->peek(TestPC, 1, 1000));
    EXPECT_EQ(engine->roles(TestPC, 1), 0);
}

TEST(TemporalConfidence, ConflictsRecreateOnlyTheMatchingPcAndContext)
{
    auto engine = std::make_unique<Engine>();
    std::vector<uint64_t> collisions{TestPC};
    const auto set = Engine::confidenceSet(hashPC(TestPC));
    for (uint64_t pc = TestPC + 2; collisions.size() <= Engine::CONF_WAYS;
         pc += 2) {
        if (Engine::confidenceSet(hashPC(pc)) == set)
            collisions.push_back(pc);
    }
    engine->mark(TestPC, 0, 3);
    for (unsigned i = 0; i < 64; ++i)
        engine->outcome(hashPC(TestPC), 0,
            OutcomeState::Send | OutcomeState::Useful | OutcomeState::Timely);
    for (unsigned i = 1; i < collisions.size(); ++i)
        engine->outcome(hashPC(collisions[i]), 1, OutcomeState::Send);
    EXPECT_FALSE(engine->confidenceForHash(hashPC(TestPC), 0, false));
    const auto other = engine->confidenceForHash(hashPC(collisions.back()),
                                                1, false);
    ASSERT_TRUE(other);
    EXPECT_FALSE(other->dependent);
    EXPECT_EQ(other->usefulness, 31);
    engine->outcome(hashPC(TestPC), 0, OutcomeState::Send);
    const auto reset = engine->confidenceForHash(hashPC(TestPC), 0, false);
    ASSERT_TRUE(reset);
    EXPECT_TRUE(reset->dependent);
    EXPECT_EQ(reset->usefulness, 31);
    EXPECT_EQ(reset->sentEvidence, 1);
    EXPECT_FALSE(engine->confidenceForHash(hashPC(TestPC), 1, false));
}

TEST(LldpAddressKeys, RecoversEveryByteOffsetWithAndWithoutPcSalt)
{
    constexpr uint64_t Limit = (1ULL << 56) - 1;
    for (uint64_t high : std::array<uint64_t, 6>{
             0, 1, 2, 1ULL << 40, Limit - 1, Limit})
    {
        for (unsigned low = 0; low < 256; ++low) {
            const uint64_t address = (high << 8) | low;
            for (uint64_t salt : std::array<uint64_t, 6>{
                     0, 1, 63, 255, 0x123456789abcdef0ULL, UINT64_MAX})
            {
                const unsigned set = gem5::lldp::addressSet<256>(address ^ salt);
                ASSERT_EQ(gem5::lldp::restoreAddressTag<256>(
                    gem5::lldp::addressTag<256>(address), set, salt), address);
            }
        }
    }
}

TEST(LldpAddressKeys, PreservesFullByteAddressAtSmallerSetCounts)
{
    uint64_t random = 0x342cc03;
    for (unsigned i = 0; i < 100000; ++i) {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        const auto salt = random ^ (random >> 19);
        const auto set64 = gem5::lldp::addressSet<64>(random ^ salt);
        const auto set128 = gem5::lldp::addressSet<128>(random ^ salt);
        const auto set256 = gem5::lldp::addressSet<256>(random ^ salt);
        ASSERT_EQ(gem5::lldp::restoreAddressTag<64>(
            gem5::lldp::addressTag<64>(random), set64, salt), random);
        ASSERT_EQ(gem5::lldp::restoreAddressTag<128>(
            gem5::lldp::addressTag<128>(random), set128, salt), random);
        ASSERT_EQ(gem5::lldp::restoreAddressTag<256>(
            gem5::lldp::addressTag<256>(random), set256, salt), random);
    }
}

TEST(LldpProducerValues, RejectsOldWritesAcrossAllReusedSlots)
{
    using namespace gem5::lldp;
    const auto index = Chain::start(0x1002);
    auto chain = index.extendRegister("sh1add", index, {});
    constexpr unsigned depth = 120;
    ProducerValues values(depth);
    for (unsigned i = 0; i < depth; ++i) {
        values.allocate(i, i + 1);
        values.write(i, i + 1, i);
    }
    for (unsigned i = 0; i < depth; ++i) {
        chain.producerLq = i;
        chain.producerSeq = i + 1;
        ASSERT_EQ(values.infer(chain, 1024 + 2 * i, 0), 1024);
        values.allocate(i + depth, i + depth + 1);
        values.write(i + depth, i + depth + 1, i + 1);
        values.write(i, i + 1, 0);
        EXPECT_FALSE(values.infer(chain, 1024 + 2 * i, 0));
        chain.producerLq += depth;
        chain.producerSeq += depth;
        EXPECT_EQ(values.infer(chain, 1026 + 2 * i, 0), 1024);
    }
}

TEST(LldpReplayDescriptor, PreservesEligibilityLengthAndOperationSnapshots)
{
    using namespace gem5::lldp;
    const std::array<uint32_t, 9> lengths = {
        0, 1, 2, 3, 4, 7, 255, UINT32_MAX - 1, UINT32_MAX};
    for (const auto length : lengths) {
        for (unsigned flags = 0; flags < 16; ++flags) {
            for (uint32_t dual : {0U, 1U, 2U, UINT32_MAX}) {
                Chain chain = Chain::start(0x1002);
                chain.length = length;
                chain.valid = flags & 1;
                chain.replayable = flags & 2;
                chain.producerFloating = flags & 4;
                chain.producerSeq = (flags & 8) ? UINT64_MAX : 0;
                chain.dualSrcRegisterOps = dual;
                chain.ops[0] = decodeOperation("addi", -2048);
                chain.ops[1] = decodeOperation("sraiw", 31);
                ReplayDescriptor descriptor(chain);
                EXPECT_EQ(descriptor.trainable(), chain.trainable());
                EXPECT_EQ(descriptor.observedLength, length);
                EXPECT_EQ(descriptor.producerFloating,
                          chain.producerFloating);
                for (unsigned i = 0; i < 2; ++i) {
                    EXPECT_EQ(descriptor.ops[i].op, chain.ops[i].op);
                    EXPECT_EQ(descriptor.ops[i].word, chain.ops[i].word);
                    EXPECT_EQ(descriptor.ops[i].replayable,
                              chain.ops[i].replayable);
                    EXPECT_EQ(descriptor.observedImmediates[i],
                              chain.ops[i].imm);
                }
                EXPECT_EQ(descriptor.replayLength,
                          chain.trainable() ? length : 0);
                chain.ops[0].imm = 123;
                chain.producerPC = 0;
                EXPECT_EQ(descriptor.ops[0].imm, -2048);
            }
        }
    }
}

TEST(LldpReplayDescriptor, ReplaysIdenticalSignedAndWordOperations)
{
    using namespace gem5::lldp;
    const std::array<const char *, 10> names = {
        "addi", "addiw", "slli", "slliw", "srli", "srliw", "srai",
        "sraiw", "andi", "xori"};
    for (const auto name : names) {
        for (int64_t imm : {-2048, -1, 0, 1, 31, 32, 63, 2047}) {
            auto chain = Chain::start(0x1002).extend(decodeOperation(name, imm));
            const ReplayDescriptor descriptor(chain);
            ASSERT_TRUE(descriptor.trainable());
            for (uint64_t input : {0ULL, 1ULL, 0x7fffffffULL, 0x80000000ULL,
                                   0xffffffffffffffffULL})
            {
                auto expected = input;
                auto actual = input;
                for (unsigned i = 0; i + 1 < chain.length; ++i)
                    ASSERT_TRUE(apply(chain.ops[i], expected));
                for (unsigned i = 0; i + 1 < descriptor.replayLength; ++i)
                    ASSERT_TRUE(apply(descriptor.ops[i], actual));
                EXPECT_EQ(actual, expected);
            }
        }
    }
    ReplayDescriptor empty;
    EXPECT_FALSE(empty.trainable());
}

TEST(LldpLoadDescriptor, ImmediatePartsPreserveNegativeFloorAndBoundaries)
{
    using namespace gem5::lldp;
    for (int64_t immediate = -4096; immediate <= 4096; ++immediate) {
        const auto line = immediate >= 0 ? immediate / 64 :
            -(((-immediate + 63) / 64));
        EXPECT_EQ(immediateLine(immediate), line);
        EXPECT_EQ(immediateOffset(immediate), uint64_t(immediate) & 63);
        EXPECT_EQ(immediateLine(immediate) * 64 +
                  immediateOffset(immediate), immediate);
    }
    EXPECT_EQ(immediateLine(INT64_MIN), INT64_MIN / 64);
    EXPECT_EQ(immediateOffset(INT64_MIN), 0);
    EXPECT_EQ(immediateLine(INT64_MAX), INT64_MAX / 64);
    EXPECT_EQ(immediateOffset(INT64_MAX), 63);
}

TEST(LldpReplayOperation, ExhaustiveSignedPayloadAndReplay)
{
    using namespace gem5::lldp;
    const std::array<const char *, 21> names = {
        "addi", "addiw", "slli", "slliw", "srli", "srliw", "srai",
        "sraiw", "andi", "ori", "xori", "c_addi", "c_addiw", "c_slli",
        "c_srli", "c_srai", "c_andi", "c_addi4spn", "c_addi16sp",
        "addi4spn", "addi16sp"};
    for (const auto name : names) {
        for (int64_t imm = -2048; imm <= 2047; ++imm) {
            const auto original = decodeOperation(name, imm);
            auto chain = Chain::start(0x1002).extend(original);
            const ReplayDescriptor descriptor(chain);
            ASSERT_TRUE(descriptor.trainable());
            ASSERT_EQ(descriptor.ops[0].imm, imm);
            ASSERT_EQ(descriptor.observedImmediates[0], imm);
            for (uint64_t input : {0ULL, 1ULL, 0x7fffffffULL, 0x80000000ULL,
                    0x8000000000000000ULL, 0xffffffffffffffffULL}) {
                auto expected = input;
                auto actual = input;
                ASSERT_TRUE(apply(original, expected));
                ASSERT_TRUE(apply(descriptor.ops[0], actual));
                ASSERT_EQ(actual, expected);
            }
        }
    }
}

TEST(LldpReplayOperation, RejectsActiveOutOfDomainWithoutInvalidReplay)
{
    using namespace gem5::lldp;
    for (int64_t imm : {INT64_MIN, int64_t(-2049), int64_t(2048), INT64_MAX}) {
        auto chain = Chain::start(2).extend(decodeOperation("addi", imm));
        EXPECT_FALSE(ReplayDescriptor::canEncode(chain));
        const ReplayDescriptor descriptor(chain);
        EXPECT_FALSE(descriptor.trainable());
        EXPECT_EQ(descriptor.observedImmediates[0], imm);
        chain = chain.extendDependencyOnly(SourceForm::DualRegister);
        EXPECT_TRUE(ReplayDescriptor::canEncode(chain));
        const ReplayDescriptor dependency(chain);
        EXPECT_FALSE(dependency.trainable());
        EXPECT_EQ(dependency.observedImmediates[0], imm);
    }
}

TEST(LldpReplayOperation, PreservesUnsupportedAndUnusedObservations)
{
    using namespace gem5::lldp;
    for (const auto name : {"lui", "c_lui", "mul", "sub", "slli_uw"}) {
        auto chain = Chain::start(2).extend(decodeOperation(name, INT64_MIN));
        EXPECT_TRUE(ReplayDescriptor::canEncode(chain));
        const ReplayDescriptor descriptor(chain);
        EXPECT_FALSE(descriptor.trainable());
        EXPECT_EQ(descriptor.ops[0].op, chain.ops[0].op);
        EXPECT_EQ(descriptor.ops[0].word, chain.ops[0].word);
        EXPECT_EQ(descriptor.ops[0].replayable, chain.ops[0].replayable);
        EXPECT_EQ(descriptor.observedImmediates[0], INT64_MIN);
        chain.ops[0].imm = 42;
        EXPECT_EQ(descriptor.observedImmediates[0], INT64_MIN);
    }
    auto direct = Chain::start(2);
    direct.ops[0] = decodeOperation("addi", INT64_MAX);
    EXPECT_TRUE(ReplayDescriptor::canEncode(direct));
    EXPECT_TRUE(ReplayDescriptor(direct).trainable());
}

TEST(TemporalConfidence, SeparateNearbyGapLoadsAndKeepFeedbackLocal)
{
    Engine engine;
    const std::array<uint64_t, 9> pcs = {
        0x12ec0, 0x12ec8, 0x12ed4, 0x12ee2, 0x12ee4, 0x12ee6, 0x12ef8,
        0x12f4e, 0x26c8}; // Same set or same tag as the first load.
    const std::array<unsigned, 9> sets = {46, 42, 36, 63, 60, 61, 50, 46, 26};
    for (unsigned i = 0; i < pcs.size(); ++i) {
        const auto hash = hashPC(pcs[i]);
        if (i < 7) {
            ASSERT_EQ(placementPC(hash) & (Engine::CONF_SETS - 1), 10);
        }
        EXPECT_EQ(Engine::confidenceSet(hash), sets[i]);
        engine.mark(pcs[i], 0, 1);
        engine.issued(pcs[i], 0, 1);
    }
    engine.useful(pcs[0], 0);
    for (unsigned i = 0; i < pcs.size(); ++i) {
        const auto hash = hashPC(pcs[i]);
        const auto entry = engine.confidenceForHash(hash, 0);
        ASSERT_TRUE(entry);
        EXPECT_EQ(entry->issue, i == 0 ? 32 : 31);
        EXPECT_FALSE(engine.confidenceForHash(hash, 1));
    }
}

TEST(TemporalAccuracy, G0ThresholdAndRecovery)
{
    constexpr unsigned window = 1000;
    constexpr unsigned threshold = 800;
    constexpr uint64_t backoff = 100000;
    AccuracyMonitor monitor(true, window, threshold, backoff);
    for (unsigned i = 0; i < window; ++i) {
        const auto result = monitor.observe(i, i >= 799);
        EXPECT_EQ(result, i + 1 == window ?
                          AccuracyMonitor::Healthy : AccuracyMonitor::None);
    }
    EXPECT_FALSE(monitor.paused(window));

    const uint64_t trigger = 2 * window - 1;
    for (unsigned i = 0; i < window; ++i) {
        const auto result = monitor.observe(window + i, i >= 800);
        EXPECT_EQ(result, i + 1 == window ?
                          AccuracyMonitor::Disable : AccuracyMonitor::None);
    }
    EXPECT_TRUE(monitor.paused(trigger));
    EXPECT_TRUE(monitor.paused(trigger + backoff - 1));
    EXPECT_EQ(monitor.observe(trigger + backoff - 1, false),
              AccuracyMonitor::None);
    EXPECT_FALSE(monitor.paused(trigger + backoff));

    const uint64_t resumed = trigger + backoff;
    for (unsigned i = 0; i < window; ++i) {
        const auto result = monitor.observe(resumed + i, i >= 799);
        EXPECT_EQ(result, i + 1 == window ?
                          AccuracyMonitor::Healthy : AccuracyMonitor::None);
    }
    EXPECT_FALSE(monitor.paused(resumed + window));
}

TEST(TemporalAccuracy, ExactBoundaryAndCooldown)
{
    AccuracyMonitor monitor(true, 1000, 800, 100000);
    // Match TPMonitorTest: a healthy window with 799 unused lines.
    for (unsigned i = 0; i < 999; ++i)
        EXPECT_EQ(monitor.observe(i, i < 201), AccuracyMonitor::None);
    EXPECT_EQ(monitor.observe(999, false), AccuracyMonitor::Healthy);
    // The 800th unused line arrives early. Wait for the last outcome.
    for (unsigned i = 0; i < 999; ++i)
        EXPECT_EQ(monitor.observe(1000 + i, i >= 800), AccuracyMonitor::None);
    EXPECT_FALSE(monitor.paused(1998));
    EXPECT_EQ(monitor.observe(1999, true), AccuracyMonitor::Disable);
    EXPECT_TRUE(monitor.paused(1999));
    EXPECT_EQ(monitor.pausedCycles(2008), 9);
    EXPECT_TRUE(monitor.paused(101998));
    EXPECT_EQ(monitor.observe(101998, false), AccuracyMonitor::None);
    EXPECT_FALSE(monitor.paused(101999));
    EXPECT_EQ(monitor.pausedCycles(102000), 100000);
    for (unsigned i = 0; i < 999; ++i)
        EXPECT_EQ(monitor.observe(101999 + i, false), AccuracyMonitor::None);
    EXPECT_EQ(monitor.observe(102998, false), AccuracyMonitor::Disable);
}

TEST(TemporalAccuracy, DisabledAndInvalidParameters)
{
    AccuracyMonitor monitor(false, 4, 3, 10);
    for (unsigned i = 0; i < 16; ++i) {
        EXPECT_EQ(monitor.observe(i, false), AccuracyMonitor::None);
        EXPECT_FALSE(monitor.paused(i));
    }
    EXPECT_THROW(AccuracyMonitor(true, 4, 5, 10), std::invalid_argument);
    EXPECT_THROW(AccuracyMonitor(true, 4, 3, 0), std::invalid_argument);
}

TEST(TemporalRecovery, ProbeSettlementSequencesBaseAndBonus)
{
    struct Sequence
    {
        const char *name;
        ProbeOutcome first;
        ProbeOutcome second;
    };
    const Sequence sequences[] = {
        {"timely_timely", ProbeOutcome::Timely, ProbeOutcome::Timely},
        {"unused_unused", ProbeOutcome::Unused, ProbeOutcome::Unused},
        {"late_timely", ProbeOutcome::Late, ProbeOutcome::Timely},
        {"timely_late", ProbeOutcome::Timely, ProbeOutcome::Late},
    };

    for (const auto &sequence : sequences) {
        for (unsigned mode = 0; mode < 2; ++mode) {
            const bool bonusMode = mode != 0;
            Engine engine;
            const auto record = learnRecordForPC(engine, TestPC, 0);
            mutateConfidence(engine, hashPC(TestPC), 0,
                [](Confidence &confidence) {
                    confidence.issue = 30;
                    confidence.meta = 30;
                });

            uint8_t firstIssue = 30, firstMeta = 30;
            uint8_t secondIssue = 30, secondMeta = 30;
            bool secondRecovered = false;
            if (sequence.first == ProbeOutcome::Unused &&
                sequence.second == ProbeOutcome::Unused) {
                firstIssue = firstMeta = 29;
                secondIssue = secondMeta = 28;
            } else if (sequence.first == ProbeOutcome::Late &&
                       sequence.second == ProbeOutcome::Timely) {
                firstIssue = 30;
                firstMeta = 29;
                secondIssue = bonusMode ? 31 : 30;
                secondMeta = 29;
            } else if (sequence.first == ProbeOutcome::Timely &&
                       sequence.second == ProbeOutcome::Late) {
                firstIssue = bonusMode ? 31 : 30;
                firstMeta = 30;
                secondIssue = bonusMode ? 31 : 30;
                secondMeta = 29;
            } else {
                firstIssue = bonusMode ? 31 : 30;
                firstMeta = 30;
                secondIssue = bonusMode ? 32 : 30;
                secondMeta = 30;
                secondRecovered = bonusMode;
            }

            std::printf("p0-extra seq=%s mode=%s start issue=30 meta=30\n",
                        sequence.name, bonusMode ? "A" : "base");
            const auto blockedBefore = engine.counters.issueBlocked;
            const auto probesBefore = engine.counters.issueProbes;

            const auto firstProbe = nextRealIssueProbe(engine, TestPC, 0,
                record.trigger, (std::string("seq.") + sequence.name +
                                 ".probe1").c_str());
            ASSERT_TRUE(firstProbe) << sequence.name;
            settleProbe(engine, TestPC, 0, *firstProbe, sequence.first,
                        bonusMode,
                        (std::string("seq.") + sequence.name +
                         ".probe1").c_str(),
                        firstIssue, firstMeta, false);

            const auto secondProbe = nextRealIssueProbe(engine, TestPC, 0,
                record.trigger, (std::string("seq.") + sequence.name +
                                 ".probe2").c_str());
            ASSERT_TRUE(secondProbe) << sequence.name;
            settleProbe(engine, TestPC, 0, *secondProbe, sequence.second,
                        bonusMode,
                        (std::string("seq.") + sequence.name +
                         ".probe2").c_str(),
                        secondIssue, secondMeta, secondRecovered);

            EXPECT_EQ(engine.counters.issueBlocked - blockedBefore, 126U)
                << sequence.name;
            EXPECT_EQ(engine.counters.issueProbes - probesBefore, 2U)
                << sequence.name;

            const auto next = engine.query(TestPC, 0, record.trigger);
            const bool expectAllowed = bonusMode &&
                sequence.first == ProbeOutcome::Timely &&
                sequence.second == ProbeOutcome::Timely;
            if (expectAllowed) {
                ASSERT_TRUE(next) << sequence.name;
                EXPECT_EQ(next->gate, ReplayGate::Allowed) << sequence.name;
                EXPECT_EQ(unsigned(next->confidence.issue), 32U)
                    << sequence.name;
                EXPECT_EQ(unsigned(next->confidence.meta), 30U)
                    << sequence.name;
                EXPECT_EQ(next->degree, 4U) << sequence.name;
                std::printf("p0-extra seq=%s mode=%s next_query gate=Allowed "
                            "issue=%u meta=%u\n", sequence.name,
                            bonusMode ? "A" : "base",
                            unsigned(next->confidence.issue),
                            unsigned(next->confidence.meta));
            } else {
                EXPECT_FALSE(next) << sequence.name;
                const auto after =
                    confidenceSnapshot(engine, TestPC, 0);
                std::printf("p0-extra seq=%s mode=%s next_query "
                            "gate=IssueBlocked issue=%u meta=%u\n",
                            sequence.name, bonusMode ? "A" : "base",
                            unsigned(after.issue), unsigned(after.meta));
            }
        }
    }
}

TEST(TemporalRecovery, TwoPCsShareIssueProbeOpportunity)
{
    constexpr uint64_t pc0 = TestPC;
    constexpr uint64_t pc1 = TestPC + 0x100;
    Engine engine;
    const auto record0 = learnRecordForPC(engine, pc0, 0);
    const auto record1 = learnRecordForPC(engine, pc1, 256);
    ASSERT_TRUE(engine.peek(pc0, 0, record0.trigger));
    ASSERT_TRUE(engine.peek(pc1, 0, record1.trigger));
    for (const auto pc : {pc0, pc1}) {
        mutateConfidence(engine, hashPC(pc), 0,
            [](Confidence &confidence) {
                confidence.issue = 30;
                confidence.meta = 30;
            });
    }

    const auto blockedBefore = engine.counters.issueBlocked;
    const auto probesBefore = engine.counters.issueProbes;
    for (unsigned i = 0; i < 63; ++i) {
        const bool second = (i & 1) != 0;
        EXPECT_FALSE(engine.query(second ? pc1 : pc0, 0,
            second ? record1.trigger : record0.trigger));
    }
    EXPECT_EQ(engine.counters.issueBlocked - blockedBefore, 63U);
    EXPECT_EQ(engine.counters.issueProbes - probesBefore, 0U);

    const auto first = engine.query(pc1, 0, record1.trigger);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->gate, ReplayGate::IssueProbe);
    EXPECT_EQ(first->degree, 1U);
    EXPECT_EQ(unsigned(first->confidence.issue), 30U);
    EXPECT_EQ(engine.counters.issueBlocked - blockedBefore, 63U);
    EXPECT_EQ(engine.counters.issueProbes - probesBefore, 1U);

    const auto charge = engine.chargeAccepted(pc1, 0, 1);
    ASSERT_TRUE(charge);
    const auto firstUpdate = engine.useful(pc1, 0, false, true,
                                           first->confidenceRef);
    EXPECT_TRUE(firstUpdate.identityMatch);
    EXPECT_TRUE(firstUpdate.bonusApplied);
    EXPECT_EQ(unsigned(firstUpdate.after.issue), 31U);
    EXPECT_EQ(unsigned(firstUpdate.after.meta), 30U);

    for (unsigned i = 0; i < 63; ++i) {
        const bool firstPC = (i & 1) != 0;
        EXPECT_FALSE(engine.query(firstPC ? pc0 : pc1, 0,
            firstPC ? record0.trigger : record1.trigger));
    }
    const auto second = engine.query(pc0, 0, record0.trigger);
    ASSERT_TRUE(second);
    EXPECT_EQ(second->gate, ReplayGate::IssueProbe);
    EXPECT_EQ(second->degree, 1U);
    EXPECT_EQ(unsigned(second->confidence.issue), 30U);
    EXPECT_EQ(engine.counters.issueBlocked - blockedBefore, 126U);
    EXPECT_EQ(engine.counters.issueProbes - probesBefore, 2U);

    const auto ref0 = confidenceRefForHash(engine, hashPC(pc0), 0);
    const auto ref1 = confidenceRefForHash(engine, hashPC(pc1), 0);
    EXPECT_TRUE(ref0 == second->confidenceRef);
    EXPECT_TRUE(ref1 == first->confidenceRef);
    EXPECT_EQ(unsigned(confidenceSnapshot(engine, pc0, 0).issue), 30U);
    EXPECT_EQ(unsigned(confidenceSnapshot(engine, pc1, 0).issue), 31U);
    std::printf("p0-extra shared64 pc_count=2 blocked=126 probes=2 "
                "first_pc=1 issue=30 second_pc=0 issue=30\n");
}

TEST(TemporalRecovery, G0PauseAndCrossWindowPendingProbe)
{
    Engine engine;
    const auto record = learnRecordForPC(engine, TestPC, 0);
    mutateConfidence(engine, hashPC(TestPC), 0,
        [](Confidence &confidence) {
            confidence.issue = 30;
            confidence.meta = 30;
        });

    unsigned simulatedWindow = 0;
    const auto pending = nextRealIssueProbe(engine, TestPC, 0,
        record.trigger, "cross_window.window0.pending");
    ASSERT_TRUE(pending);
    const auto blockedAfterProbe = engine.counters.issueBlocked;
    const auto probesAfterProbe = engine.counters.issueProbes;

    AccuracyMonitor monitor(true, 1000, 800, 100000);
    constexpr uint64_t startCycle = 1000;
    for (unsigned i = 0; i < 1000; ++i) {
        const auto result = monitor.observe(startCycle + i, i < 200);
        EXPECT_EQ(result, i + 1 == 1000 ?
            AccuracyMonitor::Disable : AccuracyMonitor::None);
    }
    constexpr uint64_t triggerCycle = startCycle + 999;
    constexpr uint64_t resumeCycle = triggerCycle + 100000;
    ASSERT_TRUE(monitor.paused(triggerCycle));
    EXPECT_TRUE(monitor.paused(resumeCycle - 1));
    EXPECT_EQ(monitor.observe(resumeCycle - 1, false),
              AccuracyMonitor::None);
    EXPECT_FALSE(monitor.paused(resumeCycle));

    // The adapter suppresses Engine queries while G0 is paused.
    EXPECT_EQ(engine.counters.issueBlocked, blockedAfterProbe);
    EXPECT_EQ(engine.counters.issueProbes, probesAfterProbe);
    EXPECT_TRUE(confidenceRefForHash(engine, hashPC(TestPC), 0) ==
                pending->confidenceRef);

    ++simulatedWindow;
    std::printf("p0-extra g0_pause trigger=%llu resume=%llu "
                "engine_queries=0 window=0->%u\n",
                (unsigned long long)triggerCycle,
                (unsigned long long)resumeCycle, simulatedWindow);

    const auto charge = engine.chargeAccepted(TestPC, 0, 1);
    ASSERT_TRUE(charge);
    const auto first = engine.useful(TestPC, 0, false, true,
                                     pending->confidenceRef);
    EXPECT_TRUE(first.identityMatch);
    EXPECT_TRUE(first.bonusApplied);
    EXPECT_FALSE(first.recovered);
    EXPECT_EQ(unsigned(first.after.issue), 31U);
    EXPECT_EQ(unsigned(first.after.meta), 30U);
    std::printf("p0-extra cross_window pending_settle window=%u "
                "issue=%u meta=%u bonus=1 recovered=0\n",
                simulatedWindow, unsigned(first.after.issue),
                unsigned(first.after.meta));

    const auto second = nextRealIssueProbe(engine, TestPC, 0,
        record.trigger, "cross_window.window1.probe2");
    ASSERT_TRUE(second);
    const auto secondCharge = engine.chargeAccepted(TestPC, 0, 1);
    ASSERT_TRUE(secondCharge);
    const auto recovered = engine.useful(TestPC, 0, false, true,
                                         second->confidenceRef);
    EXPECT_TRUE(recovered.identityMatch);
    EXPECT_TRUE(recovered.bonusApplied);
    EXPECT_TRUE(recovered.recovered);
    EXPECT_EQ(unsigned(recovered.after.issue), 32U);
    EXPECT_EQ(unsigned(recovered.after.meta), 30U);

    const auto allowed = engine.query(TestPC, 0, record.trigger);
    ASSERT_TRUE(allowed);
    EXPECT_EQ(allowed->gate, ReplayGate::Allowed);
    EXPECT_EQ(unsigned(allowed->confidence.issue), 32U);
    EXPECT_EQ(allowed->degree, 4U);
    std::printf("p0-extra cross_window next_query gate=Allowed "
                "issue=%u meta=%u\n",
                unsigned(allowed->confidence.issue),
                unsigned(allowed->confidence.meta));
}
