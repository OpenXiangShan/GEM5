#ifndef __MEM_CACHE_PREFETCH_HINT_FEEDBACK_HH__
#define __MEM_CACHE_PREFETCH_HINT_FEEDBACK_HH__

#include <array>
#include <cstdint>
#include <limits>
#include <utility>

namespace gem5
{
namespace prefetch
{

namespace hint_feedback
{
constexpr unsigned RequestorBits = 16;
constexpr unsigned SequenceBits = 48;
constexpr uint64_t SequenceMask = (uint64_t(1) << SequenceBits) - 1;

inline uint64_t
makeCandidateId(uint64_t requestor, uint64_t sequence)
{
    return ((requestor & 0xffffULL) << SequenceBits) |
        (sequence & SequenceMask);
}

inline uint16_t
candidateRequestor(uint64_t candidate_id)
{
    return static_cast<uint16_t>(candidate_id >> SequenceBits);
}

inline uint64_t
candidateSequence(uint64_t candidate_id)
{
    return candidate_id & SequenceMask;
}

inline bool
matchesRequestor(uint64_t candidate_id, uint64_t requestor)
{
    return candidate_id != 0 &&
        candidateRequestor(candidate_id) == (requestor & 0xffffULL);
}
} // namespace hint_feedback

// The cache/L2 side sends only events derived from real cache activity.  The
// receiver owns all lifetime state, so the interface stays valid across cache
// hierarchy wrappers and does not require a global candidate-ID map.
enum class HintFeedbackEvent : uint8_t
{
    Received = 0,
    Queued,
    Dropped,
    DuplicateCache,
    DuplicateMshr,
    DuplicateWb,
    Sent,
    Demand,
    Timely,
    NotReady,
    Late,
    UpperPrefetch,
    Unused,
    Cancelled,
    Neutral,
};

inline const char *
hintFeedbackEventName(HintFeedbackEvent event)
{
    switch (event) {
      case HintFeedbackEvent::Received: return "received";
      case HintFeedbackEvent::Queued: return "queued";
      case HintFeedbackEvent::Dropped: return "dropped";
      case HintFeedbackEvent::DuplicateCache: return "dup_cache";
      case HintFeedbackEvent::DuplicateMshr: return "dup_mshr";
      case HintFeedbackEvent::DuplicateWb: return "dup_wb";
      case HintFeedbackEvent::Sent: return "sent";
      case HintFeedbackEvent::Demand: return "demand";
      case HintFeedbackEvent::Timely: return "timely";
      case HintFeedbackEvent::NotReady: return "not_ready";
      case HintFeedbackEvent::Late: return "late";
      case HintFeedbackEvent::UpperPrefetch: return "upper_prefetch";
      case HintFeedbackEvent::Unused: return "unused";
      case HintFeedbackEvent::Cancelled: return "cancelled";
      case HintFeedbackEvent::Neutral: return "neutral";
    }
    return "unknown";
}

class HintFeedbackSink
{
  public:
    virtual ~HintFeedbackSink() = default;

    // source is the sender's PrefetchSourceType value.  It is zero only for
    // callbacks whose legacy signature omits the source (for example, a
    // demand merged into an existing prefetch MSHR).
    virtual void onHintFeedback(unsigned source, uint64_t candidate_id,
                                HintFeedbackEvent event) = 0;
};

struct HintFeedbackIdentity
{
    uint64_t producerPC{0};
    uint64_t consumerPC{0};
    uint64_t targetLine{0};
    uint64_t generation{0};
    uint64_t aliasGeneration{0};
    uint32_t context{0};
    uint8_t field{0};
    uint8_t ruleSlot{0};
};

// Bounded owner slots for callbacks whose latency can be long (notably L2
// unused eviction).  Slots are indexed directly by the monotonically
// allocated low 48-bit candidate ID.  A colliding in-flight owner is never
// replaced; only a finalized or age-expired slot may be reused.
template <unsigned Capacity = 256>
class BoundedHintFeedback
{
    static_assert(Capacity > 0 && (Capacity & (Capacity - 1)) == 0,
                  "hint feedback capacity must be a power of two");

