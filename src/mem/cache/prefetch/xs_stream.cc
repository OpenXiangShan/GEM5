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

#include "base/logging.hh"
#include "debug/XsStreamPrefetcher.hh"
#include "debug/XsStreamDepth.hh"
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
      initialDepth(p.xs_stream_depth),
      enableFeedbackDepth(p.enable_feedback_depth),
      depthControl({p.stream_depth_min, p.stream_depth_max,
                    p.stream_depth_window, p.stream_depth_min_samples,
                    unsigned(p.stream_depth_low_useful_pct),
                    unsigned(p.stream_depth_high_useful_pct),
                    unsigned(p.stream_depth_late_pct), p.stream_depth_confirm_windows,
                    p.stream_depth_cooldown_windows, p.stream_depth_shrink_timely,
                    unsigned(p.stream_depth_timely_pct),
                    p.stream_depth_fallback_reversals,
                    p.stream_depth_fallback_low_quality,
                    p.stream_depth_fallback_window}, p.xs_stream_depth),
      enableDepthTrial(p.enable_depth_trial),
      depthTrial({p.stream_depth_trial_windows, p.stream_depth_trial_settle,
                  unsigned(p.stream_depth_trial_gain_pct),
                  unsigned(p.stream_depth_trial_loss_pct),
                  unsigned(p.stream_depth_trial_miss_tolerance_pct),
                  p.stream_depth_trial_max_rejects,
                  p.stream_depth_trial_hold_windows}, p.xs_stream_depth),
      depthFeedback(this),
      stream_array(p.xs_stream_entries, p.xs_stream_entries, p.xs_stream_indexing_policy,
                   p.xs_stream_replacement_policy, STREAMEntry()),
      streamBlkFilter(pfFilterSize)
{
    fatal_if(enableDepthTrial && !enableFeedbackDepth,
             "Depth trials require feedback control");
    fatal_if(enableDepthTrial && (!p.stream_depth_trial_windows ||
             !p.stream_depth_trial_max_rejects || !p.stream_depth_trial_hold_windows ||
             !p.stream_depth_trial_gain_pct || p.stream_depth_trial_gain_pct >= 100),
             "Invalid stream depth trial parameters");
    if (enableFeedbackDepth) {
        fatal_if(!p.stream_depth_fallback_window, "Fallback interval must be positive");
        const auto powerOfTwo = [](unsigned value) {
            return value && !(value & (value - 1));
        };
        fatal_if(enableAutoDepth, "Choose only one stream depth controller");
        fatal_if(!powerOfTwo(p.stream_depth_min) ||
                 !powerOfTwo(p.stream_depth_max) || !powerOfTwo(depth) ||
                 p.stream_depth_min > unsigned(depth) ||
                 p.stream_depth_max < unsigned(depth) ||
                 p.stream_depth_max > 512,
                 "Feedback depths must be powers of two in [1, 512] containing the initial depth");
        fatal_if(!p.stream_depth_window || !p.stream_depth_min_samples ||
                 !p.stream_depth_confirm_windows ||
                 p.stream_depth_low_useful_pct >= p.stream_depth_high_useful_pct ||
                 p.stream_depth_timely_pct >= p.stream_depth_late_pct,
                 "Invalid stream depth feedback windows or thresholds");
    }
    depthFeedback.windowsByDepth.init(10);
    for (unsigned i = 0; i < 10; ++i)
        depthFeedback.windowsByDepth.subname(i, std::to_string(1U << i));
}

XsStreamPrefetcher::DepthFeedbackStats::DepthFeedbackStats(statistics::Group *parent)
    : statistics::Group(parent, "depthFeedback"),
      ADD_STAT(demands, statistics::units::Count::get(), "L1 demand accesses"),
      ADD_STAT(useful, statistics::units::Count::get(), "Stream first-use outcomes"),
      ADD_STAT(unused, statistics::units::Count::get(), "Unused stream evictions"),
      ADD_STAT(late, statistics::units::Count::get(), "Demand overtakes stream queue or prefetch-only MSHR"),
      ADD_STAT(dequeued, statistics::units::Count::get(), "Composite stream dequeues"),
      ADD_STAT(windows, statistics::units::Count::get(), "Completed feedback windows"),
      ADD_STAT(increases, statistics::units::Count::get(), "L1 depth increases"),
      ADD_STAT(decreases, statistics::units::Count::get(), "L1 depth decreases"),
      ADD_STAT(sparse, statistics::units::Count::get(), "Windows lacking outcome samples"),
      ADD_STAT(cooldown, statistics::units::Count::get(), "Cooldown windows"),
      ADD_STAT(fallbacks, statistics::units::Count::get(), "Fixed-depth fallback events"),
      ADD_STAT(fixedWindows, statistics::units::Count::get(), "Windows after fallback"),
      ADD_STAT(trials, statistics::units::Count::get(), "Shadow depth trials started"),
      ADD_STAT(acceptedTrials, statistics::units::Count::get(), "Trials beating both fixed references"),
      ADD_STAT(rejectedTrials, statistics::units::Count::get(), "Rejected or aborted trials"),
      ADD_STAT(trialFixedWindows, statistics::units::Count::get(), "Fixed reference and verification windows"),
      ADD_STAT(trialAdaptiveWindows, statistics::units::Count::get(), "Trial and accepted depth windows"),
      ADD_STAT(trialLockedWindows, statistics::units::Count::get(), "Windows locked to fixed after rejection"),
      ADD_STAT(windowsByDepth, statistics::units::Count::get(), "Windows spent at each L1 depth")
{}

