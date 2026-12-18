#ifndef __MEM_CACHE_PREFETCH_COMPOUND_BOP_POLICY_HH__
#define __MEM_CACHE_PREFETCH_COMPOUND_BOP_POLICY_HH__

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

namespace gem5
{

namespace prefetch
{
namespace compound_bop
{

enum class Family : uint8_t
{
    VBOP = 0,
    PBOP = 1,
};

enum class Role : uint8_t
{
    Primary = 0,
    Extra = 1,
};

struct FamilyOffset
{
    int64_t offset;
    Family family;
};

inline std::vector<FamilyOffset>
mergeFamilyOffsets(const std::vector<int> &vbop_offsets,
        const std::vector<int> &pbop_offsets)
{
    std::vector<FamilyOffset> merged;
    merged.reserve(vbop_offsets.size() + pbop_offsets.size());

    // The entries before VBOP's minimum are the historical priority prefix.
    // The remainder is a deterministic sorted union of both families.
    const auto body_begin = std::min_element(
        vbop_offsets.begin(), vbop_offsets.end());
    for (auto it = vbop_offsets.begin(); it != body_begin; ++it) {
        merged.push_back({*it, Family::VBOP});
    }
    const size_t prefix_size = merged.size();
    for (auto it = body_begin; it != vbop_offsets.end(); ++it) {
        merged.push_back({*it, Family::VBOP});
    }
    for (const auto offset : pbop_offsets) {
        merged.push_back({offset, Family::PBOP});
    }
    std::sort(merged.begin() + prefix_size, merged.end(),
        [](const FamilyOffset &lhs, const FamilyOffset &rhs) {
            return lhs.offset < rhs.offset;
        });
    return merged;
}

inline int
tapDelta(uint64_t target, uint64_t anchor)
{
    const int delta = uint16_t(target - anchor);
    return delta < 32768 ? delta : delta - 65536;
}

inline uint8_t
routeCredits(uint8_t votes, unsigned credit)
{
    return std::min<uint64_t>(uint64_t(votes) * credit, UINT8_MAX);
}

// A verified prediction must win by four sampled matches even at a zero
// percentage threshold. The alternating policy samples each side at half rate.
inline bool
verifyExtra(unsigned matches, unsigned cost, unsigned window,
            unsigned gain_pct, bool alternate)
{
    return uint64_t(matches) >= uint64_t(cost) + 4 &&
        uint64_t(matches - cost) * (alternate ? 200 : 100) >=
            uint64_t(window) * gain_pct;
}

enum Verification : unsigned
{
    MissRR = 1,
    AlternateRR = 2,
    StrictRR = 3,
    FilterNative = 4,
    FilterMirror = 5,
    FilterAlternate = 6,
    FilterFromRR = 7,
};

enum class PrimaryPolicy : unsigned
{
    Native = 0,
    Mirror = 1,
    IgnoreMiss = 2,
    IgnoreAll = 3,
    TimedFixed = 4,
};

inline bool
primaryOverlap(PrimaryPolicy policy, bool native, bool delayed, bool miss)
{
    switch (policy) {
      case PrimaryPolicy::Mirror:
      case PrimaryPolicy::TimedFixed:
        return delayed;
      case PrimaryPolicy::IgnoreMiss:
        return native && !miss;
      case PrimaryPolicy::IgnoreAll:
        return false;
      default:
        return native;
    }
}

// The two scores are sampled on the same observation. A match shared
// with Primary cannot increase the coverage of either pair.
struct FilterCredit
{
    bool trial;
    bool extra;
};

inline FilterCredit
filterCredit(bool primary, bool trial, bool extra, bool miss, bool retained)
{
    return {!primary && trial && (miss || retained), !primary && extra};
}

// Keeping Extra costs no coverage. In additive mode only the samples
// covered by both offsets cancel trial credit.
inline unsigned
trialCost(FilterCredit credit, bool marginal)
{
    return credit.extra && (!marginal || credit.trial);
}

inline bool
keepExtra(unsigned unique, unsigned window, int min_pct)
{
    return min_pct <= 0 ||
        uint64_t(unique) * 100 >= uint64_t(window) * min_pct;
}

enum class ThirdGrant { Idle, Alone, Wait, Parallel };

inline ThirdGrant
grantThird(bool ready, bool fixed, bool parallel, bool spare)
{
    if (!ready) {
        return ThirdGrant::Idle;
    }
    if (!fixed) {
        return ThirdGrant::Alone;
    }
    return parallel && spare ? ThirdGrant::Parallel : ThirdGrant::Wait;
}

// Both the verification and issue windows can straddle a Student update.
// A change on the final sample applies to the issue starting on that sample,
// but the next trial starts after it and still has a full window.
class ExtraContinuity
{
  public:
    void changed(bool at_window_end)
    {
        active = false;
        if (!at_window_end) {
            intact = false;
        }
    }

