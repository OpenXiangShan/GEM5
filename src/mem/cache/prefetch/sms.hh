//
// Created by linjiawei on 22-8-27.
//

#ifndef GEM5_SMS_HH
#define GEM5_SMS_HH

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include <boost/compute/detail/lru_cache.hpp>

#include "base/sat_counter.hh"
#include "base/statistics.hh"
#include "base/types.hh"
#include "mem/cache/prefetch/associative_set.hh"
#include "mem/cache/prefetch/berti.hh"
#include "mem/cache/prefetch/bop.hh"
#include "mem/cache/prefetch/cmc.hh"
#include "mem/cache/prefetch/ipcp.hh"
#include "mem/cache/prefetch/lldp.hh"
#include "mem/cache/prefetch/opt.hh"
#include "mem/cache/prefetch/prefetch_filter.hh"
#include "mem/cache/prefetch/queued.hh"
#include "mem/cache/prefetch/signature_path.hh"
#include "mem/cache/prefetch/stride.hh"
#include "mem/cache/prefetch/xs_stream.hh"
#include "mem/cache/prefetch/xs_stride.hh"
#include "mem/cache/tags/tagged_entry.hh"
#include "mem/packet.hh"
#include "params/XSCompositePrefetcher.hh"

namespace gem5
{
struct XSCompositePrefetcherParams;
class BaseIndexingPolicy;
namespace replacement_policy { class Base; }

GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

class XSCompositePrefetcher : public Queued
{
  protected:
    const unsigned int regionSize;
    const unsigned int regionBlks;

    const bool enableTrainFilter;  // Enable TrainFilter for ROB-order training

    bool useTrainingBuffer() const override { return enableTrainFilter; }

    Addr regionAddress(Addr a) { return a / regionSize; };

    Addr regionOffset(Addr a) { return (a / blkSize) % regionBlks; }


    // active generation table
    class ACTEntry : public TaggedEntry
    {
      public:
        Addr pc;
        Addr regionAddr;
        ContextID contextId;
        uint64_t regionBits;
        bool inBackwardMode;
        uint8_t accessCount;
        uint64_t regionOffset;
        uint32_t depth;
        SatCounter8 lateConf;
        bool hasIncreasedPht;
        uint64_t phtUpdatedBits;
        ACTEntry(const SatCounter8 &conf)
            : TaggedEntry(),
              pc(~(0UL)),
              regionAddr(0),
              contextId(InvalidContextID),
              regionBits(0),
              inBackwardMode(false),
              accessCount(0),
              regionOffset(0),
              depth(0),
              lateConf(4, 7),
              hasIncreasedPht(false),
              phtUpdatedBits(0)
        {
        }
        bool inActivePage(unsigned region_blocks) {
            return accessCount > region_blocks / 4 * 3;
        }
        void _setSecure(bool is_secure) {
            if (is_secure) TaggedEntry::setSecure();
        }
    };

    AssociativeSet<ACTEntry> act;

    class ReACTEntry : public TaggedEntry
    {
      public:
        Addr pc;
        Addr regionAddr;
        ContextID contextId;
        ReACTEntry()
            : TaggedEntry(), pc(0), regionAddr(0),
              contextId(InvalidContextID)
        {}
        void _setSecure(bool is_secure) {
            if (is_secure) TaggedEntry::setSecure();
        }
    };
    AssociativeSet<ReACTEntry> re_act;

    const bool streamPFAhead;

    ACTEntry *actLookup(const PrefetchInfo &pfi, bool &in_active_page, bool &alloc_new_region, bool &is_first_shot);

    const unsigned streamDepthStep{4};  // # block changed in one step

    void updatePht(ACTEntry *act_entry, Addr region_addr,bool re_act_mode,bool signal_update,Addr region_offset_now);
    void updatePhtLegacy(ACTEntry *act_entry, Addr region_addr,
                         bool re_act_mode, bool early_update,
                         Addr region_offset_now);

    // pattern history table
    class PhtEntry : public TaggedEntry
    {
      public:
        std::vector<SatCounter8> hist;
        Addr pc;
        ContextID contextId;
        PhtEntry(const size_t sz, const SatCounter8 &conf)
            : TaggedEntry(), hist(sz, conf),
              contextId(InvalidContextID)
        {
        }
    };

