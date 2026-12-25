// Hardware-prefetch observations only. No cache probes which update the
// real tags, no feedback into training, and no additional timing events.
#include "mem/cache/prefetch_matrix.hh"

#include "base/logging.hh"
#include "base/trace.hh"
#include "debug/TPReplay.hh"
#include "mem/cache/cache_blk.hh"
#include "mem/cache/replacement_policies/base.hh"
#include "mem/cache/replacement_policies/replaceable_entry.hh"
#include "mem/cache/tags/base.hh"
#include "mem/cache/tags/indexing_policies/vipt_set_associative.hh"
#include "params/BaseCache.hh"
#include "sim/cur_tick.hh"

namespace gem5
{

using Count = statistics::units::Count;

static bool
traceTemporalSource(unsigned source)
{
    return source == PrefetchSourceType::TP ||
        source == PrefetchSourceType::TPL2;
}

static void
labelSources(std::initializer_list<statistics::Vector *> fields)
{
    for (auto *v : fields) {
        v->init(NUM_PF_SOURCES).flags(statistics::total);
        for (unsigned s = 0; s < NUM_PF_SOURCES; ++s)
            v->subname(s, prefetchSourceTypeName(s));
    }
}

// Paired trace-driven, write-allocate tag models. Both see the same
// admitted reads/writes, using immediate allocation on a reference miss.
// Compare two replays, never a timed hit with an instantaneous shadow hit.
struct PrefetchMatrix::Shadow
{
    struct Line : public ReplaceableEntry
    {
        uint64_t key = 0;
        bool valid = false;
    };

    replacement_policy::Base *rp;
    std::vector<Line> lines;
    std::vector<ReplacementCandidates> sets;
    // A physical line can reside in a virtually indexed alias set.
    std::unordered_map<uint64_t, Line *> byKey;

    Shadow(replacement_policy::Base *policy, unsigned n, unsigned assoc)
      : rp(policy), lines(n), sets(n / assoc)
    {
        for (unsigned i = 0; i < n; ++i) {
            auto &line = lines[i];
            line.setPosition(i / assoc, i % assoc);
            line.replacementData = rp->instantiateEntry();
            sets[i / assoc].push_back(&line);
        }
    }

    bool access(uint64_t key, unsigned set, PacketPtr pkt, bool fill,
                unsigned alloc_ways)
    {
        auto it = byKey.find(key);
        if (it != byKey.end()) {
            if (!fill)
                rp->touch(it->second->replacementData, pkt);
            return true;
        }
        const auto &all = sets.at(set);
        auto candidates = alloc_ways < all.size() ?
            ReplacementCandidates(all.begin(), all.begin() + alloc_ways) :
            ReplacementCandidates();
        auto *line = static_cast<Line *>(rp->getVictim(
            candidates.empty() ? all : candidates));
        if (line->valid) {
            byKey.erase(line->key);
            rp->invalidate(line->replacementData);
        }
        line->valid = true;
        line->key = key;
        byKey.emplace(key, line);
        rp->reset(line->replacementData, pkt);
        return false;
    }

