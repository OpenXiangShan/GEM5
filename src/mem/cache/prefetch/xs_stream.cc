/*
 * Copyright (c) 2026 XiangShan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "mem/cache/prefetch/xs_stream.hh"

#include <cassert>
#include <cstdint>

#include "debug/XsStreamPrefetcher.hh"
#include "mem/cache/prefetch/associative_set_impl.hh"

namespace gem5
{
namespace prefetch
{

XsStreamPrefetcher::XsStreamPrefetcher(const XsStreamPrefetcherParams &p)
    : Queued(p),
      regionSize(p.region_size),
      initialDepth(p.xs_stream_depth),
      depth(initialDepth),
      enableAutoDepth(p.enable_auto_depth),
      enableL3StreamPre(p.enable_l3_stream_pre),
      allowCrossRegion(p.allow_cross_region),
      strictActive(p.strict_active),
      l2Depth(p.xs_stream_l2_depth),
      l3Depth(p.xs_stream_l3_depth),
      stream_array(p.xs_stream_entries, p.xs_stream_entries, p.xs_stream_indexing_policy,
                   p.xs_stream_replacement_policy, STREAMEntry())
{
}

bool
XsStreamPrefetcher::isActiveNeighbor(const STREAMEntry *entry) const
{
    return entry && entry->active &&
           (!strictActive || entry->cnt > ACTIVETHRESHOLD);
}

void
XsStreamPrefetcher::updateDepth()
{
    // A late prefetch predicted the right block but needed more lead.
    const unsigned matched = useful + lateMatches;
    const unsigned total = matched + unused;
    const bool shorten = depth == initialDepth && depth > 1 &&
        total >= DEPTH_MIN_SAMPLES &&
        100 * matched < DEPTH_LOW_MATCH_PCT * total;
    const bool restore = depth != initialDepth &&
        matched >= DEPTH_MIN_SAMPLES &&
        100 * matched >= DEPTH_HIGH_MATCH_PCT * total &&
        100 * lateMatches >= DEPTH_LATE_PCT * matched;

    // Require consecutive windows and let old requests drain after
    // a switch. Only one direction is possible at each depth.
    if (cooldown) {
        --cooldown;
    } else if (!shorten && !restore) {
        votes = 0;
    } else if (++votes == DEPTH_CONFIRM_WINDOWS) {
        depth = shorten ? initialDepth / 2 : initialDepth;
        DPRINTF(XsStreamPrefetcher, "L1 depth changed to %d\n", depth);
        votes = 0;
        cooldown = DEPTH_COOLDOWN_WINDOWS;
    }
    demands = useful = unused = lateMatches = 0;
}

void
XsStreamPrefetcher::calculatePrefetch(const PrefetchInfo &pfi,
                                      std::vector<AddrPriority> &addresses)
{
    Addr block_addr = blockAddress(pfi.getAddr());
    PrefetchSourceType stream_type = PrefetchSourceType::SStream;
    bool in_active_page = false;
    bool decr = false;
    if (pfi.isStore()) {
        stream_type = PrefetchSourceType::StoreStream;
        DPRINTF(XsStreamPrefetcher, "prefetch trigger come from store unit\n");
    }
    STREAMEntry *entry = streamLookup(pfi, in_active_page, decr);
    if (in_active_page) {
        Addr pf_stream_l1 = decr ? block_addr - depth * blkSize : block_addr + depth * blkSize;
        sendPFWithFilter(pfi, pf_stream_l1, addresses, 1, stream_type, L1BLKDEGREE, 1, entry);
        const auto l2_depth = l2Depth ? l2Depth : (initialDepth << l2Ratio);
        Addr pf_stream_l2 = decr ? block_addr - l2_depth * blkSize :
                                   block_addr + l2_depth * blkSize;
        sendPFWithFilter(pfi, pf_stream_l2, addresses, 1, stream_type, L2BLKDEGREE, 2, entry);
        if (enableL3StreamPre) {
            const Addr l3_distance = (l3Depth ? l3Depth : (initialDepth << l3Ratio)) * Addr(blkSize);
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

namespace
{

// Visit exactly the targets packed into each region bitmap so discarded
// blocks never enter the address filters or prefetch statistics.
template <class Visit, class Emit>
void
forEachStreamRegion(Addr start, unsigned degree, unsigned block_size,
                    unsigned region_size, bool allow_cross_region, bool decr,
                    Visit visit, Emit emit)
{
    assert(block_size && region_size && region_size % block_size == 0);
    assert(region_size / block_size <= 64);
    assert(start % block_size == 0);
    Addr region = start / region_size;
    uint64_t bits = 0;
    for (unsigned i = 0; i < degree; ++i) {
        const Addr offset = Addr(i) * block_size;
        const Addr target = decr ? start - offset : start + offset;
        const Addr target_region = target / region_size;
        if (target_region != region) {
            emit(region, bits);
            if (!allow_cross_region)
                return;
            region = target_region;
            bits = 0;
        }
        visit(target);
        bits |= uint64_t(1) << ((target % region_size) / block_size);
    }
    if (bits)
        emit(region, bits);
}

} // anonymous namespace

void
XsStreamPrefetcher::sendPFWithFilter(const PrefetchInfo &pfi, Addr addr, std::vector<AddrPriority> &addresses,
                                     int prio, PrefetchSourceType src, int pf_degree, int ahead_level, STREAMEntry *entry)
{
    if (xsRtlPfFrameworkEnabled()) {
        // Each destination arbitrates one region per cycle.
        pfi.setTriggerInfo_PFsrc(src);
        forEachStreamRegion(addr, pf_degree, blkSize, regionSize,
            /*allow_cross_region=*/false, entry->decrMode,
            [&](Addr) { ++prefetchStats.pfGenerated; },
            [&](Addr region, uint64_t bits) {
                insertRegion(region * regionSize, bits, ahead_level,
                             pfi.trigger_info);
            });
        return;
    }

    auto add_target = [&](Addr pf_addr) {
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
            if (ahead_level > 1) {
                assert(ahead_level == 2 || ahead_level == 3);
                addresses.back().pfahead_host = ahead_level;
                addresses.back().pfahead = true;
            } else {
                addresses.back().pfahead = false;
            }
        }
    };
    forEachStreamRegion(addr, pf_degree, blkSize, regionSize,
        allowCrossRegion, /*decr=*/false, add_target, [](Addr, uint64_t) {});
}


}
}