    void advance()
    {
        active = intact;
        intact = true;
    }

    bool eligible() const { return active; }

  private:
    bool active = false;
    bool intact = true;
};

enum class GlobalChoice : unsigned
{
    Always = 0,
    ByPC = 1,
    ByRegion = 2,
    ProtectMiss = 3,
    RequirePC = 4,
    TargetRR = 5,
};

// Diagnostic interval in the continuous training stream, including warmup.
class ChoiceInterval
{
  public:
    ChoiceInterval(unsigned skip, unsigned span) : skip(skip)
    {
        if (span) {
            remaining = span;
        }
    }

    bool limited() const { return skip || remaining.has_value(); }
    bool enabled() const { return !skip && (!remaining || *remaining); }

    void advance()
    {
        if (skip) {
            --skip;
        } else if (remaining && *remaining) {
            --*remaining;
        }
    }

  private:
    unsigned skip;
    std::optional<unsigned> remaining;
};

// One direct-mapped tag per bucket. Reset all valid bits every 256
// training events, independently of the Student and verification phases.
class TrainingTags
{
  public:
    explicit TrainingTags(unsigned size) : tags(size) {}

    bool contains(uint64_t line) const
    {
        return !tags.empty() && tags[index(line)] == tag(line);
    }

    void insert(uint64_t line)
    {
        if (!tags.empty()) {
            tags[index(line)] = tag(line);
            if (++age == 0) {
                std::fill(tags.begin(), tags.end(), 0);
            }
        }
    }

  private:
    size_t index(uint64_t line) const
    {
        return (line ^ (line >> 6)) & (tags.size() - 1);
    }
    static uint16_t tag(uint64_t line)
    {
        return 0x1000 | (((line >> 5) ^ (line >> 17)) & 0xfff);
    }

    std::vector<uint16_t> tags;
    uint8_t age = 0;
};

// Update one bit on a differential credit, never on shared coverage.
// The issuing window reads only the previous winner's veto mask.
class ExtraChoice
{
  public:
    explicit ExtraChoice(GlobalChoice policy) : policy(policy) {}

    bool tracksCredits() const
    {
        return policy == GlobalChoice::ByPC || policy == GlobalChoice::ByRegion ||
               policy == GlobalChoice::RequirePC;
    }

    void observe(FilterCredit credit, uint64_t line, int64_t trial,
                 int64_t extra, std::optional<uint64_t> pc)
    {
        if (credit.trial == credit.extra) {
            return;
        }
        const uint64_t source = line - (credit.trial ? trial : extra);
        (credit.trial ? trialSeen : extraSeen) |= bit(source, pc);
    }

    void advance()
    {
        protect = ~trialSeen & (policy == GlobalChoice::RequirePC ?
                                UINT32_MAX : extraSeen);
        trialSeen = extraSeen = 0;
    }

    bool preferExtra(uint64_t line, std::optional<uint64_t> pc, bool miss) const
    {
        return policy == GlobalChoice::ProtectMiss ? miss :
            (protect & bit(line, pc)) != 0;
    }

  private:
    uint32_t bit(uint64_t line, std::optional<uint64_t> pc) const
    {
        if (policy == GlobalChoice::ByRegion) {
            return 1U << (((line >> 12) ^ (line >> 17)) & 31);
        }
        if (!pc || (policy != GlobalChoice::ByPC &&
                    policy != GlobalChoice::RequirePC)) {
            return 0;
        }
        return 1U << (((*pc >> 1) ^ (*pc >> 9)) & 31);
    }

