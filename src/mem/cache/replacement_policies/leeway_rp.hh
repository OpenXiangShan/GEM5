// Copyright (c) 2026 Institute of Computing Technology, CAS
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __MEM_CACHE_REPLACEMENT_POLICIES_LEEWAY_RP_HH__
#define __MEM_CACHE_REPLACEMENT_POLICIES_LEEWAY_RP_HH__

#include <array>
#include <cstdint>
#include <functional>
#include <random>
#include <vector>

#include "base/statistics.hh"
#include "mem/cache/replacement_policies/base.hh"

namespace gem5
{

struct LeewayRPParams;

namespace replacement_policy
{

/** LRU-stack variant of Leeway for classic set-associative L2 caches. */
class Leeway : public Base
{
  public:
    using Params = LeewayRPParams;
    using L1CopyProbe = std::function<bool(const ReplaceableEntry *)>;
    explicit Leeway(const Params &p);

    void bindCache(unsigned num_sets, unsigned assoc);
    void bindEntry(ReplaceableEntry &entry);
    void setL1CopyProbe(L1CopyProbe probe);
    void startup() override;

    void observe(const PacketPtr pkt, unsigned set, bool hit);
    void observeEviction(const std::shared_ptr<ReplacementData> &data);

    void invalidate(const std::shared_ptr<ReplacementData> &data) override;
    void touch(const std::shared_ptr<ReplacementData> &data,
               const PacketPtr pkt) override;
    void touch(const std::shared_ptr<ReplacementData> &data) const override;
    void reset(const std::shared_ptr<ReplacementData> &data,
               const PacketPtr pkt) override;
    void reset(const std::shared_ptr<ReplacementData> &data) const override;
    ReplaceableEntry *getVictim(
        const ReplacementCandidates &candidates) const override;
    ReplaceableEntry *getVictim(const ReplacementCandidates &candidates,
                                const PacketPtr pkt) const;
    std::shared_ptr<ReplacementData> instantiateEntry() override;

  private:
    enum Policy : unsigned { Rop, Bop, NumPolicies };
    enum Signature : unsigned { NoSig, PrefetchSig, WritebackSig, SpecialSigs };
    static constexpr unsigned TableSize = 1 << 14;
    static constexpr int NoReuse = -1;
    static constexpr unsigned LeaderWindow = 100000;

    struct Prediction
    {
        int distance;
        int direction = 0;
        unsigned confidence = 0;
    };

    struct Entry : ReplacementData
    {
        unsigned set = 0;
        bool valid = false;
        int age = 0;
        int predicted = 0;
        int observed = NoReuse;
        unsigned signature = NoSig;
        Policy policy = Rop;
    };

    struct Set
    {
        Policy leader = NumPolicies;
        std::vector<Entry *> ways;
    };

    struct Sample
    {
        unsigned accesses = 0;
        unsigned misses = 0;
    };

    const bool enableBypass;
    const bool l1CopyProtection;
    L1CopyProbe l1CopyProbe;
    int maxDistance = 0;
    std::vector<Set> sets;
    std::vector<std::array<Prediction, NumPolicies>> table;
    std::array<Sample, NumPolicies> samples{};
    Policy follower = Rop;
    mutable std::array<std::minstd_rand0, NumPolicies> bypassRng;

    struct LeewayStats : statistics::Group
    {
        explicit LeewayStats(statistics::Group *parent);

        statistics::Vector leaderAccesses;
        statistics::Vector leaderMisses;
        statistics::Vector trainings;
        statistics::Scalar deadVictims;
        statistics::Scalar lruVictims;
        statistics::Scalar l1CopyChecks;
        statistics::Scalar l1CopyProtectedDead;
        statistics::Scalar l1CopyLruFallbacks;
        statistics::Scalar bypasses;
        statistics::Scalar followerSwitches;
    };
    mutable LeewayStats stats;

    static bool isPrefetch(const PacketPtr pkt);
    static bool isWriteback(const PacketPtr pkt);
    static unsigned signature(const PacketPtr pkt);
    Policy policyFor(const Set &set, unsigned sig) const;
    bool shouldBypass(const Set &set, const PacketPtr pkt) const;
    void promote(Entry &entry) const;
};

} // namespace replacement_policy
} // namespace gem5

#endif // __MEM_CACHE_REPLACEMENT_POLICIES_LEEWAY_RP_HH__
