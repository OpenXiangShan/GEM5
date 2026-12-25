// Passive, per-Classic-cache hardware prefetch accounting.
#ifndef __MEM_CACHE_PREFETCH_MATRIX_HH__
#define __MEM_CACHE_PREFETCH_MATRIX_HH__

#include <array>
#include <memory>
#include <unordered_map>
#include <vector>

#include "base/statistics.hh"
#include "mem/packet.hh"

namespace gem5
{

class CacheBlk;
class MSHR;
class BaseIndexingPolicy;
class BaseTags;
struct BaseCacheParams;

class PrefetchMatrix : public statistics::Group
{
  public:
    enum Duplicate { CacheHit, MshrHit, WbHit };
    PrefetchMatrix(statistics::Group *parent, const BaseCacheParams &p,
                   unsigned block_size);
    ~PrefetchMatrix() override;
    void allocate(MSHR *mshr, PacketPtr pkt);
    void duplicate(unsigned src, Duplicate reason, uint64_t candidateId);
    void sent(MSHR *mshr, bool snoop);
    void squash(MSHR *mshr);
    void complete(MSHR *mshr, PacketPtr pkt, CacheBlk *blk, bool pure);
    void demand(PacketPtr pkt, CacheBlk *blk, MSHR *mshr, bool hit);
    void evict(CacheBlk *blk);
    void invalidate(CacheBlk *blk, Addr addr);
    void resetStats() override;
    void preDumpStats() override;

  private:
    struct Shadow;
    // One outcome per accepted send. A reset preserves pending requests
    // and shadow tags but charges pre-reset sends to a separate cohort.
    struct Outcomes : public statistics::Group
    {
        Outcomes(statistics::Group *parent, const char *name);
        statistics::Vector filled, mergedFill, failed, timely, lateMerged,
            lateNotReady, permission, writeFirst, unusedEvicted,
            unusedInvalidated, inFlight, resident, other;
    };
    struct Life
    {
        unsigned source;
        bool sent = false;
        bool carry = false;
        bool consumed = false;
        uint64_t candidateId = 0;
    };
    statistics::Vector candidates, allocated, issued, snoop, cancelled,
        redundantCache, redundantMshr, redundantWb, waiting;
    statistics::Scalar reads, writes, misses, shadowReads,
        replayMiss, pollutionAll, benefitAll, pollutionSelected,
        benefitSelected, shadowCount;
    Outcomes roi, carry;
    Outcomes &cohort(const Life &x) { return x.carry ? carry : roi; }

    const unsigned blockSize;
    const BaseTags *tags;
    const BaseIndexingPolicy *index;
    const bool vipt;
    const unsigned assoc;
    std::array<bool, NUM_PF_SOURCES> exclude{};
    std::vector<std::unique_ptr<Shadow>> shadows;
    std::unordered_map<MSHR *, Life> pending;
    std::unordered_map<CacheBlk *, Life> resident;
    CacheBlk *replacing = nullptr;
    uint64_t key(Addr addr, bool secure) const;
    void replay(PacketPtr pkt, int source);
};

} // namespace gem5
#endif
