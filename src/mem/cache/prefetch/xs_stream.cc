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
      depth(p.xs_stream_depth),
      badPreNum(0),
      enableAutoDepth(p.enable_auto_depth),
      enableL3StreamPre(p.enable_l3_stream_pre),
      allowCrossRegion(p.allow_cross_region),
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

// With ActivePage handling distant regions, fill at most one local L1 gap.
void
XsStreamPrefetcher::calculatePagePrefetch(
    const PrefetchInfo &pfi, std::vector<AddrPriority> &addresses,
    bool fillLocalGaps)
{
    bool active = false;
    bool decr = false;
    auto *entry = streamLookup(pfi, active, decr);
    if (!fillLocalGaps || !active || !entry->sawMiss)
        return;

    const Addr block = blockAddress(pfi.getAddr());
    const int pos = tagOffset(block);
    const int step = decr ? -1 : 1;
    const int previous = pos - step;
    const int target = pos + step * PAGE_LOOKAHEAD;
    if (previous < 0 || previous >= REGIONTAGNUM ||
        target < 0 || target >= REGIONTAGNUM)
        return;

    // Require a neighboring access in the stream direction, and skip
    // blocks already touched in this region.
    if (!(entry->bitVec & (Addr(1) << previous)) ||
        (entry->bitVec & (Addr(1) << target)))
        return;

    const Addr distance = PAGE_LOOKAHEAD * blkSize;
    const Addr addr = decr ? block - distance : block + distance;
    const auto source = pfi.isStore() ? PrefetchSourceType::StoreStream :
                                       PrefetchSourceType::SStream;
    sendPFWithFilter(pfi, addr, addresses, 1, source, 1, 1, entry);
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
        entry->sawMiss |= pfi.isCacheMiss();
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
    entry->sawMiss = pfi.isCacheMiss();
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
                    unsigned region_size, bool allow_cross_region,
                    Visit visit, Emit emit)
{
    assert(block_size && region_size && region_size % block_size == 0);
    assert(region_size / block_size <= 64);
    assert(start % block_size == 0);
    Addr region = start / region_size;
    uint64_t bits = 0;
    for (unsigned i = 0; i < degree; ++i) {
        const Addr target = start + Addr(i) * block_size;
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
            streamBlkFilter.insert(filter_key, 0);
            if (ahead_level > 1) {
                assert(ahead_level == 2 || ahead_level == 3);
                addresses.back().pfahead_host = ahead_level;
                addresses.back().pfahead = true;
            } else {
                addresses.back().pfahead = false;
            }
        }
    };
    pfi.setTriggerInfo_PFsrc(src);
    auto *buffer = ahead_level > 1 ? stridestream_pfFilter_l2l3 :
                                    stridestream_pfFilter_l1;
    forEachStreamRegion(addr, pf_degree, blkSize, regionSize,
        allowCrossRegion, add_target,
        [&](Addr region, uint64_t bits) {
            buffer->Insert(region, bits, 0, true, entry->decrMode,
                           pfi.isSecure(), ahead_level, &pfi.trigger_info);
        });
}


}
}