  public:
    enum class AllocateResult : uint8_t { Allocated, Existing, Full, Invalid };
    enum class ApplyResult : uint8_t
    {
        Observed,
        Finalized,
        AlreadySeen,
        AlreadyFinal,
        Missing,
        Expired,
        Stale,
        Invalid,
    };

    struct Slot
    {
        uint64_t candidateId{0};
        uint64_t allocatedTick{0};
        uint64_t lastTick{0};
        uint32_t flags{0};
        uint8_t source{0};
        bool valid{false};
        bool finalized{false};
        HintFeedbackIdentity identity{};
    };

    static constexpr uint64_t DefaultMaxLifetimeTicks = uint64_t(1) << 32;

    explicit BoundedHintFeedback(
        uint64_t max_lifetime = DefaultMaxLifetimeTicks)
        : maxLifetime(max_lifetime)
    {
    }

    AllocateResult
    allocate(uint64_t candidate_id, unsigned source,
             const HintFeedbackIdentity &identity, uint64_t tick)
    {
        if (!candidate_id) {
            ++invalid;
            return AllocateResult::Invalid;
        }
        auto &slot = slots[index(candidate_id)];
        if (slot.valid) {
            if (expired(slot, tick))
                clear(slot);
            else if (slot.candidateId == candidate_id) {
                slot.lastTick = tick;
                return AllocateResult::Existing;
            } else if (!slot.finalized) {
                ++full;
                return AllocateResult::Full;
            } else {
                clear(slot);
            }
        }

        slot.valid = true;
        slot.finalized = false;
        slot.candidateId = candidate_id;
        slot.source = static_cast<uint8_t>(source);
        slot.identity = identity;
        slot.allocatedTick = slot.lastTick = tick;
        slot.flags = 0;
        ++allocated;
        return AllocateResult::Allocated;
    }

    ApplyResult
    apply(uint64_t candidate_id, HintFeedbackEvent event, uint64_t tick)
    {
        if (!candidate_id)
            return ApplyResult::Invalid;
        auto &slot = slots[index(candidate_id)];
        if (!slot.valid)
            return ApplyResult::Missing;
        if (slot.candidateId != candidate_id)
            return ApplyResult::Stale;
        if (expired(slot, tick)) {
            clear(slot);
            return ApplyResult::Expired;
        }
        if (slot.finalized)
            return ApplyResult::AlreadyFinal;

        const uint32_t bit = 1U << static_cast<uint8_t>(event);
        if (slot.flags & bit)
            return ApplyResult::AlreadySeen;
        const uint32_t demand_bit =
            1U << static_cast<uint8_t>(HintFeedbackEvent::Demand);
        if (event == HintFeedbackEvent::Unused &&
            (slot.flags & demand_bit)) {
            // A real demand proves the line was observed even when its
            // precise timely/unused classification is unavailable.
            return ApplyResult::AlreadySeen;
        }
        slot.flags |= bit;
        slot.lastTick = tick;

        if (isFinal(event)) {
            // Upper-prefetch hits and late merges consume the prefetched line
            // and therefore cannot later be classified as unused.  The first
            // terminal event wins, keeping every candidate single-settlement.
            slot.finalized = true;
            ++finalized;
            return ApplyResult::Finalized;
        }
        return ApplyResult::Observed;
    }

    // Exposed for tests and diagnostics only; no runtime loop uses lookups to
    // retain additional state.
    const Slot *
    peek(uint64_t candidate_id, uint64_t tick)
    {
        if (!candidate_id)
            return nullptr;
        auto &slot = slots[index(candidate_id)];
        if (!slot.valid || slot.candidateId != candidate_id)
            return nullptr;
        if (expired(slot, tick)) {
            clear(slot);
            return nullptr;
        }
        return &slot;
    }

