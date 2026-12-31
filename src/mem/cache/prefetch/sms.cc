#include "mem/cache/prefetch/sms.hh"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <iterator>
#include <utility>

#include "base/stats/group.hh"
#include "debug/BOPOffsets.hh"
#include "debug/XSCompositePrefetcher.hh"
#include "mem/cache/prefetch/associative_set_impl.hh"

namespace gem5
{
namespace prefetch
{

XSCompositePrefetcher::XSCompositePrefetcher(const XSCompositePrefetcherParams &p)
    : Queued(p),
      regionSize(p.region_size),
      regionBlks(p.region_size / p.block_size),
      enableTrainFilter(p.enable_train_filter),
      act(p.act_entries, p.act_entries, p.act_indexing_policy,
          p.act_replacement_policy, ACTEntry(SatCounter8(2, 1))),
      re_act(p.re_act_entries, p.re_act_entries, p.re_act_indexing_policy,
          p.re_act_replacement_policy,ReACTEntry()),
      streamPFAhead(p.stream_pf_ahead),
      pht(p.pht_assoc, p.pht_entries, p.pht_indexing_policy,
          p.pht_replacement_policy,
          PhtEntry(2 * (regionBlks - 1), SatCounter8(3, 2))),
      phtPFAhead(p.pht_pf_ahead),
      phtPFLevel(std::min(p.pht_pf_level, (int) 3)),
      enableSmsDynamicPrefetchLevel(p.enable_sms_dynamic_prefetch_level),
      smsPhtHighConfThreshold(p.sms_pht_high_conf_threshold),
      smsPhtMediumConfThreshold(p.sms_pht_medium_conf_threshold),
      smsPhtLowConfThreshold(p.sms_pht_low_conf_threshold),
      stats(this),
      pfBlockLRUFilter(pfFilterSize),
      smsFilter(p.sms_filter_indexing_policy, p.sms_filter_replacement_policy, p.sms_filter_entries,
             p.region_size, p.block_size, this, p.vaddr_hash_width,
             PrefetchSourceType::SPht, "sms_pfFilter"),
      streamStrideL1Filter(p.stridestream_L1_filter_indexing_policy,
                          p.stridestream_L1_filter_replacement_policy,
                          p.stridestream_L1_filter_entries, p.region_size,
                          p.block_size, this, p.vaddr_hash_width,
                          PrefetchSourceType::SStream, "stridestream_pfFilter_l1"),
      streamStrideL2Filter(p.stridestream_L2_filter_indexing_policy,
                          p.stridestream_L2_filter_replacement_policy,
                          p.stridestream_L2_filter_entries, p.region_size,
                          p.block_size, this, p.vaddr_hash_width,
                          PrefetchSourceType::SStream, "stridestream_pfFilter_l2"),
      streamStrideL3Filter(p.stridestream_L3_filter_indexing_policy,
                          p.stridestream_L3_filter_replacement_policy,
                          p.stridestream_L3_filter_entries, p.region_size,
                          p.block_size, this, p.vaddr_hash_width,
                          PrefetchSourceType::SStream, "stridestream_pfFilter_l3"),
      streamStrideFilters{&streamStrideL1Filter, &streamStrideL2Filter,
                          &streamStrideL3Filter},
      sendHintEvent([this] { sendHints(); }, name() + ".sendHints"),
      pfPageLRUFilter(pfPageFilterSize),
      pfPageLRUFilterL2(pfPageFilterSize),
      pfPageLRUFilterL3(pfPageFilterSize),
      largeBOP(dynamic_cast<BOP *>(p.bop_large)),
      smallBOP(dynamic_cast<BOP *>(p.bop_small)),
      learnedBOP(dynamic_cast<BOP *>(p.bop_learned)),
      spp(dynamic_cast<SignaturePath *>(p.spp)),
      ipcp(dynamic_cast<IPCP *>(p.ipcp)),
      cmc(p.cmc),
      berti(p.berti),
      Sstride(p.sstride),
      Opt(p.opt),
      Xsstream(p.xsstream),
      lldp(dynamic_cast<LLDPrefetcher *>(p.lldp)),
      enableActivepage(p.enable_activepage),
      enablePht(p.enable_pht),
      enableCPLX(p.enable_cplx),
      enableSPP(p.enable_spp),
      enableTemporal(p.enable_temporal),
      enableSstride(p.enable_sstride),
      sstrideRequireFirstIssueTlbHit(p.sstride_require_first_issue_tlb_hit),
      enableBerti(p.enable_berti),
      enableBOP(p.enable_bop),
      enableOpt(p.enable_opt),
      enableXsstream(p.enable_xsstream),
      enableLLDP(p.enable_lldp),
      phtEarlyUpdate(p.pht_early_update),
      neighborPhtUpdate(p.neighbor_pht_update),
      phtRegionInsertEvent([this] { insertNextPhtRegion(); },
                           name() + ".insertNextPhtRegion")
{
    assert(largeBOP);
    assert(smallBOP);
    assert(learnedBOP);
    assert(lldp);
    assert(isPowerOf2(regionSize));
    assert(regionBlks <= 64);
    fatal_if(xsRtlPfFrameworkEnabled() && regionSize > pageBytes,
             "%s: an aligned prefetch region must fit in a page", name());
    assert(phtPFLevel >= 1 && phtPFLevel <= 3);
    assert(smsPhtHighConfThreshold <= 7);
    assert(smsPhtHighConfThreshold >= smsPhtMediumConfThreshold);
    assert(smsPhtMediumConfThreshold >= smsPhtLowConfThreshold);

    setSharedFilterContextQualified(true);
    largeBOP->setSharedFilterContextQualified(true);
    smallBOP->setSharedFilterContextQualified(true);
    learnedBOP->setSharedFilterContextQualified(true);
    largeBOP->filter = &this->pfBlockLRUFilter;
    smallBOP->filter = &this->pfBlockLRUFilter;
    learnedBOP->filter = &this->pfBlockLRUFilter;
    if (berti) {
        berti->setSharedFilterContextQualified(true);
        berti->filter = &this->pfBlockLRUFilter;
    }
    if (Sstride) {
        Sstride->setSharedFilterContextQualified(true);
        Sstride->filter = &this->pfBlockLRUFilter;
        Sstride->filterL2 = &this->pfPageLRUFilterL2;
    }

    if (cmc) {
        cmc->setSharedFilterContextQualified(true);
        cmc->filter = &this->pfBlockLRUFilter;
    }

    if (ipcp) {
        ipcp->setSharedFilterContextQualified(true);
        ipcp->rrf = &this->pfBlockLRUFilter;
    }
    if (Opt) {
        Opt->setSharedFilterContextQualified(true);
        Opt->filter = &this->pfBlockLRUFilter;
    }
    if (spp) {
        spp->setSharedFilterContextQualified(true);
    }
    if (Xsstream) {
        Xsstream->setSharedFilterContextQualified(true);
        Xsstream->filter = &this->pfBlockLRUFilter;
    }
    lldp->setSharedFilterContextQualified(true);

    DPRINTF(XSCompositePrefetcher, "SMS: region_size: %d regionBlks: %d\n",
            regionSize, regionBlks);
    if (xsRtlPfFrameworkEnabled()) {
        fatal_if(enableActivepage || enableBerti || enableBOP || enableTemporal ||
                 enableSPP || enableCPLX || enableOpt,
                 "%s: The XiangShan RTL prefetch framework supports "
                 "Stream/Stride and SMS/PHT at L1. Set "
                 "use_xs_rtl_pf_framework=False for other sources.",
                 name());
        // Both producers compete for the same input at each destination.
        auto insertStreamStrideRegion = [this](Addr base, uint64_t bits,
                                               unsigned level,
                                               const TriggerInfo &trigger) {
            stageStreamStrideRegion(base, bits, level, trigger);
        };
        if (Xsstream) {
            Xsstream->enableXsRtlPfFramework(insertStreamStrideRegion);
        }
        if (Sstride) {
            Sstride->enableXsRtlPfFramework(insertStreamStrideRegion);
        }
    }
}

void
XSCompositePrefetcher::notifyDemandAccess(Addr addr, bool secure, bool miss)
{
    Queued::notifyDemandAccess(addr, secure, miss);
    if (enableXsstream)
        Xsstream->onDemand();
}

void
XSCompositePrefetcher::notifyPrefetchUseful(PrefetchSourceType source)
{
    Queued::notifyPrefetchUseful(source);
    if (enableXsstream && source == PrefetchSourceType::SStream)
        Xsstream->onUseful();
}

void
XSCompositePrefetcher::prefetchUnused(PrefetchSourceType source)
{
    Queued::prefetchUnused(source);
    if (enableXsstream && source == PrefetchSourceType::SStream)
        Xsstream->onUnused();
}

void
XSCompositePrefetcher::calculatePrefetch(const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses, bool late,
                                 PrefetchSourceType pf_source, bool miss_repeat)
{
    bool can_prefetch = !pfi.isWrite() && pfi.hasPC();
    if (!can_prefetch) {
        return;
    }
    stats.totalTrainCount++;

    Addr pc = pfi.getPC();
    Addr vaddr = pfi.getAddr();
    Addr block_addr = blockAddress(vaddr);
    PrefetchSourceType stream_type = PrefetchSourceType::SStream;
    if (pfi.isStore()) {
        stream_type = PrefetchSourceType::StoreStream;
        DPRINTF(XSCompositePrefetcher, "prefetch trigger come from store unit\n");
    }
    DPRINTF(XSCompositePrefetcher, "blk addr: %lx, prefetch source: %i, miss: %i, late: %i, ever pf: %i, pc: %lx\n",
            block_addr, pf_source, pfi.isCacheMiss(), late, pfi.isEverPrefetched(), pfi.getPC());

    Addr region_offset = regionOffset(vaddr);
    bool is_active_page = false;
    bool enter_new_region = false;
    bool is_first_shot = false;
    ACTEntry *act_match_entry = nullptr;
    Addr pf_tgt_addr = 0;
    bool decr = false;
    bool is_first_64 = false;
    if (pfi.isCacheMiss() || pfi.isPfFirstHit()) {
        assert(!(enableActivepage && enableXsstream));
        if (enableXsstream) {
            // Buffered misses retain the MSHR source in PrefetchInfo.
            // Queue matches arrive through pf_source. Count either once.
            if (pfi.isCacheMiss() &&
                (pfi.getXsMetadata().prefetchSource == PrefetchSourceType::SStream ||
                 (late && pf_source == PrefetchSourceType::SStream))) {
                Xsstream->onLate();
            }
            Xsstream->calculatePrefetch(pfi, addresses);
            stats.streamTrainCount++;
        }
        act_match_entry = actLookup(pfi, is_active_page, enter_new_region, is_first_shot);
        if (enableOpt){
            assert(Opt);
            Opt->calculatePrefetch(pfi, addresses, is_first_64);
        }
        int origin_depth = 0;
        if (act_match_entry) {
            decr = act_match_entry->inBackwardMode;
            DPRINTF(XSCompositePrefetcher, "ACT hit or match: pc:%x addr: %x offset: %d active: %d decr: %d\n", pc,
                    vaddr, region_offset, is_active_page, decr);
            if (is_active_page && enableActivepage) {
                origin_depth = act_match_entry->depth;
                int depth = 16;
                // active page
                pf_tgt_addr = decr ? block_addr - depth * blkSize : block_addr + depth * blkSize;  // depth here?
                sendStreamPF(pfi, pf_tgt_addr, addresses, pfPageLRUFilter, decr, 1);
            }
        }
    }

    if (act_match_entry && is_active_page && pf_tgt_addr && enter_new_region && enableActivepage) {
        if (streamPFAhead) {
            Addr pf_tgt_addr_l2 = decr ? pf_tgt_addr - 48 * blkSize : pf_tgt_addr + 48 * blkSize;  // depth here?
            sendStreamPF(pfi, pf_tgt_addr_l2, addresses, pfPageLRUFilterL2, decr, 2);

            Addr pf_tgt_addr_l3 = decr ? pf_tgt_addr - 256 * blkSize : pf_tgt_addr + 256 * blkSize;  // depth here?
            sendStreamPF(pfi, pf_tgt_addr_l3, addresses, pfPageLRUFilterL3, decr, 3);
        }
    }

    if ((pf_source == PrefetchSourceType::SStream || pf_source == PrefetchSourceType::StoreStream) || act_match_entry) {
        auto it = act.begin();
        while (it != act.end()) {
            ACTEntry *it_entry = &(*it);
            if (late) {
                it_entry->lateConf += 3;
                if (it_entry->lateConf.isSaturated()) {
                    it_entry->depth = std::min(128U, (unsigned)it_entry->depth + 1);
                    it_entry->lateConf.reset();
                }
            } else if (!pfi.isCacheMiss()) {
                it_entry->lateConf--;
                if ((int)it_entry->lateConf == 0) {
                    it_entry->depth = std::max(1U, (unsigned)it_entry->depth - 1);
                    it_entry->lateConf.reset();
                }
            }

            it++;
        }
        it = act.begin();
        ACTEntry *it_entry = &(*it);
        if (late || !pfi.isCacheMiss()) {
            DPRINTF(XSCompositePrefetcher, "act entry %lx, late or hit, now depth: %d, lateConf: %d\n",
                    it_entry->getTag(), it_entry->depth, (int)it_entry->lateConf);
        }
    }

    if (enableCPLX) {
        ipcp->doLookup(pfi, pf_source);
    }


    Addr stride_pf_addr = 0;
    if (pf_source != PrefetchSourceType::SStream && !is_active_page) {
        bool use_bop = enableBOP && ((pfi.isPfFirstHit() && (pf_source == PrefetchSourceType::HWP_BOP ||
                                                             pf_source == PrefetchSourceType::IPCP_CPLX ||
                                                             pf_source == PrefetchSourceType::Berti)) ||
                                     pfi.isCacheMiss());
        use_bop &= !miss_repeat && is_first_shot; // miss repeat should not be handled by stride
        if (use_bop) {
            DPRINTF(XSCompositePrefetcher, "Do BOP traing/prefetching...\n");
            largeBOP->calculatePrefetch(pfi, addresses, late && pf_source == PrefetchSourceType::HWP_BOP);

            smallBOP->calculatePrefetch(pfi, addresses, late && pf_source == PrefetchSourceType::HWP_BOP);

            stats.bopTrainCount++;
        }

        bool covered_by_stride = false;
        //NOTICE:don't open berti & stride at the same time
        assert(!(enableBerti && enableSstride));
        bool use_berti = !pfi.isStore() && (pfi.isCacheMiss() || pfi.isPfFirstHit()) && enableBerti;
        if (use_berti) {
            DPRINTF(XSCompositePrefetcher, "Do Berti traing/prefetching...\n");
            berti->calculatePrefetch(pfi, addresses, late, pf_source, miss_repeat, stride_pf_addr);
            int t;
            if ((t = berti->getEvictBestDelta()) != 0) {
                DPRINTF(BOPOffsets, "PC %lx add evict delta %u\n", pfi.getPC(), t);
                if (labs(t) > 64) {
                    largeBOP->tryAddOffset(t);
                } else if (labs(t) > 8) {
                    smallBOP->tryAddOffset(t);
                }
            }
        }

        bool use_pht = pfi.isCacheMiss() ||
                       (pfi.isPfFirstHit() &&
                        (pf_source == PrefetchSourceType::SStride || pf_source == PrefetchSourceType::HWP_BOP ||
                         pf_source == PrefetchSourceType::SPht || pf_source == PrefetchSourceType::IPCP_CPLX ||
                         pf_source == PrefetchSourceType::SPP || pf_source == PrefetchSourceType::Berti));

        use_pht &= (!pfi.isStore()) && enablePht;

        bool trigger_pht = false;
        stride_pf_addr = phtPFAhead ? stride_pf_addr : 0;  // trigger addr sent to pht
        if (use_pht) {
            DPRINTF(XSCompositePrefetcher, "Do PHT lookup...\n");
            trigger_pht = phtLookup(
                pfi, addresses, late && pf_source == PrefetchSourceType::SPht,
                stride_pf_addr, enter_new_region);
        }
        bool use_opt = enableOpt && !pfi.isStore() && is_first_64;
        if (use_opt){
            Opt->optLookup(pfi, addresses);
        }

        bool use_cplx = enableCPLX && !pfi.isStore();
        if (use_cplx) {
            Addr cplx_best_offset = 0;
            bool send_cplx_pf = ipcp->doPrefetch(pfi, addresses, cplx_best_offset);

            if (send_cplx_pf && cplx_best_offset != 0) {
                learnedBOP->tryAddOffset(cplx_best_offset, late);
            }
        }

        bool use_spp = enableSPP && !pfi.isStore();
        if (use_spp) {
            int32_t spp_best_offset = 0;
            bool coverd_by_spp = spp->calculatePrefetch(pfi, addresses, pfBlockLRUFilter, spp_best_offset);
            if (coverd_by_spp && spp_best_offset != 0) {
                // TODO: Let BOP to adjust depth by itself
                learnedBOP->tryAddOffset(spp_best_offset, late);
            }
        }

        bool use_cmc = enableTemporal;
        if (use_cmc) {
            if (is_first_shot && (pfi.isCacheMiss() || pfi.isPfFirstHit() || pf_source == PrefetchSourceType::CMC)) {
                cmc->doPrefetch(pfi, addresses, late, pf_source, false);
            }
        }
    }

    const bool stride_hit = sstrideRequireFirstIssueTlbHit ?
        pf_source == PrefetchSourceType::SStride : pfi.isPfFirstHit();
    const bool use_stride = enableSstride && !pfi.isStore() &&
        (pfi.isCacheMiss() || stride_hit);
    if (use_stride && sstrideRequireFirstIssueTlbHit && !pfi.isFirstIssueScalarLoad()) {
        ++stats.strideTrainFilteredIssue;
        DPRINTF(XSCompositePrefetcher,
                "SStride skip non-first-scalar issue: pc=%#x va=%#x miss=%d\n",
                pc, vaddr, pfi.isCacheMiss());
    } else if (use_stride) {
        DPRINTF(XSCompositePrefetcher, "SStride train: pc=%#x va=%#x miss=%d\n",
                pc, vaddr, pfi.isCacheMiss());
        int64_t learned_bop_offset = 0;
        stats.strideTrainCount++;
        Sstride->calculatePrefetch(pfi, addresses, late, pf_source, miss_repeat, enter_new_region, is_first_shot,
                                   stride_pf_addr, learned_bop_offset);
        if (learned_bop_offset != 0)
            learnedBOP->tryAddOffset(learned_bop_offset);
    }

}

XSCompositePrefetcher::ACTEntry *
XSCompositePrefetcher::actLookup(const PrefetchInfo &pfi, bool &in_active_page, bool &alloc_new_region,
                                 bool &is_first_shot)
{
    Addr pc = pfi.getPC();
    Addr vaddr = pfi.getAddr();
    Addr region_addr = regionAddress(vaddr);
    Addr region_start = regionAddress(vaddr) * regionSize;
    Addr region_offset = regionOffset(vaddr);
    bool secure = pfi.isSecure();
    ContextID context_id = pfi.hasContextId() ?
        pfi.contextId() : InvalidContextID;
    ReACTEntry *re_act_entry = nullptr;
    bool re_act_mode = false;


    ACTEntry *entry =
        act.findEntry(contextKey(region_addr, context_id), secure);
    if (entry) {
        // act hit
        act.accessEntry(entry);
        in_active_page = entry->inActivePage(regionBlks);
        uint64_t region_bit_accessed = 1UL << region_offset;
        const bool first_touch = !(entry->regionBits & region_bit_accessed);
        if (enableSmsDynamicPrefetchLevel) {
            if (first_touch) {
                entry->accessCount += 1;
                is_first_shot = true;
            }
            entry->regionBits |= region_bit_accessed;
            if (phtEarlyUpdate && first_touch) {
                updatePht(entry, region_start, false, true, region_offset);
            }
        } else {
            if (phtEarlyUpdate) {
                updatePht(entry, region_start, false, true, region_offset);
            }
            if (first_touch) {
                entry->accessCount += 1;
                is_first_shot = true;
            }
            entry->regionBits |= region_bit_accessed;
        }
        // print bits
        DPRINTF(XSCompositePrefetcher, "Access region %lx, after access bit %lu, new act entry bits:\n", region_start,
                region_offset);
        for (uint8_t i = 0; i < regionBlks; i++) {
            DPRINTFR(XSCompositePrefetcher, "%lu ", (entry->regionBits >> i) & 1);
        }
        DPRINTFR(XSCompositePrefetcher, "\n");
        return entry;
    }

    alloc_new_region = true;
    is_first_shot = true;

    bool found = false;
    bool forward = true;

    ACTEntry *old_neighbor_entry =
        act.findEntry(contextKey(region_addr - 1, context_id), secure);
    if (old_neighbor_entry) {
        // act miss, but cur_region - 1 = entry_region found, => cur_region = entry_region + 1
        in_active_page = old_neighbor_entry->inActivePage(regionBlks);
        found = true;
        forward = true;
    } else if ((old_neighbor_entry =
                    act.findEntry(contextKey(region_addr + 1, context_id),
                                  secure))) {
        // act miss, but cur_region + 1 = entry_region found, => cur_region = entry_region - 1
        in_active_page = old_neighbor_entry->inActivePage(regionBlks);
        found = true;
        forward = false;
    }

    bool victim_secure = false;
    entry = act.findVictim(
        contextKey(region_addr, context_id), &victim_secure);

    re_act_entry = re_act.findEntry(
        contextKey(entry->regionAddr, entry->contextId), victim_secure);
    if (re_act_entry) {
        re_act_mode = true;
        stats.actMNum++;
        entry->pc = re_act_entry->pc;
    } else {
        stats.allCntNum++;
        re_act_entry = re_act.findVictim(
            contextKey(entry->regionAddr, entry->contextId));
        re_act_entry->pc = entry->pc;
        re_act_entry->regionAddr = entry->regionAddr;
        re_act_entry->contextId = entry->contextId;
        re_act_entry->_setSecure(victim_secure);
        re_act.insertEntry(
            contextKey(re_act_entry->regionAddr, re_act_entry->contextId),
            re_act_entry->isSecure(), re_act_entry);
    }

    updatePht(entry, region_start, re_act_mode, false, 0);  // update pht with evicted entry
    entry->pc = pc;
    entry->contextId = context_id;
    entry->_setSecure(secure);
    entry->inBackwardMode = !forward;
    entry->regionAddr = region_start;
    entry->regionOffset = region_offset;
    entry->regionBits = 1UL << region_offset;
    //entry->repeat_region_bits = 0;
    entry->accessCount = 1;
    entry->hasIncreasedPht = false;
    entry->phtUpdatedBits = 0;
    act.insertEntry(contextKey(region_addr, context_id), secure, entry);

    // print bits
    DPRINTF(XSCompositePrefetcher, "Access new region %lx, after access bit %lu, new act entry bits:\n", region_start,
            region_offset);
    for (uint8_t i = 0; i < regionBlks; i++) {
        DPRINTFR(XSCompositePrefetcher, "%lu ", (entry->regionBits >> i) & 1);
    }
    DPRINTFR(XSCompositePrefetcher, "\n");

    if (found) {
        DPRINTF(XSCompositePrefetcher, "ACT miss, but %s region is active, copy depth = %u, lateConf = %i\n",
                forward ? "last" : "next", entry->depth, (int)entry->lateConf);
        entry->lateConf = old_neighbor_entry->lateConf;
        entry->depth = old_neighbor_entry->depth;
        return entry;

    } else {
        DPRINTF(XSCompositePrefetcher, "ACT miss, allocate new region\n");
        return nullptr;
    }
}

void
XSCompositePrefetcher::resetPhtEntry(PhtEntry *pht_entry,
                                     const ACTEntry *act_entry)
{
    for (uint8_t i = 0; i < 2 * (regionBlks - 1); ++i) {
        pht_entry->hist[i].reset();
    }
    pht_entry->pc = act_entry->pc;
    pht_entry->contextId = act_entry->contextId;
}

bool
XSCompositePrefetcher::regionOffsetToHistIdx(unsigned trigger_offset,
                                             unsigned offset,
                                             uint8_t &hist_idx) const
{
    if (offset == trigger_offset || offset >= regionBlks) {
        return false;
    }
    if (offset > trigger_offset) {
        hist_idx = offset - trigger_offset + regionBlks - 2;
    } else {
        hist_idx = regionBlks - 1 - (trigger_offset - offset);
    }
    return hist_idx < 2 * (regionBlks - 1);
}

void
XSCompositePrefetcher::updateInRegionPhtOffsets(ACTEntry *act_entry,
                                                PhtEntry *pht_entry,
                                                bool is_eviction,
                                                bool re_act_mode)
{
    const unsigned trigger_offset = act_entry->regionOffset;
    for (unsigned offset = 0; offset < regionBlks; ++offset) {
        uint8_t hist_idx = 0;
        if (!regionOffsetToHistIdx(trigger_offset, offset, hist_idx)) {
            continue;
        }

        const uint64_t bit = uint64_t(1) << offset;
        const bool accessed = act_entry->regionBits & bit;
        const bool already_updated = act_entry->phtUpdatedBits & bit;
        if (accessed) {
            if (!already_updated) {
                pht_entry->hist.at(hist_idx) += 2;
                act_entry->phtUpdatedBits |= bit;
            }
            if (is_eviction && re_act_mode) {
                pht_entry->hist.at(hist_idx) += 2;
            }
        } else if (is_eviction && !re_act_mode) {
            pht_entry->hist.at(hist_idx) -= 2;
        }
    }
}

void
XSCompositePrefetcher::updateNeighborPhtOnEvict(
    ACTEntry *act_entry, PhtEntry *pht_entry, bool re_act_mode)
{
    const Addr trigger_offset = act_entry->regionOffset;
    const Addr region_addr = act_entry->regionAddr / regionSize;
    ACTEntry *forward_entry = nullptr;
    ACTEntry *backward_entry = nullptr;
    if (neighborPhtUpdate) {
        forward_entry = act.findEntry(
            contextKey(region_addr + 1, act_entry->contextId),
            act_entry->isSecure());
        backward_entry = act.findEntry(
            contextKey(region_addr - 1, act_entry->contextId),
            act_entry->isSecure());
    }

    // Early updates only cover offsets in the current ACT region. Offsets
    // read from neighboring ACT entries have not updated these PHT counters.
    constexpr bool already_early_updated = false;

    for (int offset = trigger_offset + 1, hist_offset = 0;
         hist_offset < int(regionBlks) - 1; ++offset, ++hist_offset) {
        const uint8_t hist_idx = hist_offset + regionBlks - 1;
        if (offset < int(regionBlks)) {
            continue;
        }
        if (forward_entry) {
            const bool accessed =
                (forward_entry->regionBits >> (offset - regionBlks)) & 1;
            updatePhtBits(accessed, false, re_act_mode, hist_idx, pht_entry,
                          already_early_updated);
        } else {
            pht_entry->hist.at(hist_idx) -= 1;
        }
    }

    int neighbor_offset = 0;
    for (int offset = int(trigger_offset) - 1,
             hist_idx = int(regionBlks) - 2;
         hist_idx >= 0; --offset, --hist_idx) {
        if (offset >= 0) {
            continue;
        }
        if (backward_entry) {
            const bool accessed =
                (backward_entry->regionBits >>
                 (regionBlks - 1 - neighbor_offset)) & 1;
            ++neighbor_offset;
            updatePhtBits(accessed, false, re_act_mode, hist_idx, pht_entry,
                          already_early_updated);
        }
    }
}

void
XSCompositePrefetcher::updatePht(ACTEntry *act_entry,
                                 Addr current_region_addr,
                                 bool re_act_mode, bool early_update,
                                 Addr region_offset_now)
{
    if (!enableSmsDynamicPrefetchLevel) {
        updatePhtLegacy(act_entry, current_region_addr, re_act_mode,
                        early_update, region_offset_now);
        return;
    }
    if (popCount(act_entry->regionBits) <= 1) {
        return;
    }

    Addr pht_key = contextKey(
        phtHash(act_entry->pc, act_entry->regionOffset),
        act_entry->contextId);
    PhtEntry *pht_entry = pht.findEntry(pht_key, act_entry->isSecure());
    const bool is_update = pht_entry != nullptr;

    if (early_update) {
        constexpr int accessCountThreshold = 5;
        if (!pht_entry) {
            if (act_entry->accessCount <= accessCountThreshold) {
                return;
            }
            pht_entry = pht.findVictim(pht_key);
            resetPhtEntry(pht_entry, act_entry);
        }
        pht.accessEntry(pht_entry);
        updateInRegionPhtOffsets(act_entry, pht_entry, false, false);
        if (!is_update) {
            DPRINTF(XSCompositePrefetcher,
                    "Insert SMS PHT entry for PC %lx\n", act_entry->pc);
            pht.insertEntry(pht_key, act_entry->isSecure(), pht_entry);
        }
        return;
    }

    if (!pht_entry) {
        pht_entry = pht.findVictim(pht_key);
        DPRINTF(XSCompositePrefetcher, "Evict PHT entry for PC %lx\n",
                pht_entry->pc);
        resetPhtEntry(pht_entry, act_entry);
    }

    pht.accessEntry(pht_entry);
    updateInRegionPhtOffsets(act_entry, pht_entry, true, re_act_mode);
    updateNeighborPhtOnEvict(act_entry, pht_entry, re_act_mode);

    DPRINTF(XSCompositePrefetcher,
            "Evict ACT region: %lx, offset: %lx, evicted by region %lx\n",
            act_entry->regionAddr, act_entry->regionOffset,
            current_region_addr);
    if (!is_update) {
        DPRINTF(XSCompositePrefetcher,
                "Insert SMS PHT entry for PC %lx\n", act_entry->pc);
        pht.insertEntry(pht_key, act_entry->isSecure(), pht_entry);
    } else {
        DPRINTF(XSCompositePrefetcher,
                "Update SMS PHT entry for PC %lx, after update:\n",
                act_entry->pc);
    }
}

void
XSCompositePrefetcher::updatePhtLegacy(
    XSCompositePrefetcher::ACTEntry *act_entry, Addr current_region_addr,
    bool re_act_mode, bool early_update, Addr region_offset_now)
{
    if (popCount(act_entry->regionBits) <= 1) {
        return;
    }
    Addr pht_key = contextKey(
        phtHash(act_entry->pc, act_entry->regionOffset),
        act_entry->contextId);
    PhtEntry *pht_entry =
        pht.findEntry(pht_key, act_entry->isSecure());
    bool is_update = pht_entry != nullptr;
    if (pht_entry && early_update) {
        if (region_offset_now > act_entry->regionOffset) {
            assert ((region_offset_now - act_entry->regionOffset + regionBlks - 2) > 14);
            assert ((region_offset_now - act_entry->regionOffset + regionBlks - 2) <= 30);
            pht_entry->hist[region_offset_now - act_entry->regionOffset + regionBlks - 2] += 2;
            act_entry->hasIncreasedPht = true;
        }
        if (region_offset_now < act_entry->regionOffset) {
            assert(regionBlks - 1 >= (act_entry->regionOffset - region_offset_now));
            assert((regionBlks - 1 - (act_entry->regionOffset - region_offset_now)) <= 14);
            pht_entry->hist[regionBlks - 1 - (act_entry->regionOffset - region_offset_now)] += 2;
            act_entry->hasIncreasedPht = true;
        }
        return;
    }
    if (early_update) {
        const int access_cnt_thres = 5;
        if (act_entry->accessCount > access_cnt_thres && (!pht_entry)) {
            pht_entry = pht.findVictim(pht_key);
            resetPhtEntry(pht_entry, act_entry);
            act_entry->hasIncreasedPht = true;
        } else {
            return;
        }
    }

    if (!pht_entry) {
        pht_entry = pht.findVictim(pht_key);
        DPRINTF(XSCompositePrefetcher, "Evict PHT entry for PC %lx\n", pht_entry->pc);
        resetPhtEntry(pht_entry, act_entry);
    }

    pht.accessEntry(pht_entry);
    Addr region_offset = act_entry->regionOffset;
    Addr region_addr_find = act_entry->regionAddr / regionSize;
    ACTEntry *act_entry_f = nullptr;
    ACTEntry *act_entry_b = nullptr;
    if (neighborPhtUpdate){
        act_entry_f = act.findEntry(
            contextKey(region_addr_find + 1, act_entry->contextId),
            act_entry->isSecure());
        act_entry_b = act.findEntry(
            contextKey(region_addr_find - 1, act_entry->contextId),
            act_entry->isSecure());
    }
    const bool already_early_updated = act_entry->hasIncreasedPht;
    //  incr part
    if (act_entry_f) {
        for (int i = region_offset + 1, j = 0; j < regionBlks - 1; i++, j++) {
            uint8_t hist_idx = j + (regionBlks - 1);
            bool accessed;
            if (i > 15)
                accessed = (act_entry_f->regionBits >> (i - 16)) & 1;
            else
                accessed = (act_entry->regionBits >> i) & 1;
            updatePhtBits(accessed, early_update, re_act_mode, hist_idx,
                          pht_entry, already_early_updated);
        }
    } else {
        for (int i = region_offset + 1, j = 0; j < regionBlks - 1; i++, j++) {
            uint8_t hist_idx = j + (regionBlks - 1);
            if (i < regionBlks) {
                bool accessed = (act_entry->regionBits >> i) & 1;
                updatePhtBits(accessed, early_update, re_act_mode, hist_idx,
                              pht_entry, already_early_updated);
            } else {
                if (!early_update)
                    pht_entry->hist.at(hist_idx) -= 1;
            }
        }
    }

    // decr part
    int i_b = 0;
    if (act_entry_b) {
        for (int i = int(region_offset) - 1, j = regionBlks - 2; j >= 0;
             i--, j--) {
            if (i >= 0) {
                bool accessed = (act_entry->regionBits >> i) & 1;
                updatePhtBits(accessed, early_update, re_act_mode, j,
                              pht_entry, already_early_updated);
            } else {
                // TODO: unseen should be untouch?
                bool accessed = (act_entry_b->regionBits >> (15 - i_b)) & 1;
                i_b++;
                updatePhtBits(accessed, early_update, re_act_mode, j,
                              pht_entry, already_early_updated);
            }
        }

    } else {
        for (int i = int(region_offset) - 1, j = regionBlks - 2; j >= 0;
             i--, j--) {
            if (i >= 0) {
                bool accessed = (act_entry->regionBits >> i) & 1;
                updatePhtBits(accessed, early_update, re_act_mode, j,
                              pht_entry, already_early_updated);
            } else {
                // leave unseen untouched
            }
        }
    }
    DPRINTF(XSCompositePrefetcher, "Evict ACT region: %lx, offset: %lx, evicted by region %lx\n",
            act_entry->regionAddr, act_entry->regionOffset, current_region_addr);
    if (!is_update) {
        DPRINTF(XSCompositePrefetcher, "Insert SMS PHT entry for PC %lx\n", act_entry->pc);
        pht.insertEntry(pht_key, act_entry->isSecure(), pht_entry);
    } else {
        DPRINTF(XSCompositePrefetcher, "Update SMS PHT entry for PC %lx, after update:\n", act_entry->pc);
    }

    for (uint8_t i = 0; i < 2 * (regionBlks - 1); i++) {
        DPRINTFR(XSCompositePrefetcher, "%.2f ", pht_entry->hist[i].calcSaturation());
        if (i == regionBlks - 1) {
            DPRINTFR(XSCompositePrefetcher, "| ");
        }
    }
    DPRINTFR(XSCompositePrefetcher, "\n");
}
int
XSCompositePrefetcher::phtDestination(const SatCounter8 &confidence,
                                      bool trigger_access) const
{
    if (!enableSmsDynamicPrefetchLevel) {
        return confidence.calcSaturation() > 0.5 ? phtPFLevel : 0;
    }

    // Trigger lookups may fill L2 or L3. Repeated non-trigger lookups only
    // keep high-confidence offsets and place them in L3.
    const unsigned raw_confidence = confidence;
    if (raw_confidence >= smsPhtHighConfThreshold) {
        return trigger_access ? 2 : 3;
    }
    if (trigger_access && raw_confidence >= smsPhtMediumConfThreshold) {
        return 2;
    }
    if (trigger_access && raw_confidence >= smsPhtLowConfThreshold) {
        return 3;
    }
    return 0;
}

bool
XSCompositePrefetcher::phtLookup(const Base::PrefetchInfo &pfi,
                                 std::vector<AddrPriority> &addresses,
                                 bool late, Addr look_ahead_addr,
                                 bool trigger_access)
{
    Addr pc = pfi.getPC();
    Addr vaddr = look_ahead_addr ? look_ahead_addr : pfi.getAddr();
    Addr blk_addr = blockAddress(vaddr);
    Addr region_addr = regionAddress(vaddr);
    Addr region_offset = regionOffset(vaddr);
    RegionDestinations current{region_addr};
    RegionDestinations forward;
    RegionDestinations backward;
    bool secure = pfi.isSecure();
    ContextID context_id = pfi.hasContextId() ?
        pfi.contextId() : InvalidContextID;
    PhtEntry *pht_entry = pht.findEntry(
        contextKey(phtHash(pc, region_offset), context_id), secure);
    bool found = false;
    if (pht_entry) {
        pht.accessEntry(pht_entry);
        DPRINTF(XSCompositePrefetcher,
                "Pht lookup hit: pc: %x, vaddr: %x (%s), offset: %x, "
                "late: %i, trigger: %i\n",
                pc, vaddr, look_ahead_addr ? "ahead" : "current",
                region_offset, late, trigger_access);
        int priority = 2 * (regionBlks - 1);

        // Group PHT predictions by region and level for the SMS filter.
        auto add_candidate = [&](unsigned hist_idx, Addr target_addr,
                                 RegionDestinations &destinations) {
            const int level = phtDestination(pht_entry->hist[hist_idx],
                                             trigger_access);
            if (level == 0) {
                stats.smsPhtFiltered++;
                return false;
            }

            if (level == 1) {
                stats.smsPhtIssuedL1++;
            } else if (level == 2) {
                stats.smsPhtIssuedL2++;
            } else {
                stats.smsPhtIssuedL3++;
            }
            if (xsRtlPfFrameworkEnabled()) {
                destinations.regionAddr = regionAddress(target_addr);
                destinations.bits[level - 1] |=
                    uint64_t(1) << regionOffset(target_addr);
            } else {
                sendPFWithFilter(pfi, target_addr, addresses, priority--,
                                 PrefetchSourceType::SPht, level);
            }
            return true;
        };

        for (uint8_t i = 0; i < regionBlks - 1; i++) {
            Addr target_addr = blk_addr + (i + 1) * blkSize;
            if (regionAddress(target_addr) == region_addr) {
                found |= add_candidate(i + regionBlks - 1, target_addr,
                                       current);
            } else {
                found |= add_candidate(i + regionBlks - 1, target_addr,
                                       forward);
            }
        }
        for (int i = regionBlks - 2, j = 1; i >= 0; i--, j++) {
            Addr target_addr = blk_addr - j * blkSize;
            if (regionAddress(target_addr) == region_addr) {
                found |= add_candidate(i, target_addr, current);
            } else {
                found |= add_candidate(i, target_addr, backward);
            }
        }

        if (xsRtlPfFrameworkEnabled()) {
            stagePhtRegion(PhtRegionKind::Current, current, pfi.trigger_info);
            stagePhtRegion(PhtRegionKind::Forward, forward, pfi.trigger_info);
            stagePhtRegion(PhtRegionKind::Backward, backward, pfi.trigger_info);
        }

        DPRINTF(XSCompositePrefetcher, "pht entry pattern:\n");
        for (uint8_t i = 0; i < 2 * (regionBlks - 1); i++) {
            DPRINTFR(XSCompositePrefetcher, "%.2f ", pht_entry->hist[i].calcSaturation());
            if (i == regionBlks - 1) {
                DPRINTFR(XSCompositePrefetcher, "| ");
            }
        }
        DPRINTFR(XSCompositePrefetcher, "\n");
    }
    return found;
}

bool
XSCompositePrefetcher::sendPFWithFilter(const PrefetchInfo &pfi, Addr addr, std::vector<AddrPriority> &addresses,
                                        int prio, PrefetchSourceType src, int ahead_level)
{
    // Count generated prefetch
    prefetchStats.pfGenerated++;
    Addr page_key = sharedFilterKey(pfi, regionAddress(addr));
    Addr block_key = sharedBlockFilterKey(pfi, addr);

    if (ahead_level < 2 && pfPageLRUFilter.contains(page_key)) {
        DPRINTF(XSCompositePrefetcher, "Skip recently L1 prefetched page: %lx\n", regionAddress(addr));
        // Count filtered prefetch
        prefetchStats.pfFiltered++;
        return false;

    } else if (ahead_level == 2 && pfPageLRUFilterL2.contains(page_key)) {
        DPRINTF(XSCompositePrefetcher, "Skip recently L2 prefetched page: %lx\n", regionAddress(addr));
        // Count filtered prefetch
        prefetchStats.pfFiltered++;
        return false;

    } else if (ahead_level == 3 && pfPageLRUFilterL3.contains(page_key)) {
        DPRINTF(XSCompositePrefetcher, "Skip recently L3 prefetched page: %lx\n", regionAddress(addr));
        // Count filtered prefetch
        prefetchStats.pfFiltered++;
        return false;

    } else if (pfBlockLRUFilter.contains(block_key)) {
        DPRINTF(XSCompositePrefetcher, "Skip recently prefetched: %lx\n", addr);
        // Count filtered prefetch
        prefetchStats.pfFiltered++;
        return false;

    } else {
        if (!(src == PrefetchSourceType::SStream || src == PrefetchSourceType::StoreStream)) {
            pfBlockLRUFilter.insert(block_key, 0);
        }
        if (archDBer) {
            archDBer->l1PFTraceWrite(curTick(), pfi.getPC(), pfi.getAddr(), addr, src);
        }
        addresses.push_back(AddrPriority(addr, prio, src));
        if (ahead_level > 1) {
            assert(ahead_level == 2 || ahead_level == 3);
            addresses.back().pfahead_host = ahead_level;
            addresses.back().pfahead = true;
        } else {
            addresses.back().pfahead = false;
        }
        DPRINTF(XSCompositePrefetcher, "Send pf: %lx, target level: %i\n", addr, ahead_level);
        return true;
    }
}

void
XSCompositePrefetcher::sendStreamPF(const PrefetchInfo &pfi, Addr pf_tgt_addr, std::vector<AddrPriority> &addresses,
                                    boost::compute::detail::lru_cache<Addr, Addr> &Filter, bool decr, int pf_level)
{
    Addr pf_tgt_region = regionAddress(pf_tgt_addr);
    Addr pf_tgt_offset = regionOffset(pf_tgt_addr);
    PrefetchSourceType stream_type = PrefetchSourceType::SStream;
    if (pfi.isStore()) {
        stream_type = PrefetchSourceType::StoreStream;
        DPRINTF(XSCompositePrefetcher, "prefetch trigger come from store unit\n");
    }
    DPRINTF(XSCompositePrefetcher, "tgt addr: %x, offset: %d ,page: %lx\n", pf_tgt_addr, pf_tgt_offset, pf_tgt_region);
    for (int i = 0; i < regionBlks; i++) {
        Addr cur = pf_tgt_region * regionSize + i * blkSize;
        sendPFWithFilter(pfi, cur, addresses, regionBlks - i, stream_type, pf_level);
        DPRINTF(XSCompositePrefetcher, "pf addr: %x [%d] pf_level %d\n", cur, i, pf_level);
        fatal_if(i < 0, "i < 0\n");
    }
    ContextID context_id = pfi.hasContextId() ?
        pfi.contextId() : InvalidContextID;
    Filter.insert(contextKey(pf_tgt_region, context_id), 0);
}

void
XSCompositePrefetcher::updatePhtBits(bool accessed, bool early_update,
                                     bool re_act_mode, uint8_t hist_idx,
                                     PhtEntry *pht_entry,
                                     bool already_early_updated)
{
    if (accessed) {
        DPRINTF(XSCompositePrefetcher, "Inc conf hist_idx: %d\n", hist_idx);
        if (early_update) {
            pht_entry->hist.at(hist_idx) += 2;
        } else {
            if (!already_early_updated)
                pht_entry->hist.at(hist_idx) += 2;
            if (re_act_mode)
                pht_entry->hist.at(hist_idx) += 2;
        }
    } else {
        if ((!re_act_mode) && (!early_update))
            pht_entry->hist.at(hist_idx) -= 2;
    }
}

void
XSCompositePrefetcher::notifyFill(const PacketPtr &pkt)
{
    if (pkt->req->hasVaddr()) {
        stats.refillNotifyCount++;
        berti->notifyFill(pkt);
        ContextID context_id = pkt->req->hasContextId() ?
            pkt->req->contextId() : InvalidContextID;
        pfBlockLRUFilter.insert(
            sharedBlockFilterKey(pkt->req->getVaddr(), context_id), 0);
    }
}

XSCompositePrefetcher::XSCompositeStats::XSCompositeStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(allCntNum, statistics::units::Count::get(), "victim act access num"),
      ADD_STAT(actMNum, statistics::units::Count::get(), "victim act match num"),
      ADD_STAT(refillNotifyCount, statistics::units::Count::get(), "refill notify count"),
      ADD_STAT(bopTrainCount, statistics::units::Count::get(), "bop train count"),
      ADD_STAT(smsCurRegionoverride, statistics::units::Count::get(), "sms current region override prefetches"),
      ADD_STAT(smsIncrRegionoverride, statistics::units::Count::get(), "sms increased region override prefetches"),
      ADD_STAT(smsDecrRegionoverride, statistics::units::Count::get(), "sms decreased region override prefetches"),
      ADD_STAT(strideTrainCount, statistics::units::Count::get(), "stride train count"),
      ADD_STAT(strideTrainFilteredIssue, statistics::units::Count::get(),
               "SStride miss/stride-hit events rejected for lack of a scalar first issue"),
      ADD_STAT(streamTrainCount, statistics::units::Count::get(), "stream train count"),
      ADD_STAT(totalTrainCount, statistics::units::Count::get(), "total train count"),
      ADD_STAT(smsPhtIssuedL1, statistics::units::Count::get(),
               "SMS PHT candidates classified to L1"),
      ADD_STAT(smsPhtIssuedL2, statistics::units::Count::get(),
               "SMS PHT candidates classified to L2"),
      ADD_STAT(smsPhtIssuedL3, statistics::units::Count::get(),
               "SMS PHT candidates classified to L3"),
      ADD_STAT(smsPhtFiltered, statistics::units::Count::get(),
               "SMS PHT candidates rejected by confidence policy")
{
}

void
XSCompositePrefetcher::setParentInfo(System *sys, ProbeManager *pm, CacheAccessor* _cache, unsigned blk_size)
{
    Base::setParentInfo(sys, pm, _cache, blk_size);

    largeBOP->setParentInfo(sys, pm, _cache, blk_size);
    smallBOP->setParentInfo(sys, pm, _cache, blk_size);
    learnedBOP->setParentInfo(sys, pm, _cache, blk_size);

    berti->setParentInfo(sys, pm, _cache, blk_size);

    if (cmc)
        cmc->setParentInfo(sys, pm, _cache, blk_size);

    if (ipcp)
        ipcp->setParentInfo(sys, pm, _cache, blk_size);

    lldp->setParentInfo(sys, pm, _cache, blk_size);
}

void
XSCompositePrefetcher::addTLB(BaseTLB *tlb, bool functional)
{
    Base::addTLB(tlb, functional);
    lldp->addTLB(tlb, functional);
}

void
XSCompositePrefetcher::regProbeListeners()
{
    Queued::regProbeListeners();
    if (enableLLDP)
        lldp->regProbeListeners();
}

void
XSCompositePrefetcher::setPacketReadyCallback(
    std::function<void(Tick)> callback)
{
    if (enableLLDP)
        lldp->setPacketReadyCallback(callback);
    Base::setPacketReadyCallback(std::move(callback));
}

bool
XSCompositePrefetcher::hasPendingPacket()
{
    if (xsRtlPfFrameworkEnabled()) {
        return nextPrefetchReadyTime() <= curTick();
    } else {
        return Queued::hasPendingPacket() ||
            (enableLLDP && lldp->hasPendingPacket());
    }
}

PacketPtr
XSCompositePrefetcher::getPacket()
{
    if (xsRtlPfFrameworkEnabled()) {
        // Local issue and offload compete for the same L1 output.
        if (lastLocalTake == cpuCycle()) {
            return nullptr;
        }
        if (const auto selectedPrefetch = selectReadyPrefetch(1)) {
            lastLocalTake = cpuCycle();
            auto *pkt = takeReadyPrefetch(selectedPrefetch->source, 1,
                                          selectedPrefetch->handle);
            if (pkt) {
                recordIssuedPrefetch(pkt);
            }
            return pkt;
        }
        return nullptr;
    } else {
        const bool lldpReady = enableLLDP &&
            lldp->nextPrefetchReadyTime() <= curTick();
        const bool queuedReady = Queued::nextPrefetchReadyTime() <= curTick();
        if (lldpReady && (!queuedReady || preferLLDP)) {
            preferLLDP = false;
            return lldp->getPacket();
        }
        if (queuedReady) {
            preferLLDP = true;
            return Queued::getPacket();
        }
        return nullptr;
    }
}

Tick
XSCompositePrefetcher::nextPrefetchReadyTime() const
{
    if (xsRtlPfFrameworkEnabled()) {
        Tick readyTick = nextOutputReadyTime(1);
        if (readyTick != MaxTick && lastLocalTake == cpuCycle()) {
            readyTick = std::max(readyTick, nextCycle());
        }
        return readyTick;
    } else {
        const Tick parent = Queued::nextPrefetchReadyTime();
        return enableLLDP ? std::min(parent, lldp->nextPrefetchReadyTime()) : parent;
    }
}

lldp::Hint
XSCompositePrefetcher::loadTrain(const PacketPtr &pkt, bool miss)
{
    return enableLLDP ? lldp->loadTrain(pkt, miss) : lldp::Hint();
}

void
XSCompositePrefetcher::hintData(const lldp::Hint &hint,
                                 const PacketPtr &demand,
                                 const uint8_t *data, unsigned size)
{
    if (enableLLDP)
        lldp->hintData(hint, demand, data, size);
}

void
XSCompositePrefetcher::stageStreamStrideRegion(Addr base, uint64_t bits,
                                               unsigned level,
                                               const TriggerInfo &trigger)
{
    if (level > 1 && !hasHintDownStream()) {
        return;
    }

    const unsigned index = level - 1;
    const auto cycle = cpuCycle();
    // Training can run before the buffer event on the same clock edge.
    insertPendingStreamStrideRegion(index, cycle);

    auto &slot = pendingStreamStrideRegions[index];
    if (slot) {
        ++streamStrideFilters[index]->stats.inputConflicts;
        // Stream (including StoreStream) wins. Ties keep the first input.
        const bool streamReplacesStride =
            slot->trigger.pfSourceType == PrefetchSourceType::SStride &&
            trigger.pfSourceType != PrefetchSourceType::SStride;
        if (!streamReplacesStride) {
            return;
        }
    }
    slot = PendingStreamStrideRegion{cycle, base, bits, trigger};
    schedulePrefetchBufferProcessing();
}

void
XSCompositePrefetcher::insertPendingStreamStrideRegion(unsigned index,
                                                       uint64_t cycle)
{
    auto &slot = pendingStreamStrideRegions.at(index);
    if (!slot || slot->cycle == cycle) {
        return;
    }

    std::array<uint64_t, 3> bits{};
    bits[index] = slot->bits;
    // Stream/Stride translates each new region and sends low blocks first.
    streamStrideFilters[index]->tryInsert(
        *this, slot->base, /*decr=*/false, slot->trigger,
        /*allow_same_page=*/false, bits);
    slot.reset();
}

void
XSCompositePrefetcher::processPrefetchBuffers()
{
    const auto cycle = cpuCycle();
    for (unsigned i = 0; i < pendingStreamStrideRegions.size(); ++i) {
        insertPendingStreamStrideRegion(i, cycle);
    }
    issuePrefetchTranslations();
    // In-flight translations wake their consumers through the TLB callback.
    if (hasPendingPrefetchBufferWork()) {
        schedulePrefetchBufferProcessing();
    }
}

void
XSCompositePrefetcher::issuePrefetchTranslations()
{
    // Rotate across destination tables only after a successful grant.
    for (unsigned offset = 0; offset < streamStrideFilters.size(); ++offset) {
        const unsigned i = (nextStreamStrideTranslation + offset) %
            streamStrideFilters.size();
        if (streamStrideFilters[i]->issueTranslation(*this)) {
            nextStreamStrideTranslation = (i + 1) % streamStrideFilters.size();
            break;
        }
    }
    smsFilter.issueTranslation(*this);
}

bool
XSCompositePrefetcher::hasPendingPrefetchBufferWork() const
{
    if (smsFilter.hasPendingTranslation()) {
        return true;
    }
    for (unsigned i = 0; i < streamStrideFilters.size(); ++i) {
        if (pendingStreamStrideRegions[i] ||
            streamStrideFilters[i]->hasPendingTranslation()) {
            return true;
        }
    }
    return false;
}

const PrefetchFilter &
XSCompositePrefetcher::getPrefetchFilter(OutputSource source,
                                         unsigned destination) const
{
    switch (source) {
      case OutputSource::StreamStride:
        return *streamStrideFilters.at(destination - 1);
      case OutputSource::Sms:
        return smsFilter;
    }
    panic("Unknown L1 prefetch output source");
}

PrefetchFilter &
XSCompositePrefetcher::getPrefetchFilter(OutputSource source, unsigned destination)
{
    return const_cast<PrefetchFilter &>(
        std::as_const(*this).getPrefetchFilter(source, destination));
}

Tick
XSCompositePrefetcher::nextSourceReadyTime(OutputSource source,
                                           unsigned destination) const
{
    return getPrefetchFilter(source, destination).nextPrefetchReadyTime(destination);
}

Tick
XSCompositePrefetcher::nextOutputReadyTime(unsigned destination) const
{
    Tick readyTick = MaxTick;
    for (const auto source : outputPriority) {
        readyTick = std::min(readyTick, nextSourceReadyTime(source, destination));
    }
    return readyTick;
}

std::optional<ReadyPrefetch>
XSCompositePrefetcher::peekReadyPrefetch(OutputSource source,
                                         unsigned destination, Tick now) const
{
    return getPrefetchFilter(source, destination).peekReadyPrefetch(destination, now);
}

std::optional<XSCompositePrefetcher::SelectedPrefetch>
XSCompositePrefetcher::selectReadyPrefetch(unsigned destination) const
{
    const Tick now = curTick();
    for (const auto source : outputPriority) {
        if (const auto candidate = peekReadyPrefetch(source, destination, now)) {
            return SelectedPrefetch{source, candidate->handle};
        }
    }
    return std::nullopt;
}

PacketPtr
XSCompositePrefetcher::takeReadyPrefetch(OutputSource source, unsigned destination,
                                         uint64_t handle)
{
    return getPrefetchFilter(source, destination).takeReadyPrefetch(
        *this, destination, handle);
}

void
XSCompositePrefetcher::notifyPrefetchReady(Tick)
{
    const Tick localReadyTick = nextPrefetchReadyTime();
    if (localReadyTick != MaxTick) {
        Queued::notifyPrefetchReady(localReadyTick);
    }
    scheduleHints();
}

void
XSCompositePrefetcher::scheduleHints()
{
    if (!hasHintDownStream()) {
        return;
    }
    const Tick readyTick = std::min(nextOutputReadyTime(2), nextOutputReadyTime(3));
    if (readyTick == MaxTick && !pendingOffload) {
        return;
    }
    // Run at the next sender edge so both inter-level outputs get one grant
    // even when translation or training callbacks arrive during this cycle.
    const Tick when = std::max(nextCycle(), pendingOffload ? curTick() : readyTick);
    if (!sendHintEvent.scheduled()) {
        schedule(sendHintEvent, when);
    } else if (when < sendHintEvent.when()) {
        reschedule(sendHintEvent, when);
    }
}

void
XSCompositePrefetcher::sendHints()
{
    // Direct L2 hints take priority over offloaded L1 blocks.
    for (unsigned destination : {2, 3}) {
        Tick &last_hint = destination == 2 ? lastL2Hint : lastL3Hint;
        if (last_hint == cpuCycle()) {
            continue;
        }
        if (const auto selectedPrefetch = selectReadyPrefetch(destination)) {
            last_hint = cpuCycle();
            if (auto *pkt = takeReadyPrefetch(selectedPrefetch->source, destination,
                                              selectedPrefetch->handle)) {
                sendPrefetchHint(pkt, destination, curTick());
            }
        }
    }
    // Offload consumes both a local block and the L2 hint grant.
    if (pendingOffload && lastL2Hint != cpuCycle()) {
        pendingOffload = false;
        if (lastLocalTake != cpuCycle()) {
            if (const auto selectedPrefetch = selectReadyPrefetch(1)) {
                lastLocalTake = cpuCycle();
                lastL2Hint = cpuCycle();
                if (auto *pkt = takeReadyPrefetch(
                        selectedPrefetch->source, 1, selectedPrefetch->handle)) {
                    ++prefetchStats.pfOffloaded;
                    sendPrefetchHint(pkt, 2, curTick());
                }
            }
        }
    }
    scheduleHints();
}

void
XSCompositePrefetcher::offloadToDownStream()
{
    if (xsRtlPfFrameworkEnabled()) {
        if (selectReadyPrefetch(1)) {
            pendingOffload = true;
            scheduleHints();
        }
    } else {
        Queued::offloadToDownStream();
    }
}

void
XSCompositePrefetcher::stagePhtRegion(PhtRegionKind kind,
                                      RegionDestinations region,
                                      const TriggerInfo &trigger)
{
    if (!hasHintDownStream()) {
        region.bits[1] = 0;
        region.bits[2] = 0;
    }
    if (!region.allBits()) {
        return;
    }

    // A lookup can run before the insert event on the same clock edge.
    // Grant the old slots before latching any of this lookup's candidates.
    if (phtRegionInsertEvent.scheduled() &&
        phtRegionInsertEvent.when() == curTick()) {
        deschedule(phtRegionInsertEvent);
        insertNextPhtRegion();
    }

    auto &slot = pendingPhtRegions[static_cast<size_t>(kind)];
    if (slot) {
        switch (kind) {
          case PhtRegionKind::Current:
            ++stats.smsCurRegionoverride;
            break;
          case PhtRegionKind::Forward:
            ++stats.smsIncrRegionoverride;
            break;
          case PhtRegionKind::Backward:
            ++stats.smsDecrRegionoverride;
            break;
        }
    }
    slot.emplace(region, trigger);
    if (!phtRegionInsertEvent.scheduled()) {
        const Tick edge = clockEdge();
        schedule(phtRegionInsertEvent, edge == curTick() ? nextCycle() : edge);
    }
}

void
XSCompositePrefetcher::insertNextPhtRegion()
{
    for (auto kind : {PhtRegionKind::Current, PhtRegionKind::Forward,
                      PhtRegionKind::Backward}) {
        auto &slot = pendingPhtRegions[static_cast<size_t>(kind)];
        if (slot) {
            const auto &region = slot->region;
            // SMS can reuse the trigger's physical page for a new region.
            smsFilter.tryInsert(
                *this, region.regionAddr * regionSize,
                kind == PhtRegionKind::Backward, slot->trigger,
                /*allow_same_page=*/true, region.bits);
            slot.reset();
            break;
        }
    }
    if (std::any_of(pendingPhtRegions.begin(), pendingPhtRegions.end(),
                    [](const auto &slot) { return slot.has_value(); })) {
        schedule(phtRegionInsertEvent, nextCycle());
    }
}

}  // prefetch
}  // gem5