void
XsStreamPrefetcher::feedbackDemand(bool miss)
{
    if (!enableFeedbackDepth)
        return;
    if (!feedbackClockStarted) {
        feedbackWindowStart = curTick();
        feedbackClockStarted = true;
    }
    feedbackMisses += miss;
    depthFeedback.demands++;
    const auto result = depthControl.demand();
    if (!result.complete)
        return;
    const unsigned oldDepth = depth;
    unsigned nextDepth = result.after;
    if (enableDepthTrial) {
        const Tick elapsed = curTick() - feedbackWindowStart;
        const auto selected = depthTrial.observe(result.after, elapsed,
                                                 feedbackMisses, depthControl.fixed());
        using Mode = StreamDepthTrial::Mode;
        using Action = StreamDepthTrial::Action;
        depthFeedback.trials += selected.action == Action::Start;
        depthFeedback.acceptedTrials += selected.action == Action::Accept;
        depthFeedback.rejectedTrials += selected.action == Action::Reject ||
                                        selected.action == Action::EarlyReject;
        depthFeedback.trialFixedWindows += selected.before == Mode::Fixed ||
                                          selected.before == Mode::Verify;
        depthFeedback.trialAdaptiveWindows += selected.before == Mode::Trial ||
                                             selected.before == Mode::Adaptive;
        depthFeedback.trialLockedWindows += selected.before == Mode::Locked;
        nextDepth = depthTrial.depth();
        DPRINTF(XsStreamDepth,
                "Select mode_before=%u mode_after=%u action=%u fixed=%u "
                "proposal=%u old=%u new=%u ticks=%llu misses=%llu rejects=%u\n",
                unsigned(selected.before), unsigned(selected.after),
                unsigned(selected.action), initialDepth, result.after,
                oldDepth, nextDepth, elapsed, feedbackMisses, depthTrial.failures());
    }
    feedbackWindowStart = curTick();
    feedbackMisses = 0;
    depthFeedback.windows++;
    unsigned bin = 0;
    for (unsigned value = oldDepth; value > 1; value >>= 1)
        ++bin;
    depthFeedback.windowsByDepth[bin]++;
    depthFeedback.sparse += result.reason == StreamDepthControl::Reason::Sparse;
    depthFeedback.cooldown += result.reason == StreamDepthControl::Reason::Cooldown;
    depthFeedback.increases += nextDepth > oldDepth;
    depthFeedback.decreases += nextDepth < oldDepth;
    depthFeedback.fallbacks +=
        result.reason == StreamDepthControl::Reason::UnstableFallback ||
        result.reason == StreamDepthControl::Reason::PoorFallback;
    depthFeedback.fixedWindows += result.reason == StreamDepthControl::Reason::Fixed;
    depth = nextDepth;
    DPRINTF(XsStreamDepth,
            "Depth window old=%u new=%u reason=%u "
            "useful=%llu unused=%llu late=%llu dequeued=%llu\n",
            oldDepth, nextDepth, unsigned(result.reason),
            result.samples.useful, result.samples.unused,
            result.samples.late, result.samples.dequeued);
}

void
XsStreamPrefetcher::feedbackUseful()
{
    if (enableFeedbackDepth) {
        depthControl.useful();
        depthFeedback.useful++;
    }
}

void
XsStreamPrefetcher::feedbackUnused()
{
    if (enableFeedbackDepth) {
        depthControl.unused();
        depthFeedback.unused++;
    }
}

void
XsStreamPrefetcher::feedbackLate()
{
    if (enableFeedbackDepth) {
        depthControl.late();
        depthFeedback.late++;
    }
}

void
XsStreamPrefetcher::feedbackDequeued()
{
    if (enableFeedbackDepth) {
        depthControl.dequeued();
        depthFeedback.dequeued++;
    }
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
        const unsigned base_depth = enableFeedbackDepth ? initialDepth : depth;
        const auto l2_depth = l2Depth ? l2Depth : (base_depth << l2Ratio);
        Addr pf_stream_l2 = decr ? block_addr - l2_depth * blkSize :
                                   block_addr + l2_depth * blkSize;
        sendPFWithFilter(pfi, pf_stream_l2, addresses, 1, stream_type, L2BLKDEGREE, 2, entry);
        if (enableL3StreamPre) {
            const Addr l3_distance = (l3Depth ? l3Depth : (base_depth << l3Ratio)) * Addr(blkSize);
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