    template <typename Predicate>
    unsigned
    invalidateIf(Predicate predicate)
    {
        unsigned removed = 0;
        for (auto &slot : slots) {
            if (slot.valid && predicate(slot)) {
                clear(slot);
                ++removed;
            }
        }
        return removed;
    }

    unsigned
    pendingCount(uint64_t tick)
    {
        unsigned count = 0;
        for (auto &slot : slots) {
            if (!slot.valid)
                continue;
            if (expired(slot, tick))
                clear(slot);
            else if (!slot.finalized)
                ++count;
        }
        return count;
    }

    uint64_t allocatedCount() const { return allocated; }
    uint64_t finalizedCount() const { return finalized; }
    uint64_t fullCount() const { return full; }
    uint64_t invalidCount() const { return invalid; }
    uint64_t maxLifetimeTicks() const { return maxLifetime; }

  private:
    static constexpr bool
    isFinal(HintFeedbackEvent event)
    {
        switch (event) {
          case HintFeedbackEvent::Timely:
          case HintFeedbackEvent::NotReady:
          case HintFeedbackEvent::Late:
          case HintFeedbackEvent::UpperPrefetch:
          case HintFeedbackEvent::Unused:
          case HintFeedbackEvent::Dropped:
          case HintFeedbackEvent::DuplicateCache:
          case HintFeedbackEvent::DuplicateMshr:
          case HintFeedbackEvent::DuplicateWb:
          case HintFeedbackEvent::Cancelled:
          case HintFeedbackEvent::Neutral:
            return true;
          default:
            return false;
        }
    }

    static unsigned
    index(uint64_t candidate_id)
    {
        const uint64_t sequence =
            hint_feedback::candidateSequence(candidate_id);
        return static_cast<unsigned>(sequence & (Capacity - 1));
    }

    bool
    expired(const Slot &slot, uint64_t tick) const
    {
        return maxLifetime && tick >= slot.allocatedTick &&
            tick - slot.allocatedTick >= maxLifetime;
    }

    static void
    clear(Slot &slot)
    {
        slot = Slot{};
    }

    std::array<Slot, Capacity> slots{};
    const uint64_t maxLifetime;
    uint64_t allocated{0};
    uint64_t finalized{0};
    uint64_t full{0};
    uint64_t invalid{0};
};

// A small per-field closed-loop gate.  It only learns from proven outcomes:
// a ready demand is useful and an unused eviction is negative.  Late merges,
// upper-prefetch hits, drops, duplicates and in-flight requests are neutral.
// Closed fields are sampled once every ProbeInterval attempts and reopen on
// any positive demand evidence.
class HintFieldGateTable
{
  public:
    static constexpr unsigned MaxRules = 64;
    static constexpr unsigned FieldsPerRule = 4;
    static constexpr unsigned Capacity = MaxRules * FieldsPerRule;
    static constexpr unsigned MinKnown = 16;
    static constexpr unsigned MaxUsefulForLowValue = 1;
    static constexpr unsigned ProbeInterval = 32;

    struct Key
    {
        uint64_t producerPC{0};
        uint64_t generation{0};
        uint64_t aliasGeneration{0};
        uint32_t context{0};
        uint8_t row{0};
        uint8_t field{0};
    };

    enum class Outcome : uint8_t { Timely, Unused };

    struct Admission
    {
        bool allow{true};
        bool probe{false};
        bool closed{false};
        bool bypass{false};
        uint32_t known{0};
        uint32_t useful{0};
        uint32_t attempts{0};
    };

    struct OutcomeResult
    {
        bool matched{true};
        bool bypass{false};
        bool closedNow{false};
        bool recovered{false};
        bool closed{false};
        uint32_t known{0};
        uint32_t useful{0};
    };