    const GlobalChoice policy;
    uint32_t trialSeen = 0;
    uint32_t extraSeen = 0;
    uint32_t protect = 0;
};

inline bool
alternatingVerification(unsigned policy)
{
    return policy == AlternateRR || policy == StrictRR ||
           policy == FilterAlternate;
}

inline bool
retestWinner(bool enabled, bool passed, bool nominated)
{
    return enabled && passed && !nominated;
}

enum class PairReset : unsigned
{
    ExtraOnly,
    EveryPhase,
    OnChange,
    CurrentExtra,
    TrialOnChange,
    ScoresOnly,
};

struct PairClear
{
    bool extra;
    bool trial;
    bool scores;
};

inline PairClear
pairClear(PairReset policy, bool changed)
{
    if (policy == PairReset::ExtraOnly) {
        return {true, false, false};
    }
    const bool clear = changed || policy == PairReset::EveryPhase;
    const bool restart = policy == PairReset::CurrentExtra ||
                         policy == PairReset::ScoresOnly;
    return {clear || policy == PairReset::TrialOnChange, clear,
            changed && restart};
}

// Renewals can score their own first hits. A new nomination always
// competes at the original threshold, even when it repeats an offset.
inline unsigned
verificationThreshold(unsigned initial, unsigned renewal, bool rechecking)
{
    return rechecking ? std::max(initial, renewal) : initial;
}

enum class Admission { Reject, Normal, Dense };

inline bool
allowWeakRoute(int16_t delta, unsigned support, unsigned guard)
{
    return !guard || (std::abs(int(delta)) < 64 &&
                      (guard == 1 || support == UINT8_MAX));
}

inline Admission
admitRoute(unsigned votes, unsigned support, bool busy, unsigned min_votes,
           unsigned min_support, unsigned dense_votes)
{
    if (votes < min_votes) {
        return Admission::Reject;
    }
    if (support >= min_support) {
        return busy ? Admission::Reject : Admission::Normal;
    }
    // The count table can lose a PC on conflicts. Missing evidence must
    // not look like an exceptionally high ratio of votes to triggers.
    if (dense_votes && votes >= dense_votes && support && support <= votes * 8) {
        return Admission::Dense;
    }
    return Admission::Reject;
}

// Compare only timely matches on misses left by the active primary.
// A fixed floor avoids replacing a useful runner-up on sparse evidence.
inline std::optional<size_t>
residualWinner(const std::array<uint32_t, 2> &hits, uint32_t old_hits,
               uint32_t train, unsigned gain_pct, uint32_t marginal,
               unsigned protect_pct)
{
    const size_t best = hits[1] > hits[0] ? 1 : 0;
    if (uint64_t(marginal) * 100 > uint64_t(train) * protect_pct ||
            hits[best] < uint64_t(old_hits) + 8 ||
            uint64_t(hits[best] - old_hits) * 100 < uint64_t(train) * gain_pct) {
        return std::nullopt;
    }
    return best;
}

struct StudentEntry
{
    bool valid = false;
    Family family = Family::VBOP;
    int64_t offset = 0;
    double confidence = 0.0;
    uint32_t lastCoverage = 0;
    uint32_t currentCoverage = 0;
    // The family still specifies scoring latency and the downstream gate.
    bool global = false;
    // A regular pool member learned from a delta outside the Teacher list.
    bool discovered = false;
};

inline int64_t
poolDelta(int16_t delta, unsigned scale)
{
    return int64_t(delta) * (scale ? scale : (std::abs(delta) < 32 ? 2 : 1));
}

inline auto
selectionKey(const StudentEntry &entry)
{
    return std::make_tuple(
        entry.currentCoverage,
        entry.confidence,
        -std::llabs(entry.offset),
        -entry.offset);
}

inline auto
worstKey(const StudentEntry &entry)
{
    return std::make_tuple(
        entry.currentCoverage,
        entry.confidence,
        std::llabs(entry.offset),
        entry.offset);
}

inline auto
victimKey(const StudentEntry &entry)
{
    return std::make_tuple(
        entry.confidence,
        entry.lastCoverage,
        -std::llabs(entry.offset),
        entry.offset);
}

inline std::optional<size_t>
pickBest(const std::vector<StudentEntry> &entries, Family family)
{
    std::optional<size_t> best;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i].valid || entries[i].global ||
                entries[i].family != family) {
            continue;
        }
        if (!best || selectionKey(entries[i]) > selectionKey(entries[*best])) {
            best = i;
        }
    }
    return best;
}

