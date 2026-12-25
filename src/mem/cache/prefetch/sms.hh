//
// Created by linjiawei on 22-8-27.
//

#ifndef GEM5_SMS_HH
#define GEM5_SMS_HH

#include <vector>
#include <cstdint>
#include <memory>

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

// PrefetchFilter is implemented in its own header/source to keep sms.
#include "mem/cache/prefetch/prefetch_filter.hh"


class XSCompositePrefetcher : public Queued
{
  protected:
    const unsigned int regionSize;
    const unsigned int regionBlks;

    const bool enableTrainFilter;  // Enable TrainFilter for ROB-order training
    const bool enableRtlL1Monitor;

    struct L1MonitorState
    {
        uint64_t totalPrefetch{0};
        uint64_t lateInCache{0};
        uint64_t lateInMshr{0};
        uint64_t hitInCache{0};
        uint64_t useless{0};
        uint64_t disabledCycle{0};
        bool enabled{true};
    };
    L1MonitorState streamMonitor;
    L1MonitorState strideMonitor;

    L1MonitorState *monitorForSource(PrefetchSourceType source);
    void updateL1MonitorTimers();
    void updateL1MonitorTimely(L1MonitorState &state, bool stream);
    void updateL1MonitorValidity(L1MonitorState &state, bool stream);
    void recordL1MonitorIssue(PrefetchSourceType source);
    void pauseL1Monitor(L1MonitorState &state, bool stream);
    void applyL1Monitor(std::vector<AddrPriority> &addresses);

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
        bool decr_mode;
        PhtEntry(const size_t sz, const SatCounter8 &conf)
            : TaggedEntry(), hist(sz, conf),
              contextId(InvalidContextID), decr_mode(false)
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
    const unsigned smsPhtCounterBits;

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
        statistics::Scalar strideTrainFilteredIssue;
        statistics::Scalar streamTrainCount;
        statistics::Scalar totalTrainCount;
        statistics::Scalar smsPhtIssuedL1;
        statistics::Scalar smsPhtIssuedL2;
        statistics::Scalar smsPhtIssuedL3;
        statistics::Scalar smsPhtFiltered;
        statistics::Scalar streamMonitorPauses;
        statistics::Scalar strideMonitorPauses;
        statistics::Scalar streamMonitorResumes;
        statistics::Scalar strideMonitorResumes;
        statistics::Scalar streamMonitorGated;
        statistics::Scalar strideMonitorGated;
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
    void recordIssuedPrefetch(PrefetchSourceType source) override;
    void recordIssuedPrefetch(const PacketPtr &pkt) override;
    void pfHitInCache(PrefetchSourceType source) override;
    void pfHitInMSHR(PrefetchSourceType source) override;
    void notifyPrefetchUseful(PrefetchSourceType source) override;
    void prefetchUnused(Addr paddr, PrefetchSourceType source) override;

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

  private:
    const unsigned pfFilterSize{256};
    const unsigned pfPageFilterSize{16};
    boost::compute::detail::lru_cache<Addr, Addr> pfBlockLRUFilter;

    PrefetchFilter sms_pfFilter;
    PrefetchFilter stridestream_pfFilter_l1;
    PrefetchFilter stridestream_pfFilter_l2l3;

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
    const bool sstrideRequireFirstIssueTlbHit;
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
    struct phtsentInfo {
        bool valid;
        Addr region_addr;
        uint64_t region_bits;
        uint8_t alias_bits;
        bool paddr_valid;
        bool decr_mode;
        bool is_secure;
        uint64_t PFlevel;
        uint64_t l1_bits;
        uint64_t l2_bits;
        uint64_t l3_bits;
        TriggerInfo trigger;
        // phtsentInfo()
        //     : valid(false), region_addr(0), region_bits(0), alias_bits(0), paddr_valid(false),
        //       decr_mode(false), is_secure(false), PFlevel(0), trigger() {};
        phtsentInfo(Addr region_addr = 0, uint64_t region_bits = 0, uint8_t alias_bits = 0,
              bool paddr_valid = false, bool decr_mode = false,
              bool is_secure = false, uint64_t PFlevel = 0,
              const TriggerInfo *trigger = nullptr,
              uint64_t l1_bits = 0, uint64_t l2_bits = 0,
              uint64_t l3_bits = 0)
            : valid(true), region_addr(region_addr), region_bits(region_bits), alias_bits(alias_bits),
              paddr_valid(paddr_valid), decr_mode(decr_mode), is_secure(is_secure),
              PFlevel(PFlevel), l1_bits(l1_bits), l2_bits(l2_bits),
              l3_bits(l3_bits),
              trigger(trigger == nullptr ? TriggerInfo() : *trigger) {};
        ~phtsentInfo() = default;
    };
    std::vector<phtsentInfo> phtSentPrefetch;//0 cur ,1 inc ,2 dec
    /** Event to handle the pht sending */
    void phtSendEventWrapper();
    EventFunctionWrapper phtReqSendEvent;
  protected:
    void InsertPFRequestToBuffer(const AddrPriority &addr_prio) override{
      panic("SMS:InsertPFRequestToBuffer not implemented");
    };
  public:
    bool GetPFRequestsFromBuffer(std::vector<AddrPriority> &addresses) override;
    bool hasPFRequestsInBuffer() override;
  protected:
    const int BOPPFlevel;
};

}
}  // gem5

#endif  // GEM5_SMS_HH
