#ifndef __MEM_CACHE_PREFETCH_TEMPORAL_TAIL_HH__
#define __MEM_CACHE_PREFETCH_TEMPORAL_TAIL_HH__

#include <algorithm>
#include <array>
#include <cstdint>

namespace gem5::prefetch::temporal_tail
{

constexpr unsigned PolicySets = 64, PolicyWays = 2;
constexpr unsigned OwnerSets = 128, OwnerWays = 2;
constexpr unsigned MaxReplay = 12, L1Budget = 4;
constexpr unsigned QualityWindow = 8;
constexpr unsigned QualityMaxTimelyForDowngrade = 1;
constexpr unsigned QualityHealthyWindows = 2;
constexpr unsigned QualityMinTimelyForRecovery = 6;
constexpr unsigned DuplicateWindow = 16, DuplicateThreshold = 12;
constexpr unsigned DuplicateMinPressure = 4;
constexpr unsigned ProbeInterval = 64;
constexpr uint64_t DefaultOwnerMaxAgeCycles = uint64_t(1) << 22;

// Controller-local mirror of HintFeedbackEvent; Temporal maps it explicitly.
enum class Event : uint8_t
{
    Received, Queued, Dropped, DuplicateCache, DuplicateMshr, DuplicateWb,
    Sent, Demand, Timely, NotReady, Late, UpperPrefetch, Unused, Cancelled,
    Neutral,
};

struct Stats
{
    uint64_t received{0}, queued{0}, dropped{0}, sent{0}, demand{0};
    uint64_t timely{0}, notReady{0}, late{0}, upperPrefetch{0}, unused{0};
    uint64_t neutral{0}, cancelled{0}, duplicateCache{0};
    uint64_t duplicateMshr{0}, duplicateWb{0}, duplicateWindows{0};
    uint64_t pressuredReceipts{0}, qualityWindows{0};
    uint64_t downgrades{0}, upgrades{0}, probes{0};
    uint64_t qualitySkipped{0}, receiveSkipped{0};
    uint64_t expired{0}, receiveExpired{0}, staleEpoch{0}, lostFeedback{0};
    uint64_t unusedAfterUpper{0}, unsentTimely{0}, unsentUnused{0};
    uint64_t unresolved{0}, receiveUnresolved{0};
};

class Controller
{
  public:
    struct Group
    {
        uint16_t slot{0}; // flat policy slot: set * PolicyWays + way
        uint32_t epoch{0};
        uint8_t limit{0}; // T snapshot, or 1 for a T=0 probe
        bool probe{false};
    };

    struct Limits
    {
        unsigned l1{0}, l2{0};
    };