    void invalidate(uint64_t key)
    {
        auto it = byKey.find(key);
        if (it != byKey.end()) {
            rp->invalidate(it->second->replacementData);
            it->second->valid = false;
            byKey.erase(it);
        }
    }
};

PrefetchMatrix::~PrefetchMatrix() = default;

PrefetchMatrix::Outcomes::Outcomes(statistics::Group *parent, const char *name)
  : statistics::Group(parent, name),
    ADD_STAT(filled, Count::get(), "Installed data responses including merged"),
    ADD_STAT(mergedFill, Count::get(), "Installs with non-prefetch targets"),
    ADD_STAT(failed, Count::get(), "Responses without a resident data block"),
    ADD_STAT(timely, Count::get(), "First data read hit a ready block"),
    ADD_STAT(lateMerged, Count::get(), "First data read joined a prefetch MSHR"),
    ADD_STAT(lateNotReady, Count::get(), "First read hit before data ready"),
    ADD_STAT(permission, Count::get(), "First read lacked access permission"),
    ADD_STAT(writeFirst, Count::get(), "Data write preceded any data read"),
    ADD_STAT(unusedEvicted, Count::get(), "Unused install replaced"),
    ADD_STAT(unusedInvalidated, Count::get(), "Unused install invalidated"),
    ADD_STAT(inFlight, Count::get(), "Sent without a response at dump"),
    ADD_STAT(resident, Count::get(), "Unused resident installs at dump"),
    ADD_STAT(other, Count::get(), "Non-data merge or superseded install")
{
    labelSources({&filled, &mergedFill, &failed, &timely, &lateMerged,
                  &lateNotReady, &permission, &writeFirst, &unusedEvicted,
                  &unusedInvalidated, &inFlight, &resident, &other});
}

PrefetchMatrix::PrefetchMatrix(statistics::Group *parent,
                               const BaseCacheParams &p, unsigned block_size)
  : statistics::Group(parent, "pfMatrix"),
    ADD_STAT(candidates, Count::get(), "Packets reaching cache issue checks"),
    ADD_STAT(allocated, Count::get(), "Local hardware prefetch MSHRs"),
    ADD_STAT(issued, Count::get(), "Accepted downstream prefetch sends"),
    ADD_STAT(snoop, Count::get(), "Upper snoop supplied a response"),
    ADD_STAT(cancelled, Count::get(), "Snoop squashes before send"),
    ADD_STAT(redundantCache, Count::get(), "Candidate found resident"),
    ADD_STAT(redundantMshr, Count::get(), "Candidate found in flight"),
    ADD_STAT(redundantWb, Count::get(), "Candidate found in write buffer"),
    ADD_STAT(waiting, Count::get(), "Allocated, awaiting issue at dump"),
    ADD_STAT(reads, Count::get(), "Accepted demand data reads"),
    ADD_STAT(writes, Count::get(), "Accepted demand data writes"),
    ADD_STAT(misses, Count::get(), "Accepted demand data misses incl. merges"),
    ADD_STAT(shadowReads, Count::get(), "Demand reads in paired tag replay"),
    ADD_STAT(replayMiss, Count::get(), "Read misses in full tag replay"),
    ADD_STAT(pollutionAll, Count::get(), "Full miss, no-prefetch hit"),
    ADD_STAT(benefitAll, Count::get(), "Full hit, no-prefetch miss"),
    ADD_STAT(pollutionSelected, Count::get(), "Full miss, background hit"),
    ADD_STAT(benefitSelected, Count::get(), "Full hit, background miss"),
    ADD_STAT(shadowCount, Count::get(), "Number of independent tag replays"),
    roi(this, "roi"), carry(this, "carry"), blockSize(block_size),
    tags(p.tags), index(tags->getIndexingPolicy()),
    vipt(dynamic_cast<const VIPTSetAssociative *>(index) != nullptr),
    assoc(p.assoc)
{
    labelSources({&candidates, &allocated, &issued, &snoop, &cancelled,
                  &redundantCache, &redundantMshr, &redundantWb, &waiting});
    for (const auto &name : p.pf_matrix_exclude) {
        unsigned s = 0;
        while (s < NUM_PF_SOURCES && name != prefetchSourceTypeName(s))
            ++s;
        fatal_if(s == NUM_PF_SOURCES, "Unknown prefetch source %s", name);
        exclude[s] = true;
    }
    fatal_if(!p.pf_matrix_rp.empty() &&
             p.pf_matrix_rp.size() != (p.pf_matrix_exclude.empty() ? 2 : 3),
             "Wrong shadow policy count");
    for (auto *rp : p.pf_matrix_rp) {
        fatal_if(!rp || rp == p.replacement_policy,
                 "A shadow needs its own replacement policy");
        shadows.push_back(std::make_unique<Shadow>(
            rp, p.size / block_size, p.assoc));
    }
}

uint64_t
PrefetchMatrix::key(Addr addr, bool secure) const
{
    return (addr / blockSize) * 2 + secure;
}

void
PrefetchMatrix::replay(PacketPtr pkt, int source)
{
    if (shadows.empty())
        return;
    const Addr addr = pkt->getAddr();
    const Addr idx = vipt && pkt->req->hasVaddr() ? pkt->req->getVaddr() : addr;
    const unsigned set = index->extractSet(idx);
    const auto k = key(addr, pkt->isSecure());
    // Share the observed data-way budget across all replays. In particular,
    // excluding PRISM requests does not remove its LLC metadata reservation.
    const int ways = tags->getWayAllocationMax();
    panic_if(ways <= 0 || unsigned(ways) > assoc, "Invalid shadow way budget");
    const bool full = shadows[0]->access(k, set, pkt, source >= 0, ways);
    if (source >= 0) {
        if (shadows.size() == 3 && !exclude[source])
            shadows[2]->access(k, set, pkt, true, ways);
        return;
    }
    const bool none = shadows[1]->access(k, set, pkt, false, ways);
    const bool background = shadows.size() == 3 ?
        shadows[2]->access(k, set, pkt, false, ways) : full;
    if (pkt->isRead()) {
        shadowReads++;
        replayMiss += !full;
        pollutionAll += !full && none;
        benefitAll += full && !none;
        pollutionSelected += !full && background;
        benefitSelected += full && !background;
    }
}

void
PrefetchMatrix::allocate(MSHR *mshr, PacketPtr pkt)
{
    const auto &metadata = pkt->req->getXsMetadata();
    const unsigned s = metadata.prefetchSource;
    panic_if(s >= NUM_PF_SOURCES || pending.count(mshr),
             "Invalid prefetch MSHR reuse or source");
    Life life;
    life.source = s;
    life.candidateId = metadata.prefetchCandidateId;
    pending.emplace(mshr, life);
    allocated[s]++;
    candidates[s]++;
    if (traceTemporalSource(s)) {
        DPRINTFR(TPReplay,
                "ev=matrix_alloc tick=%llu src=%s cid=%llu line=%llu "
                "addr=%#llx\n",
                (unsigned long long)curTick(), prefetchSourceTypeName(s),
                (unsigned long long)life.candidateId,
                (unsigned long long)(pkt->getAddr() / blockSize),
                (unsigned long long)pkt->getAddr());
    }
}

void
PrefetchMatrix::duplicate(unsigned s, Duplicate reason, uint64_t candidateId)
{
    candidates[s]++;
    const char *reasonName = "wb";
    if (reason == CacheHit) {
        redundantCache[s]++;
        reasonName = "cache";
    } else if (reason == MshrHit) {
        redundantMshr[s]++;
        reasonName = "mshr";
    } else {
        redundantWb[s]++;
    }
    if (traceTemporalSource(s)) {
        DPRINTFR(TPReplay,
                "ev=matrix_dup tick=%llu src=%s cid=%llu reason=%s\n",
                (unsigned long long)curTick(), prefetchSourceTypeName(s),
                (unsigned long long)candidateId, reasonName);
    }
}

void
PrefetchMatrix::sent(MSHR *mshr, bool via_snoop)
{
    auto it = pending.find(mshr);
    if (it == pending.end() || it->second.sent)
        return;
    auto &x = it->second;
    if (via_snoop) {
        snoop[x.source]++;
        pending.erase(it);
        return;
    }
    x.sent = true;
    issued[x.source]++;
    if (traceTemporalSource(x.source)) {
        DPRINTFR(TPReplay,
                "ev=matrix_send tick=%llu src=%s cid=%llu consumed=%u\n",
                (unsigned long long)curTick(),
                prefetchSourceTypeName(x.source),
                (unsigned long long)x.candidateId, unsigned(x.consumed));
    }
    if (x.consumed)
        roi.other[x.source]++; // Demand already present before send.
}

void
PrefetchMatrix::squash(MSHR *mshr)
{
    auto it = pending.find(mshr);
    if (it != pending.end()) {
        if (traceTemporalSource(it->second.source)) {
            DPRINTFR(TPReplay,
                    "ev=matrix_cancel tick=%llu src=%s cid=%llu sent=%u\n",
                    (unsigned long long)curTick(),
                    prefetchSourceTypeName(it->second.source),
                    (unsigned long long)it->second.candidateId,
                    unsigned(it->second.sent));
        }
        cancelled[it->second.source]++;
        pending.erase(it);
    }
}

void
PrefetchMatrix::complete(MSHR *mshr, PacketPtr pkt, CacheBlk *blk, bool pure)
{
    auto it = pending.find(mshr);
    if (it == pending.end())
        return;
    const Life x = it->second;
    pending.erase(it);
    panic_if(!x.sent, "Prefetch response before successful send");
    if (traceTemporalSource(x.source)) {
        DPRINTFR(TPReplay,
                "ev=matrix_fill tick=%llu src=%s cid=%llu ok=%u merged=%u "
                "consumed=%u line=%llu\n",
                (unsigned long long)curTick(),
                prefetchSourceTypeName(x.source),
                (unsigned long long)x.candidateId, unsigned(bool(blk)),
                unsigned(bool(blk) && !pure), unsigned(x.consumed),
                (unsigned long long)(pkt ? pkt->getAddr() / blockSize : 0));
    }
    auto &stats = cohort(x);
    if (!blk) {
        stats.failed[x.source]++;
        return;
    }
    stats.filled[x.source]++;
    if (!pure)
        stats.mergedFill[x.source]++;
    if (x.consumed)
        return;
    if (!pure) {
        stats.other[x.source]++;
        return;
    }
    replay(pkt, x.source);
    auto old = resident.find(blk);
    if (old != resident.end())
        cohort(old->second).other[old->second.source]++;
    resident[blk] = x;
}

void
PrefetchMatrix::demand(PacketPtr pkt, CacheBlk *blk, MSHR *mshr, bool hit)
{
    if (!pkt->isDemand() || pkt->cmd == MemCmd::StorePFTrain ||
        pkt->req->isInstFetch() || pkt->req->isPrefetch() ||
        pkt->req->isUncacheable() || pkt->req->isCacheMaintenance())
        return;
    reads += pkt->isRead();
    writes += pkt->isWrite();
    misses += !hit;
    replay(pkt, -1);
    const auto it = pending.find(mshr);
    if (it != pending.end()) {
        auto &x = it->second;
        if (x.consumed)
            return;
        x.consumed = true;
        if (x.sent) {
            if (pkt->isRead())
                cohort(x).lateMerged[x.source]++;
            else
                cohort(x).writeFirst[x.source]++;
        }
        if (traceTemporalSource(x.source)) {
            const char *reason = x.sent ?
                (pkt->isRead() ? "late_merged" : "write_first") :
                (pkt->isRead() ? "pre_send_read" : "pre_send_write");
            DPRINTFR(TPReplay,
                    "ev=matrix_demand tick=%llu src=%s cid=%llu class=%s "
                    "hit=0 ready=0 line=%llu addr=%#llx\n",
                    (unsigned long long)curTick(),
                    prefetchSourceTypeName(x.source),
                    (unsigned long long)x.candidateId, reason,
                    (unsigned long long)(pkt->getAddr() / blockSize),
                    (unsigned long long)pkt->getAddr());
        }
        return;
    }
    auto line = resident.find(blk);
    if (line == resident.end())
        return;
    const auto x = line->second;
    resident.erase(line);
    auto &stats = cohort(x);
    const char *reason;
    if (!pkt->isRead()) {
        stats.writeFirst[x.source]++;
        reason = "write_first";
    } else if (!hit) {
        stats.permission[x.source]++;
        reason = "permission";
    } else if (blk->getWhenReady() > curTick()) {
        stats.lateNotReady[x.source]++;
        reason = "late_not_ready";
    } else {
        stats.timely[x.source]++;
        reason = "timely";
    }
    if (traceTemporalSource(x.source)) {
        DPRINTFR(TPReplay,
                "ev=matrix_demand tick=%llu src=%s cid=%llu class=%s hit=%u "
                "ready=%u line=%llu addr=%#llx\n",
                (unsigned long long)curTick(),
                prefetchSourceTypeName(x.source),
                (unsigned long long)x.candidateId, reason, unsigned(hit),
                unsigned(blk->getWhenReady() <= curTick()),
                (unsigned long long)(pkt->getAddr() / blockSize),
                (unsigned long long)pkt->getAddr());
    }
}

void
PrefetchMatrix::evict(CacheBlk *blk)
{
    replacing = blk;
}

void
PrefetchMatrix::invalidate(CacheBlk *blk, Addr addr)
{
    const bool replacement = replacing == blk;
    replacing = nullptr;
    if (!replacement) {
        for (auto &shadow : shadows)
            shadow->invalidate(key(addr, blk->isSecure()));
    }
    auto it = resident.find(blk);
    if (it != resident.end()) {
        const auto x = it->second;
        if (replacement)
            cohort(x).unusedEvicted[x.source]++;
        else
            cohort(x).unusedInvalidated[x.source]++;
        if (traceTemporalSource(x.source)) {
            DPRINTFR(TPReplay,
                    "ev=matrix_unused tick=%llu src=%s cid=%llu class=%s "
                    "line=%llu addr=%#llx\n",
                    (unsigned long long)curTick(),
                    prefetchSourceTypeName(x.source),
                    (unsigned long long)x.candidateId,
                    replacement ? "unused_evicted" : "unused_invalidated",
                    (unsigned long long)(addr / blockSize),
                    (unsigned long long)addr);
        }
        resident.erase(it);
    }
}

void
PrefetchMatrix::resetStats()
{
    statistics::Group::resetStats();
    for (auto &entry : pending)
        entry.second.carry = entry.second.sent;
    for (auto &entry : resident)
        entry.second.carry = true;
}

void
PrefetchMatrix::preDumpStats()
{
    statistics::Group::preDumpStats();
    shadowCount = shadows.size();
    for (unsigned s = 0; s < NUM_PF_SOURCES; ++s) {
        waiting[s] = 0;
        roi.inFlight[s] = 0;
        carry.inFlight[s] = 0;
        roi.resident[s] = 0;
        carry.resident[s] = 0;
    }
    for (const auto &entry : pending) {
        const auto &x = entry.second;
        if (x.sent)
            cohort(x).inFlight[x.source]++;
        else
            waiting[x.source]++;
    }
    for (const auto &entry : resident)
        cohort(entry.second).resident[entry.second.source]++;
}

} // namespace gem5