inline std::optional<size_t>
pickWorst(const std::vector<StudentEntry> &entries, Family family)
{
    std::optional<size_t> worst;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i].valid || entries[i].global ||
                entries[i].family != family) {
            continue;
        }
        if (!worst || worstKey(entries[i]) < worstKey(entries[*worst])) {
            worst = i;
        }
    }
    return worst;
}

inline std::optional<size_t>
pickVictim(const std::vector<StudentEntry> &entries, Family family)
{
    std::optional<size_t> victim;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i].valid || entries[i].global ||
                entries[i].family != family) {
            continue;
        }
        if (!victim || victimKey(entries[i]) < victimKey(entries[*victim])) {
            victim = i;
        }
    }
    return victim;
}

inline bool
qualifies(unsigned score, unsigned bad_score)
{
    return score > bad_score;
}

inline bool
issueGateAllows(uint8_t confidence, unsigned threshold)
{
    return confidence < threshold;
}

inline uint8_t
updatedIssueConfidence(uint8_t confidence, bool qualified,
        unsigned pass_decrement, unsigned fail_increment,
        unsigned maximum)
{
    assert(maximum <= UINT8_MAX);
    if (qualified) {
        return confidence > pass_decrement ?
            confidence - pass_decrement : 0;
    }
    return static_cast<uint8_t>(std::min<unsigned>(
        maximum, confidence + fail_increment));
}

inline uint32_t
marginalCoverage(uint32_t extra_coverage, uint32_t overlap)
{
    return extra_coverage >= overlap ? extra_coverage - overlap : 0;
}

// Preserve the original winner on ties. Only compare slots for which the
// fixed Student already tracks cross-family overlap with the Primary.
template <typename Overlap>
size_t
pickMarginal(const std::vector<StudentEntry> &entries, size_t primary,
             size_t runner, Overlap overlap, bool break_ties = false)
{
    const auto score = [&](size_t i) {
        return marginalCoverage(entries[i].currentCoverage, overlap(primary, i));
    };
    auto best = runner;
    auto gain = score(runner);
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i].valid || entries[i].global || i == runner ||
                entries[i].family != entries[runner].family) {
            continue;
        }
        const auto value = score(i);
        if (value > gain || (break_ties && value == gain &&
                selectionKey(entries[i]) > selectionKey(entries[best]))) {
            best = i;
            gain = value;
        }
    }
    return best;
}

struct StudentPair
{
    size_t primary;
    std::optional<size_t> extra;
    uint32_t gain = 0;
};

inline bool
meetsThreshold(uint32_t count, unsigned pct, uint32_t total)
{
    return uint64_t(count) * 100 >= uint64_t(pct) * total;
}

// The V total winner can differ from the best V marginal. On a flip
// the old P primary becomes the only extra considered for this phase.
inline bool
flipPrimary(uint32_t p_coverage, uint32_t v_coverage, uint32_t overlap,
            uint32_t samples, unsigned primary_pct, unsigned extra_pct)
{
    return samples && meetsThreshold(p_coverage, primary_pct, samples) &&
        meetsThreshold(v_coverage, primary_pct, samples) &&
        !meetsThreshold(marginalCoverage(v_coverage, overlap),
                        extra_pct, samples);
}

inline std::optional<Family>
globalPort(Family logical, std::optional<Family> first, bool borrow)
{
    if (!first || *first != logical) {
        return logical;
    }
    if (!borrow) {
        return std::nullopt;
    }
    return logical == Family::VBOP ? Family::PBOP : Family::VBOP;
}