    Admission
    admit(const Key &key, uint64_t tick)
    {
        if (key.field >= FieldsPerRule) {
            Admission result;
            result.bypass = true;
            return result;
        }
        auto &state = get(key, tick);
        Admission result;
        result.known = state.known;
        result.useful = state.useful;
        result.closed = state.closed;
        if (!state.closed) {
            result.allow = true;
            result.attempts = state.attempts;
            return result;
        }

        ++state.attempts;
        if (state.attempts >= ProbeInterval) {
            state.attempts = 0;
            result.allow = true;
            result.probe = true;
        } else {
            result.allow = false;
        }
        state.lastTick = tick;
        result.attempts = state.attempts;
        return result;
    }

    OutcomeResult
    record(const Key &key, Outcome outcome, uint64_t tick)
    {
        OutcomeResult result;
        if (key.field >= FieldsPerRule) {
            // scan_degree may exceed four.  Out-of-table fields bypass the
            // gate instead of aliasing onto one of the four tracked fields.
            result.matched = false;
            result.bypass = true;
            return result;
        }
        auto &state = states[index(key)];
        if (!state.valid || !sameKey(state.key, key)) {
            // Feedback is lookup-only.  It may never recreate or overwrite a
            // newer rule incarnation after a generation/alias change.
            result.matched = false;
            return result;
        }

        auto evaluateWindow = [&]() {
            if (state.known < MinKnown)
                return;
            if (state.useful <= MaxUsefulForLowValue) {
                state.closed = true;
                state.attempts = 0;
                result.closedNow = true;
            } else {
                // A healthy 16-outcome window starts a fresh window, whether
                // its last settled outcome was timely or unused.
                state.known = state.useful = 0;
            }
        };

        if (outcome == Outcome::Timely) {
            if (state.closed) {
                state.closed = false;
                state.known = state.useful = 0;
                state.attempts = 0;
                result.recovered = true;
            } else {
                ++state.known;
                ++state.useful;
                evaluateWindow();
            }
        } else if (!state.closed) {
            ++state.known;
            evaluateWindow();
        }
        state.lastTick = tick;
        result.closed = state.closed;
        result.known = state.known;
        result.useful = state.useful;
        return result;
    }

    template <typename Predicate>
    unsigned
    invalidateIf(Predicate predicate)
    {
        unsigned removed = 0;
        for (auto &state : states) {
            if (state.valid && predicate(state.key)) {
                state = State{};
                ++removed;
            }
        }
        return removed;
    }

    unsigned
    closedCount() const
    {
        unsigned count = 0;
        for (const auto &state : states)
            count += state.valid && state.closed;
        return count;
    }

  private:
    struct State
    {
        Key key{};
        uint64_t lastTick{0};
        uint32_t known{0};
        uint32_t useful{0};
        uint32_t attempts{0};
        bool valid{false};
        bool closed{false};
    };

    static bool
    sameKey(const Key &a, const Key &b)
    {
        return a.producerPC == b.producerPC &&
            a.generation == b.generation &&
            a.aliasGeneration == b.aliasGeneration &&
            a.context == b.context && a.row == b.row && a.field == b.field;
    }

    static unsigned
    index(const Key &key)
    {
        return (unsigned(key.row & (MaxRules - 1)) * FieldsPerRule) +
            unsigned(key.field & (FieldsPerRule - 1));
    }

    State &
    get(const Key &key, uint64_t tick)
    {
        auto &state = states[index(key)];
        if (!state.valid || !sameKey(state.key, key)) {
            state = State{};
            state.valid = true;
            state.key = key;
        }
        state.lastTick = tick;
        return state;
    }

    std::array<State, Capacity> states{};
};

// L2-local routing from (source, requestor high bits) to the L1 receiver.
// Traffic volume never allocates route slots, so a slow unused eviction cannot
// be displaced by newer candidates from the same requestor.
template <unsigned Capacity = 32>
class HintFeedbackRouteTable
{
    static_assert(Capacity > 0, "route table capacity must be non-zero");

  public:
    struct Route
    {
        HintFeedbackSink *sink{nullptr};
        uint64_t lastTick{0};
        uint16_t requestor{0};
        uint8_t source{0};
        bool valid{false};
    };