    void resetPhtEntry(PhtEntry *pht_entry, const ACTEntry *act_entry);
    bool regionOffsetToHistIdx(unsigned trigger_offset, unsigned offset,
                               uint8_t &hist_idx) const;
    void updateInRegionPhtOffsets(ACTEntry *act_entry, PhtEntry *pht_entry,
                                  bool is_eviction, bool re_act_mode);
    void updateNeighborPhtOnEvict(ACTEntry *act_entry, PhtEntry *pht_entry,
                                  bool re_act_mode);

    AssociativeSet<PhtEntry> pht;

    const bool phtPFAhead;
    const int phtPFLevel;
    const bool enableSmsDynamicPrefetchLevel;
    const unsigned smsPhtHighConfThreshold;
    const unsigned smsPhtMediumConfThreshold;
    const unsigned smsPhtLowConfThreshold;

    Addr pcHash(Addr pc) { return pc >> 1; }

    Addr phtHash(Addr pc, Addr region_offset) { return pc >> 1; }

    bool phtLookup(const PrefetchInfo &pfi,
                   std::vector<AddrPriority> &addresses, bool late,
                   Addr look_ahead_addr, bool trigger_access);
    int phtDestination(const SatCounter8 &confidence,
                       bool trigger_access) const;

    struct XSCompositeStats : public statistics::Group
    {
        XSCompositeStats(statistics::Group *parent);
        statistics::Scalar allCntNum;
        statistics::Scalar actMNum;
        statistics::Scalar refillNotifyCount;
        statistics::Scalar bopTrainCount;
        statistics::Scalar smsCurRegionoverride;
        statistics::Scalar smsIncrRegionoverride;
        statistics::Scalar smsDecrRegionoverride;
        statistics::Scalar strideTrainCount;
        statistics::Scalar streamTrainCount;
        statistics::Scalar totalTrainCount;
        statistics::Scalar smsPhtIssuedL1;
        statistics::Scalar smsPhtIssuedL2;
        statistics::Scalar smsPhtIssuedL3;
        statistics::Scalar smsPhtFiltered;
    } stats;

  public:
    XSCompositePrefetcher(const XSCompositePrefetcherParams &p);

    // dummy implementation, calc(3 args) will not call it
    void calculatePrefetch(const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses) override
    {
        panic("not implemented");
    };

    void calculatePrefetch(const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses, bool late,
                           PrefetchSourceType pf_source, bool miss_repeat) override;

    /** Update the RR right table after a prefetch fill */
    void notifyFill(const PacketPtr& pkt) override;

    // LLDP is a side-band component of the composite.  Forwarding these
    // callbacks keeps its hint attached to the original cache request while
    // all ordinary candidates continue through this composite's queue.
    lldp::Hint loadTrain(const PacketPtr &pkt, bool miss) override;
    void hintData(const lldp::Hint &hint, const PacketPtr &demand,
                  const uint8_t *data, unsigned size) override;
    void addTLB(BaseTLB *tlb, bool functional) override;
    void regProbeListeners() override;
    void setPacketReadyCallback(std::function<void(Tick)> callback) override;
    bool hasPendingPacket() override;
    PacketPtr getPacket() override;
    Tick nextPrefetchReadyTime() const override;
    void offloadToDownStream() override;

  private:
    const unsigned pfFilterSize{256};
    const unsigned pfPageFilterSize{16};
    boost::compute::detail::lru_cache<Addr, Addr> pfBlockLRUFilter;

    PrefetchFilter smsFilter;
    PrefetchFilter streamStrideL1Filter;
    PrefetchFilter streamStrideL2Filter;
    PrefetchFilter streamStrideL3Filter;
    std::array<PrefetchFilter *, 3> streamStrideFilters;
    unsigned nextStreamStrideTranslation{0};

    enum class OutputSource { StreamStride, Sms };
    static constexpr std::array outputPriority = {
        OutputSource::StreamStride,
        OutputSource::Sms,
    };

    struct SelectedPrefetch
    {
        OutputSource source;
        uint64_t handle;
    };
    Tick lastLocalTake{MaxTick};
    Tick lastL2Hint{MaxTick};
    Tick lastL3Hint{MaxTick};
    bool pendingOffload{false};
    EventFunctionWrapper sendHintEvent;