    explicit Controller(uint64_t maxOwnerAge = DefaultOwnerMaxAgeCycles)
        : ownerMaxAge(maxOwnerAge)
    {
    }
    static Limits admissionLimits(unsigned available, unsigned degree,
                                  unsigned tailLimit)
    {
        const unsigned m = std::min({available, degree, MaxReplay});
        const unsigned l1 = std::min(L1Budget, m);
        return {l1, std::min(tailLimit, m - l1)};
    }
    // fifthCandidate is true only when planReplay reaches a real fifth
    // post-dedup candidate.  pc is already hashed and is never hashed again.
    Group beginGroup(uint64_t pc, uint32_t context, bool fifthCandidate)
    {
        if (!fifthCandidate)
            return {};
        const uint16_t slot = accessPolicy(pc, context);
        Policy &policy = policyAt(slot);
        unsigned limit = policy.tail;
        bool probe = false;
        if (!limit && ++policy.probeCount >= ProbeInterval) {
            policy.probeCount = 0;
            limit = 1;
            probe = true;
            ++stats.probes;
        }
        return {slot, policy.epoch, uint8_t(limit), probe};
    }
    void associate(uint64_t id, const Group &group, uint64_t cycle)
    {
        if (!id || !group.limit)
            return;
        if (!validPolicy(group.slot, group.epoch)) {
            ++stats.staleEpoch;
            return;
        }
        LookupStatus status;
        accessOwner(receiveOwners, id, cycle, false, status, true, group.slot,
                    group.epoch);
        accessOwner(qualityOwners, id, cycle, true, status, true, group.slot,
                    group.epoch);
    }
    // Capture shared-queue pressure immediately before L2 receipt.
    void setPressure(uint64_t id, bool pressured, uint64_t cycle)
    {
        LookupStatus status;
        if (Owner *owner = accessOwner(receiveOwners, id, cycle, false,
                                       status)) {
            owner->flags = pressured ? owner->flags | Pressured :
                owner->flags & ~Pressured;
        }
    }
    void onFeedback(uint64_t id, Event event, uint64_t cycle)
    {
        FeedbackContext context = feedbackContext(id, cycle);
        const bool cacheDuplicate = event == Event::DuplicateCache;
        switch (event) {
          case Event::Received:
            ++stats.received;
            if (context.receive && !(context.receive->flags & Received)) {
                context.receive->flags |= Received;
                ++stats.receiveUnresolved;
            }
            return;
          case Event::Queued: ++stats.queued; return;
          case Event::Demand: ++stats.demand; return; // observation only
          case Event::Sent:
            ++stats.sent;
            finishReceive(context, false);
            if (context.quality)
                context.quality->flags |= SentObserved;
            return;
          case Event::UpperPrefetch:
            ++stats.upperPrefetch;
            finishReceive(context, false);
            if (context.quality)
                context.quality->flags |= UpperObserved;
            return;
          case Event::Timely:
            ++stats.timely;
            if (context.quality) {
                if (context.quality->flags & SentObserved)
                    qualityOutcome(*context.policy, true);
                else
                    ++stats.unsentTimely;
            }
            break;
          case Event::Unused:
            ++stats.unused;
            if (context.quality) {
                if (context.quality->flags & UpperObserved)
                    ++stats.unusedAfterUpper;
                else if (context.quality->flags & SentObserved)
                    qualityOutcome(*context.policy, false);
                else
                    ++stats.unsentUnused;
            }
            break;
          case Event::Dropped: ++stats.dropped; break;
          case Event::DuplicateCache: ++stats.duplicateCache; break;
          case Event::DuplicateMshr: ++stats.duplicateMshr; break;
          case Event::DuplicateWb: ++stats.duplicateWb; break;
          case Event::NotReady: ++stats.notReady; break;
          case Event::Late: ++stats.late; break;
          case Event::Cancelled: ++stats.cancelled; break;
          case Event::Neutral: ++stats.neutral; break;
        }
        finishReceive(context, cacheDuplicate);
        releaseQuality(context);
    }
    const Stats &getStats() const { return stats; }
  private:
    static constexpr uint16_t Pressured = 1, Received = 2;
    static constexpr uint16_t SentObserved = 4, UpperObserved = 8;
    struct Policy
    {
        uint64_t pc{0}; uint32_t context{0}, epoch{0};
        uint8_t tail{8}, duplicateResolved{0}, duplicateResident{0};
        uint8_t duplicatePressure{0}, qualityKnown{0}, qualityTimely{0};
        uint8_t healthyWindows{0}, probeCount{0}; bool valid{false};
    };
    struct Owner
    {
        uint64_t id{0}, age{0}; uint32_t epoch{0};
        uint16_t slot{0}, flags{0}; // slot includes the policy way
    };
    using PolicyTable = std::array<std::array<Policy, PolicyWays>, PolicySets>;
    using OwnerTable = std::array<std::array<Owner, OwnerWays>, OwnerSets>;
    enum class LookupStatus : uint8_t
    {
        Missing, Found, Expired
    };
    struct FeedbackContext
    {
        Policy *policy{nullptr};
        Owner *receive{nullptr}, *quality{nullptr};
    };
    PolicyTable policies{};
    std::array<uint8_t, PolicySets> replacement{};
    OwnerTable receiveOwners{}, qualityOwners{};
    Stats stats{};
    const uint64_t ownerMaxAge;
    uint16_t accessPolicy(uint64_t pc, uint32_t context)
    {
        const unsigned setIndex = unsigned(pc & (PolicySets - 1));
        auto &set = policies[setIndex];
        if (set[0].valid && set[0].pc == pc && set[0].context == context)
            return uint16_t(setIndex * PolicyWays);
        if (set[1].valid && set[1].pc == pc && set[1].context == context)
            return uint16_t(setIndex * PolicyWays + 1);
        unsigned way = !set[0].valid ? 0 : !set[1].valid ? 1 :
            replacement[setIndex];
        if (set[0].valid && set[1].valid)
            replacement[setIndex] ^= 1;
        const uint32_t epoch = set[way].epoch == 0xffffffffu ?
            1 : set[way].epoch + 1;
        set[way] = {pc, context, epoch, 8};
        set[way].valid = true;
        return uint16_t(setIndex * PolicyWays + way);
    }
    Policy &policyAt(uint16_t slot)
    {
        return policies[slot / PolicyWays][slot % PolicyWays];
    }
    Policy *validPolicy(uint16_t slot, uint32_t epoch)
    {
        if (slot >= PolicySets * PolicyWays)
            return nullptr;
        Policy &policy = policyAt(slot);
        return policy.valid && policy.epoch == epoch ? &policy : nullptr;
    }
    bool expired(const Owner &owner, uint64_t cycle) const
    {
        return cycle > owner.age && cycle - owner.age > ownerMaxAge;
    }
    void clearOwner(Owner &owner, bool quality)
    {
        if (!owner.id)
            return;
        if (quality)
            --stats.unresolved;
        else if (owner.flags & Received)
            --stats.receiveUnresolved;
        owner = Owner{};
    }
    Owner *accessOwner(OwnerTable &table, uint64_t id, uint64_t cycle,
                       bool quality, LookupStatus &status, bool allocate = false,
                       uint16_t slot = 0, uint32_t epoch = 0)
    {
        status = LookupStatus::Missing;
        if (!id)
            return nullptr;
        auto &set = table[unsigned(id & (OwnerSets - 1))];
        for (Owner &owner : set) {
            if (owner.id != id)
                continue;
            if (!expired(owner, cycle)) {
                status = LookupStatus::Found;
                return &owner;
            }
            clearOwner(owner, quality);
            ++(quality ? stats.expired : stats.receiveExpired);
            if (!allocate) {
                status = LookupStatus::Expired;
                return nullptr;
            }
            owner = {id, cycle, epoch, slot, 0};
            if (quality)
                ++stats.unresolved;
            return &owner;
        }
        if (!allocate)
            return nullptr;
        Owner *destination = nullptr;
        for (Owner &owner : set)
            if (!owner.id || expired(owner, cycle)) {
                if (owner.id) {
                    clearOwner(owner, quality);
                    ++(quality ? stats.expired : stats.receiveExpired);
                }
                destination = &owner;
                break;
            }
        if (!destination) {
            ++(quality ? stats.qualitySkipped : stats.receiveSkipped);
            return nullptr;
        }
        *destination = {id, cycle, epoch, slot, 0};
        if (quality)
            ++stats.unresolved;
        return destination;
    }
    void bindOwner(Owner *&owner, bool quality, Policy *&policy, bool &stale)
    {
        if (!owner)
            return;
        Policy *candidate = validPolicy(owner->slot, owner->epoch);
        if (!candidate) {
            stale = true;
            clearOwner(*owner, quality);
            owner = nullptr;
        } else if (!policy) {
            policy = candidate;
        }
    }
    FeedbackContext feedbackContext(uint64_t id, uint64_t cycle)
    {
        FeedbackContext context;
        LookupStatus receiveStatus, qualityStatus;
        context.receive = accessOwner(receiveOwners, id, cycle, false,
                                      receiveStatus);
        context.quality = accessOwner(qualityOwners, id, cycle, true,
                                      qualityStatus);
        bool stale = false;
        bindOwner(context.receive, false, context.policy, stale);
        bindOwner(context.quality, true, context.policy, stale);
        if (stale)
            ++stats.staleEpoch;
        else if (!context.policy && receiveStatus == LookupStatus::Missing &&
                 qualityStatus == LookupStatus::Missing)
            ++stats.lostFeedback;
        return context;
    }
    void finishReceive(FeedbackContext &context, bool duplicateCache)
    {
        if (!context.receive)
            return;
        if (context.policy && (context.receive->flags & Received)) {
            Policy &policy = *context.policy;
            const bool pressured = context.receive->flags & Pressured;
            ++policy.duplicateResolved;
            policy.duplicateResident += duplicateCache;
            policy.duplicatePressure += pressured;
            stats.pressuredReceipts += pressured;
            if (policy.duplicateResolved == DuplicateWindow) {
                ++stats.duplicateWindows;
                if (policy.duplicateResident >= DuplicateThreshold &&
                    policy.duplicatePressure >= DuplicateMinPressure)
                    lower(policy);
                policy.duplicateResolved = 0;
                policy.duplicateResident = 0;
                policy.duplicatePressure = 0;
            }
        }
        clearOwner(*context.receive, false);
        context.receive = nullptr;
    }
    void releaseQuality(FeedbackContext &context)
    {
        if (context.quality)
            clearOwner(*context.quality, true);
        context.quality = nullptr;
    }
    void qualityOutcome(Policy &policy, bool timely)
    {
        ++policy.qualityKnown;
        policy.qualityTimely += timely;
        if (policy.qualityKnown < QualityWindow)
            return;
        ++stats.qualityWindows;
        const uint8_t timelyCount = policy.qualityTimely;
        policy.qualityKnown = policy.qualityTimely = 0;
        if (timelyCount <= QualityMaxTimelyForDowngrade) {
            policy.healthyWindows = 0;
            lower(policy);
        } else if (timelyCount >= QualityMinTimelyForRecovery) {
            if (policy.tail < 8 && ++policy.healthyWindows >=
                    QualityHealthyWindows)
                raise(policy);
        } else {
            policy.healthyWindows = 0;
        }
    }
    void lower(Policy &policy)
    {
        const uint8_t next = policy.tail == 8 ? 4 :
            policy.tail == 4 ? 2 : policy.tail == 2 ? 0 : 0;
        if (next == policy.tail)
            return;
        policy.tail = next;
        policy.healthyWindows = 0;
        if (!policy.tail)
            policy.probeCount = 0;
        ++stats.downgrades;
    }
    void raise(Policy &policy)
    {
        const uint8_t next = policy.tail == 0 ? 2 :
            policy.tail == 2 ? 4 : policy.tail == 4 ? 8 : 8;
        if (next == policy.tail)
            return;
        policy.tail = next;
        policy.healthyWindows = 0;
        ++stats.upgrades;
    }
};

} // namespace gem5::prefetch::temporal_tail

#endif // __MEM_CACHE_PREFETCH_TEMPORAL_TAIL_HH__
