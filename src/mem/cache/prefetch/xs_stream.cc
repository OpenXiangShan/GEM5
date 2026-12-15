#include "mem/cache/prefetch/xs_stream.hh"

#include "debug/XsStreamPrefetcher.hh"
#include "mem/cache/prefetch/associative_set_impl.hh"

namespace gem5
{
namespace prefetch
{

XsStreamPrefetcher::XsStreamPrefetcher(const XsStreamPrefetcherParams &p)
    : Queued(p),
      regionSize(p.region_size),
      regionBlks(p.region_size / p.block_size),    
      depth(p.xs_stream_depth),
      badPreNum(0),
      enableAutoDepth(p.enable_auto_depth),
      enableL3StreamPre(p.enable_l3_stream_pre),
      strictActive(p.strict_active),
      l2Depth(p.xs_stream_l2_depth),
      l3Depth(p.xs_stream_l3_depth),
      stream_array(p.xs_stream_entries, p.xs_stream_entries, p.xs_stream_indexing_policy,
                   p.xs_stream_replacement_policy, STREAMEntry()),
      streamBlkFilter(pfFilterSize)
{
}

bool
XsStreamPrefetcher::isActiveNeighbor(const STREAMEntry *entry) const
{
    return entry && entry->active &&
           (!strictActive || entry->cnt > ACTIVETHRESHOLD);
}

void
XsStreamPrefetcher::calculatePrefetch(const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses, int late_num)
{
    Addr pc = pfi.getPC();
    Addr vaddr = pfi.getAddr();
    Addr block_addr = blockAddress(vaddr);
    ContextID context_id = pfi.hasContextId() ?
        pfi.contextId() : InvalidContextID;
    PrefetchSourceType stream_type = PrefetchSourceType::SStream;
    bool in_active_page = false;
    bool decr = false;
    if (pfi.isStore()) {
        stream_type = PrefetchSourceType::StoreStream;
        DPRINTF(XsStreamPrefetcher, "prefetch trigger come from store unit\n");
    }
    if (pfi.isCacheMiss() &&
        streamBlkFilter.contains(contextKey(block_addr, context_id))) {
        badPreNum++;
    }
    STREAMEntry *entry = streamLookup(pfi, in_active_page, decr);
    if ((issuedPrefetches >= VALIDITYCHECKINTERVAL) && (enableAutoDepth)) {
        if ((double)late_num / issuedPrefetches >= LATECOVERAGE) {
            if (depth != DEPTHRIGHT)
                depth = depth << DEPTHSTEP;
        }
        if (badPreNum > LATEMISSTHRESHOLD) {
            badPreNum = 0;
            if (depth != DEPTHLEFT) {
                depth = depth >> DEPTHSTEP;
            }
        }
        issuedPrefetches = 0;
    }

    if (in_active_page) {
        Addr pf_stream_l1 = decr ? block_addr - depth * blkSize : block_addr + depth * blkSize;
        sendPFWithFilter(pfi, pf_stream_l1, addresses, 1, stream_type, L1BLKDEGREE, 1, entry);
        const auto l2_depth = l2Depth ? l2Depth : (depth << l2Ratio);
        Addr pf_stream_l2 = decr ? block_addr - l2_depth * blkSize :
                                   block_addr + l2_depth * blkSize;
        sendPFWithFilter(pfi, pf_stream_l2, addresses, 1, stream_type, L2BLKDEGREE, 2, entry);
        if (enableL3StreamPre) {
            const Addr l3_distance = (l3Depth ? l3Depth : (depth << l3Ratio)) * Addr(blkSize);
            Addr pf_stream_l3 = decr ? block_addr - l3_distance : block_addr + l3_distance;
            sendPFWithFilter(pfi, pf_stream_l3, addresses, 1, stream_type, L3BLKDEGREE, 3, entry);
        }
    }
}

XsStreamPrefetcher::STREAMEntry *
XsStreamPrefetcher::streamLookup(const PrefetchInfo &pfi, bool &in_active_page, bool &decr)
{
    Addr pc = pfi.getPC();
    Addr vaddr = pfi.getAddr();
    Addr vaddr_tag_num = tagAddress(vaddr);
    Addr vaddr_offset = tagOffset(vaddr);
    bool secure = pfi.isSecure();
    ContextID context_id = pfi.hasContextId() ?
        pfi.contextId() : InvalidContextID;

    STREAMEntry *entry = stream_array.findEntry(
        contextKey(regionHashTag(vaddr_tag_num), context_id), secure);
    STREAMEntry *entry_plus = stream_array.findEntry(
        contextKey(regionHashTag(vaddr_tag_num + 1), context_id), secure);
    STREAMEntry *entry_min = stream_array.findEntry(
        contextKey(regionHashTag(vaddr_tag_num - 1), context_id), secure);

    const bool has_active_neighbor =
        isActiveNeighbor(entry_plus) || isActiveNeighbor(entry_min);

    if (entry) {
        stream_array.accessEntry(entry);
        uint64_t region_bit_accessed = 1UL << vaddr_offset;
        if (entry_plus)
            entry->decrMode = true;
        if (has_active_neighbor || (entry->cnt > ACTIVETHRESHOLD))
            entry->active = true;
        in_active_page = entry->active;
        decr = entry->decrMode;
        if (!(entry->bitVec & region_bit_accessed)) {
            entry->bitVec |= region_bit_accessed;
            entry->cnt += 1;
        }
        return entry;
    }
    Addr stream_key =
        contextKey(regionHashTag(vaddr_tag_num), context_id);
    entry = stream_array.findVictim(stream_key);

    in_active_page = has_active_neighbor;
    decr = entry_plus != nullptr;
    entry->tag = regionHashTag(vaddr_tag_num);
    entry->decrMode = decr;
    entry->bitVec = 1UL << vaddr_offset;
    entry->cnt = 1;
    entry->active = in_active_page;
    entry->contextId = context_id;
    stream_array.insertEntry(stream_key, secure, entry);
    return entry;
}

void
XsStreamPrefetcher::sendPFWithFilter(const PrefetchInfo &pfi, Addr addr, std::vector<AddrPriority> &addresses,
                                     int prio, PrefetchSourceType src, int pf_degree, int ahead_level, STREAMEntry *entry)
{
    if (xsRtlPfFrameworkEnabled()) {
        // Pack this burst into one region mask for the target level.
        pfi.setTriggerInfo_PFsrc(src);
        const Addr region = regionAddress(addr);
        uint64_t bits = 0;
        for (int i = 0; i < pf_degree; ++i) {
            const Addr offset = Addr(i) * blkSize;
            const Addr block = entry->decrMode ? addr - offset : addr + offset;
            if (regionAddress(block) != region) {
                // The RTL vector contains only offsets in the target region.
                break;
            }
            ++prefetchStats.pfGenerated;
            bits |= uint64_t(1) << regionOffset(block);
        }
        insertRegion(region * regionSize, bits, ahead_level, pfi.trigger_info);
    } else {
        for (int i = 0; i < pf_degree; i++) {
            Addr pf_addr = addr + i * blkSize;

            // Count generated prefetch
            prefetchStats.pfGenerated++;

            Addr filter_key = sharedBlockFilterKey(pfi, pf_addr);
            if (filter->contains(filter_key)) {
                DPRINTF(XsStreamPrefetcher, "Skip recently prefetched: %lx\n", pf_addr);
                // Count filtered prefetch
                prefetchStats.pfFiltered++;
            } else {
                DPRINTF(XsStreamPrefetcher, "Send pf: %lx\n", pf_addr);
                filter->insert(filter_key, 0);
                addresses.push_back(AddrPriority(pf_addr, prio, src));
                streamBlkFilter.insert(filter_key, 0);
                if (ahead_level > 1) {
                    assert(ahead_level == 2 || ahead_level == 3);
                    addresses.back().pfahead_host = ahead_level;
                    addresses.back().pfahead = true;
                } else {
                    addresses.back().pfahead = false;
                }
            }
        }
    }
}


}
}
