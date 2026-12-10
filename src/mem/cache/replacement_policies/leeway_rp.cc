// Copyright (c) 2026 Institute of Computing Technology, CAS
// SPDX-License-Identifier: BSD-3-Clause

#include "mem/cache/replacement_policies/leeway_rp.hh"

#include <algorithm>
#include <cassert>
#include <numeric>

#include "base/logging.hh"
#include "params/LeewayRP.hh"

namespace gem5
{
namespace replacement_policy
{

namespace
{

// Faldu and Grot, PACT 2017. CRC2 uses this seed for leader selection and
// for the occasional allocation of a bypass candidate in a leader set.
constexpr unsigned Seed = 15485863;

} // anonymous namespace

Leeway::Leeway(const Params &p)
    : Base(p), enableBypass(p.enable_bypass),
      l1CopyProtection(p.l1_copy_protection), stats(this)
{
    for (auto &rng : bypassRng)
        rng.seed(Seed);
}

void
Leeway::setL1CopyProbe(L1CopyProbe probe)
{
    fatal_if(l1CopyProbe || !probe, "%s: invalid L1-copy probe binding", name());
    l1CopyProbe = std::move(probe);
}

void
Leeway::bindCache(unsigned num_sets, unsigned assoc)
{
    fatal_if(!sets.empty(), "%s: Leeway cannot be shared by tag stores", name());
    fatal_if(num_sets == 0 || assoc == 0, "%s: invalid cache geometry", name());

    maxDistance = std::max(0, static_cast<int>(assoc) - 2);
    table.resize(TableSize, {Prediction{maxDistance}, Prediction{maxDistance}});
    sets.resize(num_sets);
    for (auto &set : sets)
        set.ways.resize(assoc);

    // CRC2 assigns 64 sets per policy for 2048 sets. Scale to the local
    // slice, with one leader for each policy when there are at least two sets.
    const unsigned leaders = std::min(num_sets / 2, std::max(1u, num_sets / 32));
    std::vector<unsigned> order(num_sets);
    std::iota(order.begin(), order.end(), 0);
    std::minstd_rand0 rng(Seed);
    std::shuffle(order.begin(), order.end(), rng);
    for (unsigned i = 0; i < leaders; ++i) {
        sets[order[i]].leader = Rop;
        sets[order[i + leaders]].leader = Bop;
    }
}

void
Leeway::bindEntry(ReplaceableEntry &entry)
{
    auto *data = static_cast<Entry *>(entry.replacementData.get());
    data->set = entry.getSet();
    sets[data->set].ways[entry.getWay()] = data;
}

void
Leeway::startup()
{
    Base::startup();
    fatal_if(sets.empty(),
             "%s: Leeway requires BaseSetAssoc tags with SetAssociative "
             "indexing", name());
}

bool
Leeway::isPrefetch(const PacketPtr pkt)
{
    return pkt && !pkt->isSamplerDemand() &&
           ((pkt->req && pkt->req->isPrefetch()) || pkt->cmd.isPrefetch());
}

bool
Leeway::isWriteback(const PacketPtr pkt)
{
    return pkt && (pkt->isWriteback() || pkt->cmd == MemCmd::WriteClean);
}

unsigned
Leeway::signature(const PacketPtr pkt)
{
    if (isWriteback(pkt))
        return WritebackSig;
    if (isPrefetch(pkt))
        return PrefetchSig;
    if (!pkt || !pkt->req || !pkt->req->hasPC())
        return NoSig;

    // RISC-V PCs are at least halfword-aligned. Use the low 14 bits of the
    // halfword address and reserve the first three indices for special cases.
    const unsigned sig = (pkt->req->getPC() >> 1) % TableSize;
    return sig < SpecialSigs ? sig + SpecialSigs : sig;
}

Leeway::Policy
Leeway::policyFor(const Set &set, unsigned sig) const
{
    if (sig == PrefetchSig || sig == WritebackSig)
        return Bop;
    return set.leader == NumPolicies ? follower : set.leader;
}

void
Leeway::observe(const PacketPtr pkt, unsigned set, bool hit)
{
    const auto policy = sets[set].leader;
    if (policy == NumPolicies || !pkt->isDemand() || isPrefetch(pkt))
        return;

    auto &sample = samples[policy];
    ++stats.leaderAccesses[policy];
    ++sample.accesses;
    if (!hit) {
        ++stats.leaderMisses[policy];
        ++sample.misses;
    }

    if (sample.accesses < LeaderWindow)
        return;

    // Compare demand miss rates because gem5 tag lookups can be unevenly
    // distributed between the sampled sets in an individual slice.
    const auto &rop = samples[Rop];
    const auto &bop = samples[Bop];
    if (rop.accesses && bop.accesses) {
        const uint64_t rop_misses = uint64_t(rop.misses) * bop.accesses;
        const uint64_t bop_misses = uint64_t(bop.misses) * rop.accesses;
        if (rop_misses != bop_misses) {
            const Policy winner = rop_misses < bop_misses ? Rop : Bop;
            if (winner != follower)
                ++stats.followerSwitches;
            follower = winner;
        }
    }
    samples = {};
}

void
Leeway::observeEviction(const std::shared_ptr<ReplacementData> &data)
{
    const auto &entry = *static_cast<const Entry *>(data.get());
    if (entry.signature == NoSig)
        return;

    ++stats.trainings[entry.policy];
    auto &prediction = table[entry.signature][entry.policy];
    if (entry.observed == prediction.distance) {
        prediction.confidence = 0;
        return;
    }

    const int direction = entry.observed > prediction.distance ? 1 : -1;
    if (direction != prediction.direction) {
        prediction.direction = direction;
        prediction.confidence = 0;
    }

    // ROP readily extends the live window, BOP readily shortens it.
    const bool aggressive = (entry.policy == Rop) == (direction > 0);
    if (++prediction.confidence >= (aggressive ? 1 : 7)) {
        prediction.distance = entry.observed;
        prediction.confidence = 0;
    }
}

void
Leeway::promote(Entry &entry) const
{
    for (auto *peer : sets[entry.set].ways) {
        if (peer->valid && peer->age < entry.age)
            ++peer->age;
    }
    entry.age = 0;
}

void
Leeway::invalidate(const std::shared_ptr<ReplacementData> &data)
{
    auto &entry = *static_cast<Entry *>(data.get());
    if (entry.valid) {
        for (auto *peer : sets[entry.set].ways) {
            if (peer->valid && peer->age > entry.age)
                --peer->age;
        }
    }
    entry.valid = false;
    entry.signature = NoSig;
}

void
Leeway::touch(const std::shared_ptr<ReplacementData> &data, const PacketPtr pkt)
{
    if (!pkt || (!isWriteback(pkt) && !pkt->isEviction()))
        touch(data);
}

void
Leeway::touch(const std::shared_ptr<ReplacementData> &data) const
{
    auto &entry = *static_cast<Entry *>(data.get());
    const int distance = std::min(entry.age, maxDistance);
    entry.observed = std::max(entry.observed, distance);
    entry.predicted = std::max(entry.predicted, distance);
    promote(entry);
}

void
Leeway::reset(const std::shared_ptr<ReplacementData> &data, const PacketPtr pkt)
{
    reset(data);
    auto &entry = *static_cast<Entry *>(data.get());
    const auto &set = sets[entry.set];
    const unsigned sig = signature(pkt);
    if (sig == NoSig)
        return;

    entry.policy = policyFor(set, sig);
    entry.predicted = table[sig][entry.policy].distance;
    if (set.leader != NumPolicies)
        entry.signature = sig;
}

void
Leeway::reset(const std::shared_ptr<ReplacementData> &data) const
{
    auto &entry = *static_cast<Entry *>(data.get());
    assert(!entry.valid);
    entry.age = sets[entry.set].ways.size();
    entry.predicted = maxDistance;
    entry.observed = NoReuse;
    entry.signature = NoSig;
    promote(entry);
    entry.valid = true;
}

bool
Leeway::shouldBypass(const Set &set, const PacketPtr pkt) const
{
    // Use the classic cache's temporary fill path for ordinary read data.
    // Ownership transfers, atomic operations and writebacks must allocate.
    if (!enableBypass || !pkt || !pkt->req || !pkt->isRead() ||
        !pkt->isResponse() || !pkt->hasData() || pkt->isInvalidate() ||
        pkt->cacheResponding() || pkt->req->isLLSC() ||
        pkt->req->isLockedRMW() || pkt->req->isAtomic() ||
        pkt->cmd == MemCmd::UpgradeFailResp) {
        return false;
    }

    const unsigned sig = signature(pkt);
    if (sig == NoSig)
        return false;
    const Policy policy = policyFor(set, sig);
    const auto &prediction = table[sig][policy];
    if (prediction.distance != NoReuse || prediction.confidence != 0)
        return false;

    if (set.leader == NumPolicies)
        return true;
    const unsigned allocation_chance = policy == Rop ? 1 : 3;
    return std::uniform_int_distribution<unsigned>(1, 100)(bypassRng[policy])
           > allocation_chance;
}

ReplaceableEntry *
Leeway::getVictim(const ReplacementCandidates &candidates) const
{
    return getVictim(candidates, nullptr);
}

ReplaceableEntry *
Leeway::getVictim(const ReplacementCandidates &candidates,
                  const PacketPtr pkt) const
{
    assert(!candidates.empty());
    ReplaceableEntry *oldest = nullptr;
    int oldest_age = -1;
    for (auto *candidate : candidates) {
        const auto &entry = *static_cast<const Entry *>(
            candidate->replacementData.get());
        if (!entry.valid)
            return candidate;
        if (entry.age > oldest_age) {
            oldest = candidate;
            oldest_age = entry.age;
        }
    }

    if (shouldBypass(sets[candidates.front()->getSet()], pkt)) {
        ++stats.bypasses;
        return nullptr;
    }

    ReplaceableEntry *dead = nullptr;
    int shortest = maxDistance;
    bool protected_dead = false;
    for (auto *candidate : candidates) {
        const auto &entry = *static_cast<const Entry *>(
            candidate->replacementData.get());
        if (entry.predicted >= maxDistance || entry.age <= entry.predicted)
            continue;
        if (l1CopyProtection && l1CopyProbe) {
            ++stats.l1CopyChecks;
            if (l1CopyProbe(candidate)) {
                ++stats.l1CopyProtectedDead;
                protected_dead = true;
                continue;
            }
        }
        if (entry.predicted < shortest) {
            dead = candidate;
            shortest = entry.predicted;
        }
    }

    if (dead) {
        ++stats.deadVictims;
        return dead;
    }
    if (protected_dead)
        ++stats.l1CopyLruFallbacks;
    ++stats.lruVictims;
    return oldest;
}

std::shared_ptr<ReplacementData>
Leeway::instantiateEntry()
{
    return std::make_shared<Entry>();
}

Leeway::LeewayStats::LeewayStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(leaderAccesses, "Demand tag lookups in Leeway leader sets"),
      ADD_STAT(leaderMisses, "Demand tag misses in Leeway leader sets"),
      ADD_STAT(trainings, "Live-distance updates from committed evictions"),
      ADD_STAT(deadVictims, "Victims selected by live-distance prediction"),
      ADD_STAT(lruVictims, "Victims selected by LRU fallback"),
      ADD_STAT(l1CopyChecks, "Predicted-dead candidates checked against L1 tags"),
      ADD_STAT(l1CopyProtectedDead,
               "Predicted-dead candidates protected by resident L1 copies"),
      ADD_STAT(l1CopyLruFallbacks,
               "LRU fallbacks when every predicted-dead candidate has an L1 copy"),
      ADD_STAT(bypasses, "Full-set fill attempts bypassed by Leeway"),
      ADD_STAT(followerSwitches, "Changes to the follower-set policy")
{
    leaderAccesses.init(NumPolicies).subname(Rop, "rop").subname(Bop, "bop");
    leaderMisses.init(NumPolicies).subname(Rop, "rop").subname(Bop, "bop");
    trainings.init(NumPolicies).subname(Rop, "rop").subname(Bop, "bop");
}

} // namespace replacement_policy
} // namespace gem5