// Compare against the original two domain winners. Keep the old pair on
// ties, and charge the full cost of losing its useful second prediction.
template <typename Overlap>
StudentPair
challengePair(const std::vector<StudentEntry> &entries, StudentPair old,
        size_t first_global, uint32_t train_count, unsigned primary_pct,
        unsigned extra_pct, unsigned gain_pct, bool allow_primary,
        Overlap overlap)
{
    const auto coverage = [&](size_t i) { return entries[i].currentCoverage; };
    const auto score = [&](size_t p, std::optional<size_t> e) {
        if (!meetsThreshold(coverage(p), primary_pct, train_count)) {
            return 0u;
        }
        uint32_t value = coverage(p);
        if (e) {
            const auto marginal = marginalCoverage(coverage(*e), overlap(p, *e));
            if (meetsThreshold(marginal, extra_pct, train_count)) {
                value += marginal;
            }
        }
        return value;
    };
    const uint32_t original = score(old.primary, old.extra);
    StudentPair best = old;
    const auto consider = [&](size_t p, std::optional<size_t> e) {
        const uint32_t value = score(p, e);
        if (value <= original ||
                !meetsThreshold(value - original, gain_pct, train_count)) {
            return;
        }
        const uint32_t gain = value - original;
        if (gain > best.gain || (gain == best.gain &&
                coverage(p) > coverage(best.primary))) {
            best = {p, e, gain};
        }
    };

    for (size_t g = first_global; g < entries.size(); ++g) {
        if (!entries[g].valid) {
            continue;
        }
        consider(old.primary, g);
        if (!allow_primary || coverage(g) <= coverage(old.primary)) {
            continue;
        }
        consider(g, old.primary);
        if (old.extra) {
            consider(g, old.extra);
        }
        for (size_t other = first_global; other < entries.size(); ++other) {
            if (other != g && entries[other].valid) {
                consider(g, other);
            }
        }
    }
    return best;
}

struct SelectedOffset
{
    int64_t offset = 0;
    Family family = Family::VBOP;
    bool global = false;
};

inline std::vector<SelectedOffset>
applyFamilyGates(const std::vector<SelectedOffset> &selected,
        bool vbop_allowed, bool pbop_allowed)
{
    std::vector<SelectedOffset> gated;
    gated.reserve(selected.size());
    for (const auto &candidate : selected) {
        const bool allowed = candidate.family == Family::VBOP ?
            vbop_allowed : pbop_allowed;
        if (allowed) {
            gated.push_back(candidate);
        }
    }
    return gated;
}

class WeightedArbiter
{
  public:
    WeightedArbiter(unsigned primary_slots, unsigned extra_slots)
    {
        assert(primary_slots > 0);
        assert(extra_slots > 0);
        schedule.insert(
            schedule.end(), primary_slots, Role::Primary);
        schedule.insert(schedule.end(), extra_slots, Role::Extra);
    }

    std::optional<Role>
    choose(bool primary_available, bool extra_available)
    {
        if (!primary_available && !extra_available) {
            return std::nullopt;
        }

        const Role preferred = schedule[cursor];
        cursor = (cursor + 1) % schedule.size();
        if (preferred == Role::Primary) {
            return primary_available ? Role::Primary : Role::Extra;
        }
        return extra_available ? Role::Extra : Role::Primary;
    }

  private:
    std::vector<Role> schedule;
    size_t cursor = 0;
};

template <typename T>
class OverwriteFifo
{
  public:
    explicit OverwriteFifo(size_t capacity_) : capacity(capacity_)
    {
        assert(capacity > 0);
    }

    std::optional<T>
    push(T value)
    {
        std::optional<T> overwritten;
        if (queue.size() == capacity) {
            overwritten = std::move(queue.front());
            queue.pop_front();
        }
        queue.push_back(std::move(value));
        return overwritten;
    }

    std::optional<T>
    pop()
    {
        if (queue.empty()) {
            return std::nullopt;
        }
        T value = std::move(queue.front());
        queue.pop_front();
        return value;
    }

    bool full() const { return queue.size() == capacity; }
    bool empty() const { return queue.empty(); }
    size_t size() const { return queue.size(); }

    std::deque<T> &entries() { return queue; }
    const std::deque<T> &entries() const { return queue; }

  private:
    size_t capacity;
    std::deque<T> queue;
};

} // namespace compound_bop
} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_COMPOUND_BOP_POLICY_HH__
