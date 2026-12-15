#ifndef __MEM_CACHE_PREFETCH_XSSTREAM_HH__
#define __MEM_CACHE_PREFETCH_XSSTREAM_HH__

#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/compute/detail/lru_cache.hpp>

#include "base/sat_counter.hh"
#include "base/statistics.hh"
#include "base/types.hh"
#include "debug/XsStreamPrefetcher.hh"
#include "mem/cache/prefetch/associative_set.hh"
#include "mem/cache/prefetch/prefetch_filter.hh"
#include "mem/cache/prefetch/queued.hh"
#include "mem/packet.hh"
#include "params/XsStreamPrefetcher.hh"

namespace gem5
{
struct XsStreamPrefetcherParams;
GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{
class XsStreamPrefetcher : public Queued
{
  private:
    InsertRegionCallback insertRegion;

  protected:
    bool
    xsRtlPfFrameworkEnabled() const override
    {
        return static_cast<bool>(insertRegion);
    }

    const unsigned int regionSize;
    const int initialDepth;
    int depth;
    const bool enableAutoDepth;

    static constexpr unsigned DEPTH_WINDOW_DEMANDS = 4096;
    static constexpr unsigned DEPTH_MIN_SAMPLES = 128;
    static constexpr unsigned DEPTH_LOW_MATCH_PCT = 40;
    static constexpr unsigned DEPTH_HIGH_MATCH_PCT = 75;
    static constexpr unsigned DEPTH_LATE_PCT = 20;
    static constexpr unsigned DEPTH_CONFIRM_WINDOWS = 4;
    static constexpr unsigned DEPTH_COOLDOWN_WINDOWS = 2;

    unsigned demands = 0;
    unsigned useful = 0;
    unsigned unused = 0;
    unsigned lateMatches = 0;
    unsigned votes = 0;
    unsigned cooldown = 0;
    void updateDepth();

    bool enableL3StreamPre;
    const bool allowCrossRegion;
    const bool strictActive;
    const unsigned l2Depth;
    const unsigned l3Depth;
    const int l2Ratio = 2;
    const int l3Ratio = 3;
    const int L1BLKDEGREE = 2;
    const int L2BLKDEGREE = 4;
    const int L3BLKDEGREE = 8;
    const int BLOCKOFFST = 6;
    const int BITVECWIDTH = 128;
    const int REGIONBITS = 7;
    const int REGIONTAGOFFSET = 10;
    const int REGIONTAGNUM = 16;
    const int ACTIVETHRESHOLD = 12;
    const int LOWMASK = 0x3ff;
    const int HIGHMASK = 0x7ff;
    const int VADDRHASHOFFSET = 5;
    const int VADDRHASHOFFSETMASK = 0x1f;


    Addr tagAddress(Addr a) { return a >> REGIONTAGOFFSET; };
    Addr vaddrHash(Addr a)
    {
        int low = a & VADDRHASHOFFSETMASK;
        int mid = (a >> VADDRHASHOFFSET) & VADDRHASHOFFSETMASK;
        int high = (a >> (2 * VADDRHASHOFFSET)) & VADDRHASHOFFSETMASK;
        return low ^ mid ^ high;
    }
    Addr regionHashTag(Addr a)
    {
        int low = a & LOWMASK;
        int high = vaddrHash(a >> REGIONTAGOFFSET);
        return high << REGIONTAGOFFSET | low;
    }
    Addr tagOffset(Addr a) { return (a / blkSize) % REGIONTAGNUM; };

    class STREAMEntry : public TaggedEntry
    {
      public:
        Addr tag;
        Addr bitVec;
        bool active;
        int cnt;
        bool decrMode;
        ContextID contextId;
        STREAMEntry()
            : TaggedEntry(), tag(0), bitVec(0), active(false), cnt(0),
              decrMode(false), contextId(InvalidContextID)
        {}
    };
    AssociativeSet<STREAMEntry> stream_array;
    bool isActiveNeighbor(const STREAMEntry *entry) const;
    STREAMEntry *streamLookup(const PrefetchInfo &pfi, bool &in_active_page, bool &decr);
    void sendPFWithFilter(const PrefetchInfo &pfi, Addr addr, std::vector<AddrPriority> &addresses, int prio,
                          PrefetchSourceType src, int pf_degree, int ahead_level = -1, STREAMEntry *entry = nullptr);

  public:
    boost::compute::detail::lru_cache<Addr, Addr> *filter;
    XsStreamPrefetcher(const XsStreamPrefetcherParams &p);

    void onDemand()
    {
        if (enableAutoDepth && ++demands == DEPTH_WINDOW_DEMANDS)
            updateDepth();
    }
    void onUseful() { if (enableAutoDepth) ++useful; }
    void onUnused() { if (enableAutoDepth) ++unused; }
    void onLate() { if (enableAutoDepth) ++lateMatches; }

    /** Connect Stream to the parent's per-destination region arbiter. */
    void
    enableXsRtlPfFramework(InsertRegionCallback callback)
    {
        insertRegion = std::move(callback);
    }

    using Queued::calculatePrefetch;
    void calculatePrefetch(const PrefetchInfo &pfi,
                           std::vector<AddrPriority> &addresses) override;
};
}
}
#endif