    bool usesPFBuffer() const override { return usePFBuffer; }
    void processPrefetchBuffers() override;
    void insertPendingStreamStrideRegions();
    void issuePrefetchTranslations();
    bool hasPendingPrefetchBufferWork() const;
    void notifyPrefetchReady(Tick readyTick) override;
    const PrefetchFilter &getPrefetchFilter(OutputSource source,
                                            unsigned destination) const;
    PrefetchFilter &getPrefetchFilter(OutputSource source, unsigned destination);
    Tick nextSourceReadyTime(OutputSource source, unsigned destination) const;
    Tick nextOutputReadyTime(unsigned destination) const;
    std::optional<ReadyPrefetch> peekReadyPrefetch(
        OutputSource source, unsigned destination, Tick now) const;
    std::optional<SelectedPrefetch> selectReadyPrefetch(unsigned destination) const;
    PacketPtr takeReadyPrefetch(OutputSource source, unsigned destination,
                                uint64_t handle);
    void scheduleHints();
    void sendHints();

    boost::compute::detail::lru_cache<Addr, Addr> pfPageLRUFilter;
    boost::compute::detail::lru_cache<Addr, Addr> pfPageLRUFilterL2;
    boost::compute::detail::lru_cache<Addr, Addr> pfPageLRUFilterL3;

    bool sendPFWithFilter(const PrefetchInfo &pfi, Addr addr, std::vector<AddrPriority> &addresses, int prio,
                          PrefetchSourceType src, int ahead_level = -1);
    void sendStreamPF(const PrefetchInfo &pfi, Addr pf_tgt_addr, std::vector<AddrPriority> &addresses,
                      boost::compute::detail::lru_cache<Addr, Addr> &Filter, bool decr, int pf_level);
    void updatePhtBits(bool accessed, bool early_update, bool re_act_mode,
                       uint8_t hist_idx, PhtEntry *pht_entry,
                       bool already_early_updated);

    BOP *largeBOP;

    BOP *smallBOP;

    BOP *learnedBOP;

    SignaturePath  *spp;

    IPCP *ipcp;

    CMCPrefetcher* cmc;
    BertiPrefetcher *berti;
    XSStridePrefetcher *Sstride;
    OptPrefetcher *Opt;
    XsStreamPrefetcher *Xsstream;
    LLDPrefetcher *lldp;


    const bool enableActivepage;
    const bool enablePht;
    const bool enableCPLX;
    const bool enableSPP;
    const bool enableTemporal;
    const bool enableSstride;
    const bool enableBerti;
    const bool enableBOP;
    const bool enableOpt;
    const bool enableXsstream;
    const bool enableLLDP;
    bool preferLLDP{false};
    const bool phtEarlyUpdate;
    const bool neighborPhtUpdate;

  public:
    void notifyIns(int ins_num) override
    {
        if (hasHintDownStream()){
          hintDownStream->notifyIns(ins_num);
        }
    }
    void setParentInfo(System *sys, ProbeManager *pm, CacheAccessor* _cache, unsigned blk_size) override;

  protected:
    using TriggerInfo = Base::PFtriggerInfo;
    enum class PhtRegionKind { Current, Forward, Backward };

    struct RegionDestinations
    {
        Addr regionAddr = 0;
        std::array<uint64_t, 3> bits{}; // Block masks for L1, L2 and L3.

        uint64_t allBits() const { return bits[0] | bits[1] | bits[2]; }
    };

    struct PendingPhtRegion
    {
        RegionDestinations region;
        TriggerInfo trigger;

        PendingPhtRegion(const RegionDestinations &region,
                         const TriggerInfo &info)
            : region(region), trigger(info)
        {
            trigger.pfSourceType = PrefetchSourceType::SPht;
        }
    };
    std::array<std::optional<PendingPhtRegion>, 3> pendingPhtRegions;
    void stagePhtRegion(PhtRegionKind kind, RegionDestinations region,
                        const TriggerInfo &trigger);
    void insertNextPhtRegion();
    EventFunctionWrapper phtRegionInsertEvent;
};

}
}  // gem5

#endif  // GEM5_SMS_HH