    static constexpr uint64_t DefaultRouteLifetimeTicks = uint64_t(1) << 40;

    explicit HintFeedbackRouteTable(
        uint64_t max_age = DefaultRouteLifetimeTicks)
        : maxAge(max_age)
    {
    }

    bool
    remember(unsigned source, uint64_t candidate_id, HintFeedbackSink *sink,
             uint64_t tick)
    {
        if (!candidate_id || !sink) {
            ++rejected;
            return false;
        }
        const unsigned source_u8 = source & 0xff;
        const uint16_t requestor =
            hint_feedback::candidateRequestor(candidate_id);

        Route *free_route = nullptr;
        Route *oldest_expired = nullptr;
        for (auto &route : routes) {
            if (route.valid && route.source == source_u8 &&
                route.requestor == requestor) {
                route.sink = sink;
                route.lastTick = tick;
                return true;
            }
            if (!route.valid && !free_route)
                free_route = &route;
            if (route.valid && expired(route, tick) &&
                (!oldest_expired || route.lastTick < oldest_expired->lastTick))
                oldest_expired = &route;
        }

        Route *dst = free_route ? free_route : oldest_expired;
        if (!dst) {
            // Never overwrite a live route: an active slow callback must keep
            // its return path even under a burst from new requestors.
            ++rejected;
            return false;
        }
        dst->valid = true;
        dst->source = source_u8;
        dst->requestor = requestor;
        dst->sink = sink;
        dst->lastTick = tick;
        ++installed;
        return true;
    }

    HintFeedbackSink *
    lookup(unsigned source, uint64_t candidate_id, uint64_t tick)
    {
        if (!candidate_id)
            return nullptr;
        const unsigned source_u8 = source & 0xff;
        const uint16_t requestor =
            hint_feedback::candidateRequestor(candidate_id);
        for (auto &route : routes) {
            if (route.valid && route.source == source_u8 &&
                route.requestor == requestor) {
                route.lastTick = tick;
                ++matches;
                return route.sink;
            }
        }
        ++misses;
        return nullptr;
    }

    // Some existing callbacks (notifyCandidateDemand/notifyPrefetchMerged)
    // carry only the candidate ID.  Resolve only when the high requestor bits
    // identify one unambiguous receiver.
    HintFeedbackSink *
    lookupByRequestor(uint64_t candidate_id, uint64_t tick)
    {
        if (!candidate_id)
            return nullptr;
        const uint16_t requestor =
            hint_feedback::candidateRequestor(candidate_id);
        HintFeedbackSink *found = nullptr;
        for (auto &route : routes) {
            if (!route.valid || route.requestor != requestor)
                continue;
            if (found && found != route.sink) {
                ++ambiguous;
                return nullptr;
            }
            found = route.sink;
            route.lastTick = tick;
        }
        if (found)
            ++matches;
        else
            ++misses;
        return found;
    }

    unsigned routeCount() const
    {
        unsigned count = 0;
        for (const auto &route : routes)
            count += route.valid;
        return count;
    }

    uint64_t installedCount() const { return installed; }
    uint64_t rejectedCount() const { return rejected; }
    uint64_t lookupMatches() const { return matches; }
    uint64_t lookupMisses() const { return misses; }
    uint64_t ambiguousCount() const { return ambiguous; }

  private:
    bool
    expired(const Route &route, uint64_t tick) const
    {
        return maxAge && tick >= route.lastTick &&
            tick - route.lastTick >= maxAge;
    }

    std::array<Route, Capacity> routes{};
    const uint64_t maxAge;
    uint64_t installed{0};
    uint64_t rejected{0};
    uint64_t matches{0};
    uint64_t misses{0};
    uint64_t ambiguous{0};
};

} // namespace prefetch
} // namespace gem5

#endif // __MEM_CACHE_PREFETCH_HINT_FEEDBACK_HH__
