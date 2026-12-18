#include "mem/cache/prefetch/compound_bop.hh"

#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>
#include <unordered_set>

#include "base/intmath.hh"
#include "base/logging.hh"
#include "base/stats/group.hh"
#include "debug/CompoundBOP.hh"
#include "mem/cache/base.hh"
#include "params/CompoundBOPPrefetcher.hh"

namespace gem5
{

GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

namespace
{

uint64_t
lowMask(unsigned bits)
{
    return bits >= 64 ? ~0ULL : ((1ULL << bits) - 1);
}

uint64_t
foldBitGroups(uint64_t value, unsigned high, unsigned low,
        unsigned group_width)
{
    assert(high >= low);
    assert(group_width > 0);

    uint64_t folded = 0;
    unsigned bit = low;
    while (bit + group_width - 1 <= high) {
        folded ^= (value >> bit) & lowMask(group_width);
        bit += group_width;
    }
    if (bit <= high) {
        folded ^= (value >> bit) & lowMask(high - bit + 1);
    }
    return folded & lowMask(group_width);
}

uint64_t
coveragePct(uint32_t coverage, uint32_t train_count)
{
    if (train_count == 0) {
        return 0;
    }
    return static_cast<uint64_t>(std::round(
        100.0 * static_cast<double>(coverage) / train_count));
}

} // anonymous namespace

size_t
CompoundBOP::RecentKeyHash::operator()(const RecentKey &key) const
{
    uint64_t value = key.addr;
    value ^= static_cast<uint64_t>(static_cast<uint32_t>(key.context)) << 1;
    value ^= static_cast<uint64_t>(key.secure) << 63;
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return static_cast<size_t>(value);
}

size_t
CompoundBOP::familyIndex(Family family)
{
    return static_cast<size_t>(family);
}

CompoundBOP::CompoundBOP(const CompoundBOPPrefetcherParams &p)
    : Queued(p),
      delivery(p.delivery_model),
      poolVotes(p.delivery_pool_votes),
      poolDomain(p.delivery_pool_domain),
      poolScale(p.delivery_pool_scale),
      borrowPort(p.delivery_borrow_port),
      thirdEntries(p.delivery_third_entries),
      globalMarginal(p.delivery_global_marginal),
      thirdParallel(p.delivery_third_parallel),
      thirdBypassPct(p.delivery_third_bypass_pct),
      keepExtraPct(p.delivery_third_keep_extra_pct),
      globalFeedback(p.delivery_global_feedback),
      holdPct(p.delivery_hold_pct),
      globalFallback(p.delivery_global_fallback),
      secondChance(p.delivery_second_chance),
      repeatHits(p.delivery_repeat_hits),
      teacherTestsPerAccess(p.teacher_tests_per_access),
      teacherScoreMax(p.teacher_score_max),
      teacherRoundMax(p.teacher_round_max),
      teacherFallbackBadScore(p.teacher_fallback_bad_score),
      teacherFamilyBadScore{{
          p.teacher_vbop_bad_score, p.teacher_pbop_bad_score}},
      rrEntries(p.rr_size),
      tagMask(lowMask(p.tag_bits)),
      rrDelayQueueSize(p.delay_queue_size),
      rrDelayTicks(cyclesToTicks(p.delay_queue_cycles)),
      crossPage(p.cross_page),
      studentVBOPSlots(p.student_vbop_slots),
      studentPBOPSlots(p.student_pbop_slots),
      firstGlobal(studentVBOPSlots + studentPBOPSlots),
      timedPBOPOverlap(p.student_timed_pbop_overlap),
      broadcastVBOP(p.student_broadcast_vbop),
      marginalExtra(p.student_marginal_extra),
      globalMode(static_cast<GlobalMode>(p.student_global_mode)),
      globalRoute(p.student_global_route),
      globalVerify(p.student_global_verify),
      globalResidualVote(p.student_global_residual_vote),
      globalConfirmPrimary(p.student_global_confirm_primary),
      globalPrimaryPolicy(static_cast<PrimaryPolicy>(
          p.student_global_primary_policy)),
      globalRetest(p.student_global_retest),
      globalRenewPct(p.student_global_renew_pct),
      globalReplacePct(p.student_global_replace_pct),
      globalGuardExtra(p.student_global_guard_extra),
      globalPairReset(static_cast<PairReset>(p.student_global_pair_reset)),
      globalChoice(static_cast<GlobalChoice>(p.student_global_choice)),
      globalMajorityMin(p.student_global_majority_min),
      globalWindow(p.student_global_window),
      globalSourceDepth(p.student_global_source_depth),
      globalEarly(p.student_global_early),
      globalColdOnly(p.student_global_cold_only),
      globalWaitTeacher(p.student_global_wait_teacher),
      globalCredit(p.student_global_credit),
      globalSourceMin(p.student_global_source_min),
      globalDropLimit(p.student_global_drop_limit),
      globalDenseVotes(p.student_global_dense_votes),
      globalWeakGuard(p.student_global_weak_guard),
      globalControlOffsets(p.student_global_control_offsets),
      globalResidualTap(p.student_global_residual_tap),
      globalTapOnly(p.student_global_tap_only),
      globalProtectPct(p.student_global_protect_pct),
      globalMinVotes(p.student_global_min_votes),
      globalMissOnly(p.student_global_miss_only),
      globalRRAnchor(p.student_global_rr_anchor),
      globalMinConfirm(p.student_global_min_confirm),
      globalMinGainPct(p.student_global_min_gain_pct),
      globalDelayEntries(p.student_global_delay_entries),
      studentConfAlpha(p.student_conf_alpha),
      studentFilterEntries(p.student_filter_entries),
      studentHashAddrBits(p.student_hash_addr_bits),
      studentDelayQueueSize(p.student_vbop_delay_queue_size),
      studentDelayTicks(cyclesToTicks(p.student_vbop_delay_cycles)),
      studentPrimaryThresholdPct(
          p.student_primary_coverage_threshold_pct),
      studentExtraThresholdPct(
          p.student_extra_marginal_threshold_pct),
      issueConfidenceThreshold(p.issue_confidence_threshold),
      issueConfidenceMax(p.issue_confidence_max),
      issueConfidencePassDecrement(
          p.issue_confidence_pass_decrement),
      issueConfidenceFailIncrement(p.issue_confidence_fail_increment),
      recentFilterEntries(p.recent_filter_entries),
      rrDelayQueueEvent(
          [this] { rrDelayQueueEventWrapper(); }, name() + ".rrDelay"),
      rrValid(delivery ? rrEntries : 0),
      deliveryEvent([this] { deliveryStep(); }, name() + ".delivery"),
      extraChoice(globalChoice),
      trainingTags(std::min<unsigned>(p.student_global_recent_entries, 256)),
      choiceInterval(p.student_global_choice_skip, p.student_global_choice_span),
      primaryFifo(p.primary_fifo_entries),
      extraFifo(p.extra_fifo_entries),
      thirdFifo(thirdEntries ? thirdEntries : 1),
      outputArbiter(p.primary_arbiter_slots, p.extra_arbiter_slots),
      stats(this, p.teacher_round_max,
          firstGlobal + (globalMode == GlobalMode::Off ? 0 : GlobalSlots),
          p.student_vbop_delay_queue_size)
{
    fatal_if(delivery && (!broadcastVBOP || timedPBOPOverlap ||
            !marginalExtra || teacherTestsPerAccess != 2 || rrEntries < 4 ||
            globalFeedback > 2 || recentFilterEntries ||
            firstGlobal + (globalMode == GlobalMode::Off ? 0 : GlobalSlots) > 8 ||
            (globalMode != GlobalMode::Off &&
             (globalVerify != Verification::FilterFromRR || globalRoute != 3 ||
              globalPrimaryPolicy == PrimaryPolicy::Mirror))),
        "%s: delivery requires two lanes, four RR banks, shared V broadcast, "
        "marginal selection, at most eight planes and buffer-only dedup", name());
    fatal_if(thirdEntries && (!delivery || !borrowPort ||
            globalVerify != Verification::FilterFromRR ||
            globalPairReset != PairReset::CurrentExtra || thirdEntries > 16),
        "%s: third input requires delivery, borrowing, current Extra "
        "verification and a FIFO of at most 16 entries", name());
    fatal_if((globalMarginal || thirdParallel) && !thirdEntries,
        "%s: additive scoring or a parallel output needs a third input", name());
    fatal_if(thirdBypassPct && (!thirdEntries || thirdBypassPct > 100 ||
            keepExtraPct >= 0),
        "%s: bypass requires a Global third lane and at most 100%%", name());
    fatal_if(keepExtraPct < -1 || keepExtraPct > 100 ||
            (keepExtraPct >= 0 && (!thirdEntries || globalMarginal)),
        "%s: keeping Extra third requires a third input, net scoring and "
        "a percentage in [0,100]", name());
    fatal_if(holdPct && (!delivery || !globalRetest || holdPct > 100),
        "%s: hold requires delivery retesting and at most 100%%", name());
    fatal_if(!delivery && (borrowPort || globalFeedback || globalFallback ||
            repeatHits), "%s: enable delivery_model for delivery options", name());
    fatal_if(teacherTestsPerAccess == 0,
        "%s: teacher_tests_per_access must be non-zero", name());
    fatal_if(teacherScoreMax == 0 || teacherRoundMax == 0,
        "%s: Teacher score and round thresholds must be non-zero", name());
    fatal_if(!isPowerOf2(rrEntries),
        "%s: rr_size must be a power of two", name());
    fatal_if(rrDelayQueueSize == 0,
        "%s: delay_queue_size must be non-zero", name());
    fatal_if(studentVBOPSlots == 0 || studentPBOPSlots == 0,
        "%s: both Student family partitions must be non-zero", name());
    fatal_if(globalRoute && (globalRoute > 4 || !globalWindow ||
            globalMode != GlobalMode::Extra || globalSourceDepth > 128 ||
            globalResidualTap || globalRRAnchor || globalMinConfirm ||
            p.student_global_near_hold != 1 || p.student_global_far_hold != 1),
        "%s: invalid fast Extra configuration", name());
    fatal_if(globalConfirmPrimary &&
            (globalVerify != Verification::FilterFromRR || globalSourceDepth != 16),
        "%s: Primary confirmation needs the RR-fed filter and depth 16", name());
    fatal_if((timedPBOPOverlap || broadcastVBOP) &&
            (studentDelayTicks != rrDelayTicks || !crossPage ||
             (globalMode != GlobalMode::Off &&
              globalVerify != Verification::FilterFromRR)),
        "%s: fixed broadcast requires equal delays, cross-page mode and "
        "either no Global or RR-fed scoring", name());
    fatal_if(globalPrimaryPolicy != PrimaryPolicy::Native &&
            (globalPrimaryPolicy > PrimaryPolicy::TimedFixed ||
             globalVerify != Verification::FilterFromRR ||
             globalConfirmPrimary || globalResidualVote ||
             (globalPrimaryPolicy == PrimaryPolicy::TimedFixed &&
              !timedPBOPOverlap)),
        "%s: invalid RR-fed Primary overlap policy", name());
    fatal_if(globalRenewPct && (!globalRetest || globalRenewPct > 100),
        "%s: a renewal threshold requires retesting and at most 100%%", name());
    fatal_if(globalChoice > GlobalChoice::TargetRR,
        "%s: invalid Global per-access choice", name());
    fatal_if(globalPairReset != PairReset::ExtraOnly &&
             (globalPairReset > PairReset::ScoresOnly ||
              globalVerify != Verification::FilterFromRR ||
              globalPrimaryPolicy == PrimaryPolicy::Mirror ||
              timedPBOPOverlap || (broadcastVBOP && !delivery)),
        "%s: paired reset requires RR-fed scoring without a separate "
        "Primary mirror or delayed fixed broadcasts", name());
    fatal_if((globalPairReset == PairReset::CurrentExtra ||
              globalPairReset == PairReset::ScoresOnly) &&
             (globalRoute != 3 || globalMajorityMin || globalGuardExtra ||
              extraChoice.tracksCredits() || choiceInterval.limited()),
        "%s: current-Extra scoring requires direct routing without "
        "cross-rival masks or warmup overrides", name());
    fatal_if(choiceInterval.limited() && !globalGuardExtra && !globalReplacePct &&
             globalChoice == GlobalChoice::Always &&
             !p.student_global_recent_entries,
        "%s: a diagnostic interval requires a live Extra selection policy", name());
    fatal_if(p.student_global_recent_entries &&
             (p.student_global_recent_entries < 32 ||
              p.student_global_recent_entries > 256 ||
              !isPowerOf2(p.student_global_recent_entries)),
        "%s: expected 32..256 power-of-two training tags", name());
    fatal_if((globalRetest || globalReplacePct || globalGuardExtra ||
              globalChoice != GlobalChoice::Always ||
              p.student_global_recent_entries) &&
            (globalVerify != Verification::FilterFromRR ||
             globalReplacePct > 100 || globalRoute != 3 || globalMajorityMin),
        "%s: retest and protected replacement require RR-fed routing mode 3 "
        "and a percentage in [0,100]", name());
    fatal_if(globalResidualVote && globalVerify < Verification::StrictRR,
        "%s: residual voting needs strict RR or filter verification", name());
    fatal_if(globalVerify == Verification::FilterFromRR &&
             (globalDelayEntries || !crossPage || studentDelayTicks != rrDelayTicks),
        "%s: RR-fed filter requires zero dedicated entries, cross-page "
        "predictions and equal RR/Student delays", name());
    fatal_if(globalVerify && (globalVerify > Verification::FilterFromRR ||
             globalRoute < 3 ||
             !globalMissOnly || globalCredit ||
             (globalDropLimit && !globalMajorityMin) ||
             globalWeakGuard || globalColdOnly || !globalSourceDepth),
        "%s: verification requires source-independent delayed miss voting", name());
    fatal_if(globalMajorityMin && (!globalVerify || !globalDropLimit ||
             globalMajorityMin > globalWindow),
        "%s: majority trials require verification and a drop limit", name());
    fatal_if((globalEarly || p.student_global_region_bits || globalCredit) &&
             !globalRoute, "%s: invalid options without routed discovery", name());
    fatal_if(globalWaitTeacher && !globalEarly,
        "%s: waiting for Teacher requires early issue", name());
    fatal_if(globalColdOnly && !globalEarly,
        "%s: cold-only routing requires early issue", name());
    fatal_if(globalSourceMin && (globalRoute < 1 || globalRoute > 2 ||
             globalSourceMin > UINT8_MAX || globalSourceMin > globalWindow),
        "%s: invalid routed PC support threshold", name());
    fatal_if(globalDropLimit && (!globalRoute || globalDropLimit > UINT8_MAX ||
             globalDropLimit > globalWindow),
        "%s: invalid routed RR drop threshold", name());
    fatal_if(globalDenseVotes && (!globalSourceMin ||
             globalDenseVotes < globalMinVotes || globalDenseVotes > UINT8_MAX),
        "%s: dense routing needs PC counts and a valid vote threshold", name());
    fatal_if(globalWeakGuard && (!globalRoute || globalWeakGuard > 2 ||
             (globalWeakGuard == 2 && (!globalSourceMin ||
                                      globalWindow < UINT8_MAX))),
        "%s: invalid minimum-vote route guard", name());
    if (p.student_global_region_bits) {
        fatal_if(p.student_global_region_bits < 6 ||
                 p.student_global_region_bits > 10 ||
                 (!globalVerify && globalSourceDepth != 1),
            "%s: regional history needs 6..10 bits and depth 1 unless "
            "verifying separate near and far sources", name());
        regionHistory.emplace(p.student_global_region_bits);
    }
    fatal_if(globalTapOnly && (!globalResidualTap || globalResidualTap % 4),
        "%s: tap-only history must have a positive multiple of four entries",
        name());
    fatal_if(globalResidualTap &&
            (globalMode != GlobalMode::Extra || globalResidualTap > 128 ||
             globalProtectPct > 100 || globalRRAnchor || globalMinConfirm ||
             p.student_global_near_hold != 1 || p.student_global_far_hold != 1),
        "%s: residual discovery requires Extra mode and a tap in [1,128]", name());
    fatal_if(p.student_global_mode > static_cast<unsigned>(GlobalMode::Both),
        "%s: student_global_mode must be in [0, 3]", name());
    fatal_if(globalMode != GlobalMode::Off &&
            (!p.student_global_near_hold || !p.student_global_far_hold ||
             !globalMinVotes || globalMinVotes > UINT8_MAX ||
             globalMinConfirm > UINT8_MAX || globalMinGainPct > 100 ||
             (globalRRAnchor && (p.student_global_near_hold != 1 ||
                                 p.student_global_far_hold != 1))),
        "%s: invalid global Student hold, vote or gain threshold", name());
    fatal_if(uint64_t(studentVBOPSlots) + studentPBOPSlots +
            (globalMode == GlobalMode::Off ? 0 : GlobalSlots) +
            (globalPrimaryPolicy == PrimaryPolicy::Mirror) > 64,
        "%s: Student slots exceed the 64-bit filter mask", name());
    fatal_if(!isPowerOf2(studentFilterEntries) ||
            studentFilterEntries < 1024,
        "%s: student_filter_entries must be a power of two >= 1024",
        name());
    fatal_if(studentHashAddrBits <= lBlkSize + 6 ||
            studentHashAddrBits > 64,
        "%s: invalid pairs_low9 address width", name());
    fatal_if(studentDelayQueueSize == 0,
        "%s: student_vbop_delay_queue_size must be non-zero", name());
    fatal_if(studentConfAlpha < 0.0 || studentConfAlpha > 1.0,
        "%s: student_conf_alpha must be in [0, 1]", name());
    fatal_if(studentPrimaryThresholdPct > 100 ||
            studentExtraThresholdPct > 100,
        "%s: Student coverage thresholds must be percentages", name());
    fatal_if(issueConfidenceMax > 15 ||
            issueConfidenceThreshold > issueConfidenceMax + 1,
        "%s: family issue confidence must fit in four bits", name());
    fatal_if(p.primary_fifo_entries == 0 || p.extra_fifo_entries == 0,
        "%s: Primary and Extra FIFO capacities must be non-zero", name());
    fatal_if(p.primary_arbiter_slots == 0 || p.extra_arbiter_slots == 0,
        "%s: arbitration slot counts must be non-zero", name());

    fatal_if(p.vbop_offsets.empty() || p.pbop_offsets.empty(),
        "%s: both Teacher offset families must be non-empty", name());

    std::unordered_set<int64_t> vbop_offsets;
    std::unordered_set<int64_t> pbop_offsets;
    for (const auto offset : p.vbop_offsets) {
        fatal_if(offset == 0, "%s: VBOP offset cannot be zero", name());
        fatal_if(!vbop_offsets.insert(offset).second,
            "%s: duplicate VBOP family offset %d", name(), offset);
    }
    for (const auto offset : p.pbop_offsets) {
        fatal_if(offset == 0, "%s: PBOP offset cannot be zero", name());
        fatal_if(!pbop_offsets.insert(offset).second,
            "%s: duplicate PBOP family offset %d", name(), offset);
        fatal_if(vbop_offsets.count(offset),
            "%s: offset %d belongs to both BOP families", name(), offset);
    }

    const auto merged_offsets = compound_bop::mergeFamilyOffsets(
        p.vbop_offsets, p.pbop_offsets);
    if (!globalControlOffsets.empty()) {
        fatal_if(!globalRoute || globalControlOffsets.size() != GlobalSlots,
            "%s: routed control requires a near and a far delta", name());
        for (size_t i = 0; i < GlobalSlots; ++i) {
            const int64_t delta = globalControlOffsets[i];
            fatal_if(!delta || std::abs(delta) > 1024 ||
                     (std::abs(delta) >= 32) != bool(i) ||
                     vbop_offsets.count(delta) || pbop_offsets.count(delta),
                "%s: control delta must be out of list and in its bank", name());
        }
    }
    teacherOffsets.reserve(merged_offsets.size());
    for (const auto &entry : merged_offsets) {
        teacherOffsets.push_back({
            entry.offset, 0, entry.family});
    }

    rrLeft.resize(rrEntries);
    rrRight.resize(rrEntries);

    studentEntries.resize(firstGlobal);
    fatal_if(poolVotes && (!delivery || globalMode != GlobalMode::Off ||
            poolVotes > 255 || poolDomain > 2 || poolScale > 8),
        "%s: invalid delivery nomination configuration", name());
    if (poolVotes) {
        std::vector<int> fixed = p.vbop_offsets;
        fixed.insert(fixed.end(), p.pbop_offsets.begin(), p.pbop_offsets.end());
        poolDiscovery.emplace_back(1, 1, 31, fixed);
        poolDiscovery.emplace_back(1, 32, 1024, fixed);
    }
    for (unsigned slot = 0; slot < firstGlobal; ++slot) {
        studentEntries[slot].family = slot < studentVBOPSlots ?
            Family::VBOP : Family::PBOP;
    }
    if (globalMode != GlobalMode::Off) {
        std::vector<int> fixed = p.vbop_offsets;
        fixed.insert(fixed.end(), p.pbop_offsets.begin(), p.pbop_offsets.end());
        discovery.emplace_back(p.student_global_near_hold, 1, 31, fixed);
        discovery.emplace_back(p.student_global_far_hold, 32, 1024, fixed);
        studentEntries.resize(firstGlobal + GlobalSlots);
        // Two global-by-fixed rows, plus the overlap of the global pair.
        if (!globalResidualTap && !globalRoute) {
            globalOverlap.resize(GlobalSlots * firstGlobal + 1);
        }
    }
    studentFilter.assign(studentFilterEntries, 0);
    crossFamilyOverlap.assign(studentVBOPSlots * studentPBOPSlots, 0);
    if (timedPBOPOverlap) {
        timedPBOPFilter.assign(studentFilterEntries, 0);
        timedCrossOverlap.assign(crossFamilyOverlap.size(), 0);
    }
}

CompoundBOP::Family
CompoundBOP::offsetFamily(int64_t offset) const
{
    for (const auto &entry : teacherOffsets) {
        if (entry.offset == offset) {
            return entry.family;
        }
    }
    panic("%s: offset %ld is not in the merged Teacher list", name(), offset);
}

unsigned
CompoundBOP::familySlotBegin(Family family) const
{
    return family == Family::VBOP ? 0 : studentVBOPSlots;
}

unsigned
CompoundBOP::familySlotEnd(Family family) const
{
    return family == Family::VBOP ?
        studentVBOPSlots : studentVBOPSlots + studentPBOPSlots;
}

unsigned
CompoundBOP::studentOccupancy() const
{
    return std::count_if(studentEntries.begin(), studentEntries.end(),
        [](const StudentEntry &entry) { return entry.valid; });
}

Addr
CompoundBOP::rrTag(Addr addr) const
{
    const unsigned rr_index_bits = floorLog2(rrEntries);
    const Addr line_addr = addr >> lBlkSize;
    return (line_addr >> rr_index_bits) & tagMask;
}

unsigned
CompoundBOP::rrIndex(Addr addr) const
{
    const unsigned rr_index_bits = floorLog2(rrEntries);
    const Addr line_addr = addr >> lBlkSize;
    const Addr mask = rrEntries - 1;
    return static_cast<unsigned>(
        ((line_addr & mask) ^ ((line_addr >> rr_index_bits) & mask)) & mask);
}

bool
CompoundBOP::testRR(Addr addr) const
{
    const unsigned index = rrIndex(addr);
    const Addr tag = rrTag(addr);
    if (delivery) {
        return rrValid[index] && rrLeft[index].hashAddr == tag;
    }
    return rrLeft[index].hashAddr == tag || rrRight[index].hashAddr == tag;
}

void
CompoundBOP::insertIntoRR(const RREntry &entry)
{
    rrLeft[rrIndex(entry.fullAddr)] = entry;
    if (delivery) {
        rrValid[rrIndex(entry.fullAddr)] = true;
    }
    rrInsertCount++;
    if (globalResidualTap) {
        if (residualHistory.size() == globalResidualTap) {
            residualHistory.pop_front();
        }
        const Addr line = entry.fullAddr >> lBlkSize;
        residualHistory.push_back(globalTapOnly ? uint16_t(line) : line);
    }
    if (!discovery.empty() && (globalRRAnchor || globalMinConfirm)) {
        globalReadyLine = entry.fullAddr >> lBlkSize;
    }
}

void
CompoundBOP::enqueueRR(Addr addr, std::optional<uint8_t> source)
{
    if (rrDelayQueue.size() >= rrDelayQueueSize) {
        stats.rrDelayQueueFullDropCount++;
        if (globalVerify == Verification::FilterFromRR &&
                studentEntries[firstGlobal + 1].valid) {
            stats.globalDelayDrops += 1 + (studentSelectedOffsets.size() == 2);
        }
        if (routeDrops < globalDropLimit) {
            ++routeDrops;
        }
        return;
    }

    const Tick ready_tick = (delivery ? nextCycle() : curTick()) + rrDelayTicks;
    rrDelayQueue.push_back({{addr, rrTag(addr)}, source, ready_tick});
    if (!delivery && !rrDelayQueueEvent.scheduled()) {
        schedule(rrDelayQueueEvent, ready_tick);
    }
}

void
CompoundBOP::consumeHistory(const DelayQueueEntry &ready)
{
    if (poolVotes) {
        const uint16_t line = ready.rrEntry.fullAddr >> lBlkSize;
        poolRegion.insert(line, 0);
        if (poolHistory.size() == 16) {
            poolHistory.pop_front();
        }
        poolHistory.push_back(line);
    }
    if (regionHistory && ready.source) {
        regionHistory->insert(ready.rrEntry.fullAddr >> lBlkSize,
                              *ready.source);
    }
    if (globalRoute && globalSourceDepth && ready.source &&
            (!regionHistory || globalSourceDepth > 1)) {
        if (routeHistory.size() == globalSourceDepth) {
            routeHistory.pop_front();
        }
        routeHistory.push_back({
            uint16_t(ready.rrEntry.fullAddr >> lBlkSize), *ready.source});
    }
}

void
CompoundBOP::rrDelayQueueEventWrapper()
{
    if (!rrDelayQueue.empty() &&
            rrDelayQueue.front().readyTick <= curTick()) {
        const auto &ready = rrDelayQueue.front();
        if ((timedPBOPOverlap || broadcastVBOP) && !skipExtraSources) {
            writeDelayedFixed(ready.rrEntry.fullAddr);
        }
        if (globalVerify == Verification::FilterFromRR) {
            writeDelayedSource(ready.rrEntry.fullAddr);
        } else if (skipExtraSources) {
            --skipExtraSources;
        }
        consumeHistory(ready);
        insertIntoRR(ready.rrEntry);
        rrDelayQueue.pop_front();
    }

    if (!rrDelayQueue.empty() &&
            rrDelayQueue.front().readyTick <= curTick()) {
        schedule(rrDelayQueueEvent, nextCycle());
    } else if (!rrDelayQueue.empty()) {
        schedule(rrDelayQueueEvent, rrDelayQueue.front().readyTick);
    }
}

bool
CompoundBOP::runTeacherTest(Addr addr, const PrefetchInfo &pfi,
        std::vector<int64_t> &qualified_winners)
{
    auto &entry = teacherOffsets[teacherOffsetIndex];
    const int64_t byte_offset =
        entry.offset * static_cast<int64_t>(blkSize);
    const Addr lookup_addr = addr - static_cast<Addr>(byte_offset);
    stats.teacherTestCount++;

    if (testRR(lookup_addr)) {
        if (archDBer) {
            archDBer->bopTrainTraceWrite(
                curTick(), lookup_addr, pfi.getAddr(), entry.offset,
                entry.score + 1, pfi.isCacheMiss());
        }
        entry.score++;
        if (entry.score > teacherBestScore) {
            teacherBestScore = entry.score;
            teacherPhaseBestOffset = entry.offset;
        }
    }

    teacherOffsetIndex++;
    if (teacherOffsetIndex != teacherOffsets.size()) {
        return false;
    }

    teacherOffsetIndex = 0;
    teacherRound++;
    if (teacherBestScore < teacherScoreMax &&
            teacherRound != teacherRoundMax) {
        return false;
    }

    commitTeacherPhase(qualified_winners);
    return true;
}

bool
CompoundBOP::runTeacherTests(Addr addr, const PrefetchInfo &pfi,
        std::vector<int64_t> &qualified_winners)
{
    for (unsigned test = 0; test < teacherTestsPerAccess; ++test) {
        if (delivery) {
            const auto offset = teacherOffsets[teacherOffsetIndex].offset;
            const unsigned bank = rrIndex(addr - offset * blkSize) & 3;
            if (rrReadMask & (1U << bank)) {
                stats.deliveryRrConflicts++;
                break;
            }
            rrReadMask |= 1U << bank;
        }
        if (runTeacherTest(addr, pfi, qualified_winners)) {
            return true;
        }
        if (delivery && !teacherOffsetIndex) {
            // Two cycles for RR responses. Do not start the next round
            // in the unused lane of the current demand.
            nextTrain = clockEdge(Cycles(3));
            break;
        }
    }
    return false;
}

void
CompoundBOP::commitTeacherPhase(
        std::vector<int64_t> &qualified_winners)
{
    stats.teacherPhaseCount++;
    stats.teacherRoundCount += teacherRound;

    for (const Family family : {Family::VBOP, Family::PBOP}) {
        const size_t family_idx = familyIndex(family);
        const TeacherOffsetEntry *winner = nullptr;
        for (const auto &entry : teacherOffsets) {
            if (entry.family != family) {
                continue;
            }
            if (!winner || entry.score > winner->score) {
                winner = &entry;
            }
        }
        assert(winner);

        const bool qualified = compound_bop::qualifies(
            winner->score, teacherFamilyBadScore[family_idx]);
        familyQualified[family_idx] = qualified;
        if (family == Family::VBOP) {
            stats.teacherVBOPBestScoreDist.sample(winner->score);
            if (qualified) {
                stats.teacherVBOPQualifiedCount++;
                stats.teacherVBOPWinnerOffsetDist.sample(winner->offset);
            } else {
                stats.teacherVBOPRejectedCount++;
            }
        } else {
            stats.teacherPBOPBestScoreDist.sample(winner->score);
            if (qualified) {
                stats.teacherPBOPQualifiedCount++;
                stats.teacherPBOPWinnerOffsetDist.sample(winner->offset);
            } else {
                stats.teacherPBOPRejectedCount++;
            }
        }
        if (qualified) {
            qualified_winners.push_back(winner->offset);
        }
    }

    teacherFallbackOffset = teacherPhaseBestOffset;
    teacherFallbackValid = compound_bop::qualifies(
        teacherBestScore, teacherFallbackBadScore);

    for (auto &entry : teacherOffsets) {
        entry.score = 0;
    }
    teacherBestScore = 0;
    teacherRound = 0;
    teacherPhaseBestOffset = 0;
}

void
CompoundBOP::updateFamilyIssueConfidence()
{
    for (const Family family : {Family::VBOP, Family::PBOP}) {
        const size_t index = familyIndex(family);
        familyIssueConfidence[index] =
            compound_bop::updatedIssueConfidence(
                familyIssueConfidence[index], familyQualified[index],
                issueConfidencePassDecrement,
                issueConfidenceFailIncrement, issueConfidenceMax);
        if (family == Family::VBOP) {
            stats.vbopIssueConfidenceDist.sample(
                familyIssueConfidence[index]);
        } else {
            stats.pbopIssueConfidenceDist.sample(
                familyIssueConfidence[index]);
        }
    }
}

unsigned
CompoundBOP::studentHashIndex(Addr line_addr) const
{
    constexpr unsigned raw_low_bits = 9;
    constexpr unsigned hash_start_bit = 6;
    const unsigned index_bits = floorLog2(studentFilterEntries);
    const unsigned hash_bits = index_bits - raw_low_bits;
    const unsigned line_addr_bits = studentHashAddrBits - lBlkSize;
    const uint64_t rtl_line_addr = line_addr & lowMask(line_addr_bits);
    const uint64_t folded_high = foldBitGroups(
        rtl_line_addr, line_addr_bits - 1, hash_start_bit, hash_bits);
    return static_cast<unsigned>(
        ((folded_high << raw_low_bits) |
         (rtl_line_addr & lowMask(raw_low_bits))) &
        (studentFilterEntries - 1));
}

void
CompoundBOP::studentInsertFilterMask(unsigned index, uint64_t mask)
{
    if (delivery) {
        filterWrites.push_back({clockEdge(Cycles(2)), index, mask});
    } else {
        studentFilter[index] |= mask;
    }
}

void
CompoundBOP::studentDrainDelayQueue()
{
    while (!globalDelayQueue.empty() &&
            globalDelayQueue.front().readyTick <= curTick()) {
        const auto entry = globalDelayQueue.front();
        globalDelayQueue.pop_front();
        studentInsertFilterMask(entry.filterIndex, entry.mask);
    }
    while (!studentDelayQueue.empty() &&
            studentDelayQueue.front().readyTick <= curTick()) {
        const auto entry = studentDelayQueue.front();
        studentDelayQueue.pop_front();
        studentInsertFilterMask(entry.filterIndex, entry.mask);
        stats.studentDelayQueueDrainCount++;
    }
    stats.studentDelayQueueOccupancyDist.sample(studentDelayQueue.size());
}

std::optional<unsigned>
CompoundBOP::predictionIndex(Addr train_addr, int64_t offset) const
{
    const __int128 predicted = static_cast<__int128>(train_addr) +
        static_cast<__int128>(offset) * blkSize;
    if (predicted < 0 ||
            predicted > std::numeric_limits<Addr>::max()) {
        return std::nullopt;
    }

    const Addr predicted_addr = static_cast<Addr>(predicted);
    if (!crossPage && !samePage(train_addr, predicted_addr)) {
        return std::nullopt;
    }
    return studentHashIndex(predicted_addr >> lBlkSize);
}

void
CompoundBOP::studentEnqueuePrediction(Addr train_addr, size_t slot)
{
    const auto &entry = studentEntries[slot];
    assert(entry.valid);
    if (broadcastVBOP && slot < studentVBOPSlots) {
        return;
    }
    const auto location = predictionIndex(train_addr, entry.offset);
    if (!location) {
        return;
    }
    const unsigned index = *location;
    const uint64_t mask = 1ULL << slot;
    if (entry.family == Family::PBOP) {
        studentInsertFilterMask(index, mask);
        return;
    }

    if (entry.global && globalDelayEntries) {
        if (globalDelayQueue.size() < globalDelayEntries) {
            globalDelayQueue.push_back(
                {curTick() + studentDelayTicks, index, mask});
        } else {
            stats.globalDelayDrops++;
        }
        return;
    }
    if (studentDelayQueue.size() >= studentDelayQueueSize) {
        if (entry.global) {
            stats.globalDelayDrops++;
        }
        stats.studentDelayQueueFullDropCount++;
        return;
    }
    studentDelayQueue.push_back(
        {curTick() + studentDelayTicks, index, mask});
    stats.studentDelayQueueInsertCount++;
    stats.studentDelayQueueOccupancyDist.sample(studentDelayQueue.size());
}

uint64_t
CompoundBOP::studentObserve(Addr addr)
{
    studentPhaseTrainCount++;
    if (studentOccupancy() == 0) {
        return 0;
    }

    studentDrainDelayQueue();
    const unsigned index = studentHashIndex(addr >> lBlkSize);
    const uint64_t hit_mask = studentFilter[index];
    if (timedPBOPOverlap) {
        timedHits = timedPBOPFilter[index];
    }

    for (size_t slot = 0; slot < studentEntries.size(); ++slot) {
        if ((globalResidualTap || globalRoute) && slot >= firstGlobal) {
            break;
        }
        if (studentEntries[slot].valid && (hit_mask & (1ULL << slot))) {
            studentEntries[slot].currentCoverage++;
            if (slot >= firstGlobal) {
                for (size_t other = 0; other < slot; ++other) {
                    if (hit_mask & (1ULL << other)) {
                        globalOverlap[globalOverlapIndex(other, slot)]++;
                    }
                }
            }
        }
    }

    for (unsigned vbop_slot = 0; vbop_slot < studentVBOPSlots;
            ++vbop_slot) {
        if (!studentEntries[vbop_slot].valid ||
                !(hit_mask & (1ULL << vbop_slot))) {
            continue;
        }
        for (unsigned pbop_local = 0; pbop_local < studentPBOPSlots;
                ++pbop_local) {
            const unsigned pbop_slot = studentVBOPSlots + pbop_local;
            if (studentEntries[pbop_slot].valid &&
                    (hit_mask & (1ULL << pbop_slot))) {
                const unsigned pair = vbop_slot * studentPBOPSlots + pbop_local;
                crossFamilyOverlap[pair]++;
                if (timedPBOPOverlap && (timedHits & (1ULL << pbop_slot))) {
                    timedCrossOverlap[pair]++;
                }
            }
        }
    }

    for (size_t slot = 0; slot < studentEntries.size(); ++slot) {
        if (studentEntries[slot].valid &&
                ((!globalResidualTap && !globalRoute) || slot < firstGlobal)) {
            studentEnqueuePrediction(addr, slot);
        }
    }
    return hit_mask;
}

size_t
CompoundBOP::globalOverlapIndex(size_t lhs, size_t rhs) const
{
    if (lhs > rhs) {
        std::swap(lhs, rhs);
    }
    assert(lhs < rhs && rhs >= firstGlobal && rhs < studentEntries.size());
    return (rhs - firstGlobal) * firstGlobal + lhs;
}

uint32_t
CompoundBOP::overlapFor(size_t lhs, size_t rhs) const
{
    if (lhs >= firstGlobal || rhs >= firstGlobal) {
        return globalOverlap[globalOverlapIndex(lhs, rhs)];
    }
    if (studentEntries[lhs].family == Family::PBOP) {
        if (timedPBOPOverlap) {
            // Only a delayed runner-up needs protection from a late
            // PBOP Primary. Leave the reverse ordering unchanged.
            assert(rhs < studentVBOPSlots);
            return timedCrossOverlap[rhs * studentPBOPSlots +
                                     lhs - studentVBOPSlots];
        }
        std::swap(lhs, rhs);
    }
    assert(studentEntries[lhs].family == Family::VBOP);
    assert(studentEntries[rhs].family == Family::PBOP);
    const size_t pbop_local = rhs - studentVBOPSlots;
    return crossFamilyOverlap[lhs * studentPBOPSlots + pbop_local];
}

void
CompoundBOP::updateStudentEntryConfidence()
{
    for (const Family family : {Family::VBOP, Family::PBOP}) {
        const auto best = compound_bop::pickBest(studentEntries, family);
        const auto worst = compound_bop::pickWorst(studentEntries, family);
        if (!best || !worst) {
            continue;
        }

        for (unsigned slot = familySlotBegin(family);
                slot < familySlotEnd(family); ++slot) {
            auto &entry = studentEntries[slot];
            if (!entry.valid) {
                continue;
            }
            double update = 0.0;
            if (slot == *best) {
                update = 1.0;
            }
            if (slot == *worst) {
                update = -1.0;
            }
            entry.confidence = entry.confidence * studentConfAlpha +
                update * (1.0 - studentConfAlpha);
            entry.lastCoverage = entry.currentCoverage;
        }
    }
}

void
CompoundBOP::insertTeacherWinner(int64_t offset)
{
    const Family family = offsetFamily(offset);
    const unsigned begin = familySlotBegin(family);
    const unsigned end = familySlotEnd(family);

    for (unsigned slot = begin; slot < end; ++slot) {
        if (studentEntries[slot].valid &&
                studentEntries[slot].offset == offset) {
            return;
        }
    }

    size_t target = end;
    for (unsigned slot = begin; slot < end; ++slot) {
        if (!studentEntries[slot].valid) {
            target = slot;
            break;
        }
    }
    if (target == end) {
        const auto victim = compound_bop::pickVictim(studentEntries, family);
        assert(victim);
        target = *victim;
        if (family == Family::VBOP) {
            stats.studentVBOPEvictedCount++;
        } else {
            stats.studentPBOPEvictedCount++;
        }
    }

    studentEntries[target] = {
        true, family, offset, 0.0, 0, 0};
    if (globalVerify >= Verification::FilterNative || globalResidualVote) {
        DPRINTF(CompoundBOP, "T %d %d\n", target, offset);
    }
    if (family == Family::VBOP) {
        stats.studentVBOPInjectedCount++;
    } else {
        stats.studentPBOPInjectedCount++;
    }
}

void
CompoundBOP::admitPoolNominee()
{
    const auto near = poolDiscovery[0].finishPhase();
    const auto far = poolDiscovery[1].finishPhase();
    const auto winner = far.count > near.count ? far : near;
    if (winner.count < poolVotes) {
        return;
    }
    const int64_t offset = compound_bop::poolDelta(winner.offset, poolScale);
    if (std::abs(offset) > 1024 ||
            std::any_of(teacherOffsets.begin(), teacherOffsets.end(),
                [offset](const auto &e) { return e.offset == offset; })) {
        return;
    }
    stats.globalProposed++;
    const Family family = (poolDomain == 1 ||
        (!poolDomain && std::abs(offset) >= 32)) ? Family::VBOP : Family::PBOP;
    // One discovered member per domain. Protect selected offsets and
    // the fresh Teacher admission even if the Teacher used the last slot.
    std::optional<unsigned> prior, empty, victim;
    for (unsigned i = familySlotBegin(family); i < familySlotEnd(family); ++i) {
        const auto &e = studentEntries[i];
        if (!e.valid) {
            if (!empty) {
                empty = i;
            }
            continue;
        }
        const bool selected = std::any_of(studentSelectedOffsets.begin(),
            studentSelectedOffsets.end(),
            [&e](const auto &s) { return s.offset == e.offset; });
        if (e.discovered) {
            if (selected || e.offset == offset) {
                return;
            }
            prior = i;
        } else if (!selected && e.confidence < 0 &&
                (!victim || compound_bop::victimKey(e) <
                            compound_bop::victimKey(studentEntries[*victim]))) {
            victim = i;
        }
    }
    const auto target = prior ? prior : (empty ? empty : victim);
    if (target) {
        auto &entry = studentEntries[*target];
        if (entry.valid && !entry.discovered) {
            stats.poolFixedEvictions++;
        }
        stats.poolAdmitted++;
        DPRINTF(CompoundBOP, "I %u %d %d %u\n", *target,
            entry.valid ? entry.offset : 0, offset, unsigned(winner.count));
        entry = {true, family, offset, 0.0, 0, 0, false, true};
    }
}

void
CompoundBOP::clearFilterBits(uint64_t mask)
{
    // The Student phase and the global window advance independently.
    // Remove in-flight predictions as well as visible bits for the old roles.
    for (auto &row : studentFilter) {
        row &= ~mask;
    }
    const auto invalidate = [mask](auto &queue) {
        queue.erase(std::remove_if(queue.begin(), queue.end(),
            [mask](const auto &entry) { return entry.mask & mask; }),
            queue.end());
    };
    invalidate(studentDelayQueue);
    invalidate(globalDelayQueue);
    invalidate(filterWrites);
}

void
CompoundBOP::updateFilterRoles()
{
    // Resolve offsets after Teacher insertion, so a recycled slot cannot
    // receive credit on behalf of a previously selected offset.
    const auto selected = [&](size_t rank) -> uint64_t {
        if (rank < studentSelectedOffsets.size()) {
            for (size_t i = 0; i < firstGlobal; ++i) {
                if (studentEntries[i].valid && studentEntries[i].offset ==
                        studentSelectedOffsets[rank].offset) {
                    return 1ULL << i;
                }
            }
        }
        return 0;
    };
    primaryMask = selected(0);
    extraMask = selected(1);
    DPRINTF(CompoundBOP, "F %llu %llu\n", primaryMask, extraMask);
}

void
CompoundBOP::writeDelayedFixed(Addr addr)
{
    // One RR source per cycle, fanned out only to the enabled columns.
    // Fixed columns have their own lifetime, independent of trial windows.
    const unsigned start = broadcastVBOP ? 0 : studentVBOPSlots;
    const unsigned end = timedPBOPOverlap ? firstGlobal : studentVBOPSlots;
    for (unsigned slot = start; slot < end; ++slot) {
        const auto &entry = studentEntries[slot];
        if (!entry.valid) {
            continue;
        }
        if (const auto index = predictionIndex(addr, entry.offset)) {
            if (slot < studentVBOPSlots) {
                studentInsertFilterMask(*index, 1ULL << slot);
            } else {
                timedPBOPFilter[*index] |= 1ULL << slot;
            }
            stats.studentBroadcastWrites++;
        }
    }
}

void
CompoundBOP::writeDelayedSource(Addr addr)
{
    // Sample the actual RR dequeue, including drops and scheduling slips.
    // A FIFO prefix counter excludes all sources predating a role change.
    const bool fresh_trial = skipTrialSources == 0;
    const bool fresh_extra = skipExtraSources == 0;
    if (!fresh_trial) {
        --skipTrialSources;
    }
    if (!fresh_extra) {
        --skipExtraSources;
    }
    const auto &trial = studentEntries[firstGlobal + 1];
    if (!trial.valid || !fresh_trial) {
        return;
    }
    const auto write = [&](int64_t offset, unsigned slot) {
        if (const auto index = predictionIndex(addr, offset)) {
            studentInsertFilterMask(*index, 1ULL << slot);
            stats.globalDelayInserts++;
        }
    };
    write(trial.offset, firstGlobal + 1);
    if (fresh_extra && studentSelectedOffsets.size() == 2) {
        write(studentSelectedOffsets[1].offset, firstGlobal);
    }
    if (fresh_extra && globalPrimaryPolicy == PrimaryPolicy::Mirror &&
            !studentSelectedOffsets.empty()) {
        write(studentSelectedOffsets.front().offset, firstGlobal + GlobalSlots);
    }
}

void
CompoundBOP::enqueueFilterTrial(Addr addr)
{
    const auto &trial = studentEntries[firstGlobal + 1];
    if (!trial.valid) {
        return;
    }
    const auto target = predictionIndex(addr, trial.offset);
    // The issuing slot needs only an offset register. Its filter column
    // can instead track the fixed Extra over exactly the trial's lifetime.
    const auto mirror = globalVerify == Verification::FilterMirror &&
        studentSelectedOffsets.size() == 2 ?
        predictionIndex(addr, studentSelectedOffsets[1].offset) : std::nullopt;
    const unsigned required = unsigned(target.has_value()) +
                              unsigned(mirror.has_value());
    auto &queue = globalDelayEntries ? globalDelayQueue : studentDelayQueue;
    const size_t capacity = globalDelayEntries ?
        globalDelayEntries : studentDelayQueueSize;
    // Fixed VBOP requests are enqueued first. Admit the two optional
    // writes together so the last free entry cannot bias the comparison.
    if (queue.size() + required > capacity) {
        stats.globalDelayDrops += required;
        if (!globalDelayEntries) {
            stats.studentDelayQueueFullDropCount += required;
        }
        return;
    }
    const Tick ready = curTick() + studentDelayTicks;
    if (target) {
        queue.push_back({ready, *target, 1ULL << (firstGlobal + 1)});
    }
    if (mirror) {
        queue.push_back({ready, *mirror, 1ULL << firstGlobal});
    }
    stats.globalDelayInserts += required;
    if (!globalDelayEntries) {
        stats.studentDelayQueueInsertCount += required;
    }
}

void
CompoundBOP::scoreGlobalTrial(Addr line, const PrefetchInfo &pfi,
                              uint64_t hits, bool merged)
{
    // At most one verification sample per cycle, including filter modes.
    const auto &trial = studentEntries[firstGlobal + 1];
    if (!trial.valid || curCycle() == lastVerifyCycle) {
        return;
    }
    const bool alternate = compound_bop::alternatingVerification(globalVerify);
    const bool miss = pfi.isCacheMiss() && !merged;
    if (!miss && !(globalVerify >= Verification::AlternateRR &&
            (pfi.isPfFirstHit() || merged) &&
            pfi.getXsMetadata().prefetchSource == PrefetchSourceType::HWP_BOP)) {
        return;
    }
    lastVerifyCycle = curCycle();
    const auto &active = studentEntries[firstGlobal];
    const bool retained = active.valid && active.offset == trial.offset;
    if (globalVerify >= Verification::FilterNative && !alternate) {
        const bool delayed = globalPrimaryPolicy == PrimaryPolicy::Mirror ?
            bool(hits & (1ULL << (firstGlobal + GlobalSlots))) :
            bool((timedHits | (hits & lowMask(studentVBOPSlots))) & primaryMask);
        const bool primary = compound_bop::primaryOverlap(
            globalPrimaryPolicy, hits & primaryMask, delayed, miss);
        const bool matched = hits & (1ULL << (firstGlobal + 1));
        const bool extra = hits & (globalVerify == Verification::FilterNative ?
            extraMask : 1ULL << firstGlobal);
        const auto credit = compound_bop::filterCredit(
            primary, matched, extra, miss, retained);
        verifyMatches += credit.trial;
        verifyCost += compound_bop::trialCost(credit, globalMarginal);
        if (((globalMarginal && thirdBypassPct) || keepExtraPct > 0) &&
                credit.extra && !credit.trial) {
            ++verifyExtraOnly;
        }
        if (extraChoice.tracksCredits()) {
            const int64_t offset = studentSelectedOffsets.size() == 2 ?
                studentSelectedOffsets[1].offset : 0;
            extraChoice.observe(credit, line, trial.offset, offset,
                pfi.hasPC() ? std::optional<Addr>(pfi.getPC()) : std::nullopt);
        }
        stats.globalPrimaryTrialOverlap += primary && matched;
        stats.globalPrimaryExtraOverlap += primary && extra;
        return;
    }
    const bool fixed = alternate && verifyFixed;
    verifyFixed = !verifyFixed;
    // A first hit may belong to the primary. Restrict trial credit to a
    // retained offset, without suppressing the incumbent's own evidence.
    if (globalVerify >= Verification::StrictRR && !fixed &&
            !pfi.isCacheMiss() && !retained) {
        return;
    }
    if (fixed && studentSelectedOffsets.size() != 2) {
        return;
    }
    if (globalVerify == Verification::FilterAlternate) {
        if (hits & (fixed ? extraMask : 1ULL << (firstGlobal + 1))) {
            ++(fixed ? verifyCost : verifyMatches);
        }
        return;
    }
    const auto offset = fixed ? studentSelectedOffsets[1].offset : trial.offset;
    const Addr addr = (line - offset) << lBlkSize;
    const auto &entry = rrLeft[rrIndex(addr)];
    if (entry.fullAddr && entry.hashAddr == rrTag(addr)) {
        ++(fixed ? verifyCost : verifyMatches);
    }
}

void
CompoundBOP::finishGlobalTrial()
{
    // Two global slots total. Slot 0 issues for one window while slot 1
    // evaluates a new candidate. The fixed Student never sees their scores.
    auto &active = studentEntries[firstGlobal];
    auto &trial = studentEntries[firstGlobal + 1];
    const unsigned threshold = compound_bop::verificationThreshold(
        globalMinGainPct, globalRenewPct, retesting);
    const bool pass = trial.valid && compound_bop::verifyExtra(
        verifyMatches, verifyCost, globalWindow, threshold,
        compound_bop::alternatingVerification(globalVerify));
    if (globalVerify >= Verification::FilterNative && trial.valid) {
        clearFilterBits(~lowMask(firstGlobal));
    }
    if (globalVerify == Verification::FilterFromRR) {
        skipTrialSources = rrDelayQueue.size();
    }
    active = trial;
    active.valid = pass;
    if (globalGuardExtra) {
        extraContinuity.advance();
    }
    if (extraChoice.tracksCredits()) {
        extraChoice.advance();
    }
    mayReplace = pass && (!globalReplacePct ||
        compound_bop::verifyExtra(verifyMatches, verifyCost, globalWindow,
                                  globalReplacePct, false));
    // In net mode the cost already includes all Extra-only observations.
    // In additive mode restore them for the two-lane replacement decision.
    const unsigned net_cost = verifyCost + (globalMarginal ? verifyExtraOnly : 0);
    bypassThird = mayReplace && (
        !compound_bop::keepExtra(verifyExtraOnly, globalWindow, keepExtraPct) ||
        (thirdBypassPct && compound_bop::verifyExtra(
            verifyMatches, net_cost, globalWindow,
            thirdBypassPct, false)));
    routeWinners[0] = pass ? routeWinners[1] : BopDiscovery::Vote{};
    if (pass) {
        stats.globalOpportunities++;
        stats.globalCoverageGain += verifyMatches - verifyCost;
        if (retesting) {
            stats.globalRetestWins++;
        }
    }

    const auto near = discovery[0].finishPhase();
    const auto far = discovery[1].finishPhase();
    const bool use_far = far.count > near.count;
    auto next = use_far ? far : near;
    const bool valid = next.count >= globalMinVotes;
    if (valid && !globalControlOffsets.empty()) {
        next.offset = globalControlOffsets[use_far];
    }
    DPRINTF(CompoundBOP, "V %d %d %d %d %d %d %d\n",
            trial.valid ? trial.offset : 0, verifyMatches, verifyCost,
            pass, next.offset, unsigned(next.count), valid);
    const bool hold = holdPct && pass && valid && !retesting &&
        next.offset != trial.offset && compound_bop::verifyExtra(
            verifyMatches, verifyCost, globalWindow, holdPct, false);
    if (hold) {
        stats.deliveryHeld++;
    }
    verifyMatches = verifyCost = verifyExtraOnly = 0;
    // A strong fresh winner may defer one challenger. Retesting always
    // starts from zero and never extends a failed candidate's lifetime.
    retesting = hold || compound_bop::retestWinner(globalRetest, pass, valid);
    if (retesting) {
        stats.globalRetested++;
    } else {
        trial = {valid, use_far ? Family::VBOP : Family::PBOP,
                 next.offset, 0.0, 0, 0, true};
        routeWinners[1] = valid ? next : BopDiscovery::Vote{};
    }
    if (globalMajorityMin) {
        const auto hot = majority.finish(globalMajorityMin);
        trialSource = !pass && valid && routeDrops < globalDropLimit ?
            hot : std::nullopt;
        DPRINTF(CompoundBOP, "M %d %d %d\n", unsigned(routeDrops),
                hot ? int(*hot) : -1, bool(trialSource));
        routeDrops = 0;
    }
    if (valid) {
        stats.globalProposed++;
    }
}

void
CompoundBOP::observeRoute(Addr line, std::optional<uint8_t> source, bool miss)
{
    stats.globalTrainCount++;
    if (globalSourceMin && source) {
        routeCounts.observe(*source);
    }
    if (!globalMissOnly || miss) {
        std::optional<BopRegionHistory::Source> anchor;
        const bool split = regionHistory && globalSourceDepth > 1;
        if (regionHistory) {
            // When split, each bank has one bounded source and one update.
            if (curCycle() != lastConfirmCycle) {
                lastConfirmCycle = curCycle();
                anchor = regionHistory->lookup(line);
                if (split && routeHistory.size() == globalSourceDepth) {
                    const int delta = compound_bop::tapDelta(
                        line, routeHistory.front().line);
                    discovery[1].observe(curCycle(), 32768 + delta, true, 32768);
                }
            }
        } else if (!routeHistory.empty() &&
                   routeHistory.size() >= globalSourceDepth) {
            anchor = routeHistory.front();
        }
        if (anchor) {
            const int delta = compound_bop::tapDelta(line, anchor->line);
            auto &learner = discovery[!split && std::abs(delta) >= 32];
            learner.observe(curCycle(), 32768 + delta, true, 32768, anchor->pc);
        }
    }
    if (!globalSourceDepth) {
        routeHistory.clear();
        if (source) {
            routeHistory.push_back({uint16_t(line), *source});
        }
    }
    if (++routeSamples < globalWindow) {
        return;
    }
    routeSamples = 0;
    if (globalVerify) {
        finishGlobalTrial();
        return;
    }
    const bool busy = globalDropLimit && routeDrops >= globalDropLimit;
    if (globalDropLimit) {
        DPRINTF(CompoundBOP, "D %d\n", unsigned(routeDrops));
        routeDrops = 0;
    }
    for (size_t i = 0; i < GlobalSlots; ++i) {
        auto vote = discovery[i].finishPhase();
        const auto support = globalSourceMin ?
            routeCounts.support(vote.source) : 0;
        const auto admission = compound_bop::admitRoute(
            vote.count, support, busy, globalMinVotes, globalSourceMin,
            globalDenseVotes);
        const bool valid = admission != compound_bop::Admission::Reject &&
            (vote.count > globalMinVotes || compound_bop::allowWeakRoute(
                vote.offset, support, globalWeakGuard));
        // Control the emitted value, keeping PC, admission and gates intact.
        if (valid && !globalControlOffsets.empty()) {
            vote.offset = globalControlOffsets[i];
        }
        routeWinners[i] = valid ? vote : BopDiscovery::Vote{};
        // Limit exceptional admissions even when normal routing is unlimited.
        unsigned credits = globalCredit;
        if (admission == compound_bop::Admission::Dense) {
            credits = credits ? std::min(credits, 8u) : 8;
        }
        routeBudget[i].reset();
        if (credits) {
            routeBudget[i] = compound_bop::routeCredits(vote.count, credits);
        }
        studentEntries[firstGlobal + i] = {
            valid, i ? Family::VBOP : Family::PBOP,
            vote.offset, 0.0, 0, 0, true};
        if (valid) {
            stats.globalProposed++;
        }
        DPRINTF(CompoundBOP, "W %d %d %d %d %d %d\n", i, vote.offset,
                unsigned(vote.source), unsigned(vote.count), valid, support);
    }
    if (globalSourceMin) {
        routeCounts.clear();
    }
}

void
CompoundBOP::routeExtra(const PrefetchInfo &pfi, uint8_t source,
                        std::vector<SelectedOffset> &selected)
{
    const Addr base = blockAddress(pfi.getAddr());
    const auto recent = [&](int64_t offset) {
        const Addr target = base + offset * static_cast<int64_t>(blkSize);
        return recentFilterSet.count(recentKey(pfi, target)) != 0;
    };
    if (trialSource && (!pfi.hasPC() ||
            uint8_t((pfi.getPC() >> 1) ^ (pfi.getPC() >> 9)) != *trialSource)) {
        return;
    }
    if ((globalRoute == 2 || globalRoute == 4 || trialSource) &&
            selected.size() == 2 &&
            !recent(selected[1].offset)) {
        return;
    }
    unsigned best = 0;
    std::optional<size_t> slot;
    const size_t issuable = globalVerify && !trialSource ? 1 : GlobalSlots;
    for (size_t i = 0; i < issuable; ++i) {
        const auto &vote = routeWinners[i];
        const auto family = studentEntries[firstGlobal + i].family;
        if (vote.count > best && routeBudget[i].value_or(1) &&
                (globalRoute >= 3 || vote.source == source) &&
                compound_bop::issueGateAllows(
                    familyIssueConfidence[familyIndex(family)],
                    issueConfidenceThreshold) && !recent(vote.offset)) {
            slot = i;
            best = vote.count;
        }
    }
    if (slot) {
        const auto &entry = studentEntries[firstGlobal + *slot];
        const bool same_domain = !selected.empty() &&
            selected.front().family == entry.family;
        if (delivery && same_domain && !borrowPort) {
            stats.deliveryBlocked++;
            return;
        }
        const bool live = selected.size() == 2 && !recent(selected[1].offset);
        const auto inRR = [&](int64_t offset) {
            const Addr target = base + offset * static_cast<int64_t>(blkSize);
            const auto &saved = rrLeft[rrIndex(target)];
            return saved.fullAddr && saved.hashAddr == rrTag(target);
        };
        const bool enforce_gain = globalReplacePct ||
            globalPairReset == PairReset::CurrentExtra;
        if (live && choiceInterval.enabled() && ((enforce_gain && !mayReplace) ||
                (globalGuardExtra && !extraContinuity.eligible()) ||
                trainingTags.contains((base >> lBlkSize) + entry.offset) ||
                (globalChoice == GlobalChoice::TargetRR && inRR(entry.offset) &&
                 !inRR(selected[1].offset)) ||
                extraChoice.preferExtra(base >> lBlkSize,
                    pfi.hasPC() ? std::optional<Addr>(pfi.getPC()) : std::nullopt,
                    pfi.isCacheMiss()))) {
            stats.globalExtraProtected++;
            DPRINTF(CompoundBOP, "K %llu %d %d\n",
                uint64_t(stats.globalTrainCount.value()), selected[1].offset,
                entry.offset);
            return;
        }
        const bool third = thirdEntries && live && !bypassThird;
        if (live && bypassThird) {
            stats.thirdBypass++;
        }
        if (delivery && same_domain && (!third || keepExtraPct >= 0)) {
            stats.deliveryBorrowed++;
        }
        if (delivery && studentSelectedValid && !studentSelectedEnable) {
            stats.deliveryFallback++;
        }
        if (routeBudget[*slot]) {
            --*routeBudget[*slot];
        }
        DPRINTF(CompoundBOP, "X %d %d %d %d %d\n", unsigned(source),
                selected.empty() ? 0 : selected[0].offset,
                selected.size() == 2 ? selected[1].offset : 0,
                entry.offset, *slot);
        if (globalVerify) {
            // The per-interval sequence disambiguates same-tick requests
            // when joining the choices with the ArchDB training stream.
            DPRINTF(CompoundBOP, "J %llu %d\n",
                uint64_t(stats.globalTrainCount.value()),
                live);
        }
        if (!studentSelectedValid) {
            stats.globalCold++;
        }
        if (selected.size() == 2 && !third) {
            selected.pop_back();
            stats.globalReplaced++;
        }
        if (selected.empty()) {
            stats.globalPrimary++;
        } else {
            stats.globalExtra++;
        }
        selected.push_back({entry.offset, entry.family, true});
        if (third && keepExtraPct >= 0) {
            // The winner takes exactly the lane it won in the two-way
            // design. Only the old Extra competes for idle output cycles.
            std::swap(selected[1], selected[2]);
            stats.thirdRescued++;
        }
    }
}

void
CompoundBOP::observeGlobal(Addr line, bool miss)
{
    stats.globalTrainCount++;
    if (globalResidualTap) {
        // Probe only delayed demand history. Use the active primary and
        // the fixed runner-up saved before the last global substitution.
        if (!miss || curCycle() == lastConfirmCycle) {
            return;
        }
        lastConfirmCycle = curCycle();
        // Four fixed taps share a subtraction result across all comparisons.
        std::array<int, 4> deltas{};
        if (globalTapOnly) {
            if (residualHistory.size() != globalResidualTap) {
                return;
            }
            for (size_t i = 0; i < deltas.size(); ++i) {
                const auto pos = i * globalResidualTap / deltas.size();
                deltas[i] = compound_bop::tapDelta(line, residualHistory[pos]);
            }
        }
        const auto hit = [&](int64_t offset) {
            if (globalTapOnly) {
                return offset && std::find(deltas.begin(), deltas.end(),
                                           offset) != deltas.end();
            }
            const Addr addr = (line - offset) << lBlkSize;
            return offset && addr && rrLeft[rrIndex(addr)].fullAddr == addr;
        };
        if (!studentSelectedOffsets.empty() &&
                hit(studentSelectedOffsets.front().offset)) {
            return;
        }
        residualExtraHits += hit(residualFixedExtra);
        for (size_t i = 0; i < GlobalSlots; ++i) {
            const auto &entry = studentEntries[firstGlobal + i];
            residualHits[i] += entry.valid && hit(entry.offset);
            if (residualHistory.size() == globalResidualTap) {
                if (globalTapOnly) {
                    // Bias both endpoints to preserve signed modular distance.
                    discovery[i].observe(curCycle(), 32768 + deltas[0],
                                         true, 32768);
                } else {
                    discovery[i].observe(curCycle(), line, true,
                                         residualHistory.front());
                }
            }
        }
        return;
    }
    // Reuse the line actually inserted by the RR event, including drops
    // and scheduling slips. No extra RR reads or unbounded history.
    if (!globalRRAnchor || globalReadyLine) {
        for (auto &learner : discovery) {
            learner.observe(curCycle(), line, !globalMissOnly || miss,
                globalRRAnchor ? globalReadyLine : std::nullopt);
        }
    }
    if (globalMinConfirm && globalReadyLine && miss &&
            curCycle() != lastConfirmCycle) {
        lastConfirmCycle = curCycle();
        for (size_t i = 0; i < GlobalSlots; ++i) {
            const auto &entry = studentEntries[firstGlobal + i];
            if (entry.valid && *globalReadyLine + entry.offset == line &&
                    globalConfirm[i] < UINT8_MAX) {
                globalConfirm[i]++;
            }
        }
    }
}

void
CompoundBOP::nominateGlobalOffsets()
{
    for (size_t i = 0; i < discovery.size(); ++i) {
        const auto vote = discovery[i].finishPhase();
        globalConfirm[i] = 0;
        const bool valid = vote.count >= globalMinVotes;
        if (valid) {
            stats.globalProposed++;
        }
        DPRINTF(CompoundBOP, "N %d %d %d %d\n",
            i, vote.offset, unsigned(vote.count), valid);
        // Each nomination has one full evaluation phase. Do not keep a
        // stale winner when support disappears.
        studentEntries[firstGlobal + i] = {
            valid, i == 0 ? Family::PBOP : Family::VBOP,
            vote.offset, 0.0, 0, 0, true};
    }
}

void
CompoundBOP::finishStudentPhase(
        const std::vector<int64_t> &teacher_winners)
{
    stats.studentPhaseCount++;
    stats.studentPoolOccupancyDist.sample(studentOccupancy());
    const auto selectedExtra = [this]() -> std::optional<int64_t> {
        if (studentSelectedOffsets.size() == 2) {
            return studentSelectedOffsets[1].offset;
        }
        return std::nullopt;
    };
    const auto old_extra = selectedExtra();
    studentSelectedOffsets.clear();

    const auto vbop_best =
        compound_bop::pickBest(studentEntries, Family::VBOP);
    const auto pbop_best =
        compound_bop::pickBest(studentEntries, Family::PBOP);

    if (vbop_best || pbop_best) {
        size_t primary = vbop_best ? *vbop_best : *pbop_best;
        std::optional<size_t> extra;
        if (vbop_best && pbop_best) {
            if (compound_bop::selectionKey(studentEntries[*pbop_best]) >
                    compound_bop::selectionKey(studentEntries[*vbop_best])) {
                primary = *pbop_best;
                extra = *vbop_best;
            } else {
                primary = *vbop_best;
                extra = *pbop_best;
            }
            if (marginalExtra) {
                const size_t winner = compound_bop::pickMarginal(
                    studentEntries, primary, *extra,
                    [this](size_t a, size_t b) { return overlapFor(a, b); },
                    delivery);
                if (winner != *extra) {
                    stats.studentMarginalChanges++;
                    extra = winner;
                }
            }
            if (delivery && secondChance && primary == *pbop_best &&
                    compound_bop::flipPrimary(
                        studentEntries[primary].currentCoverage,
                        studentEntries[*vbop_best].currentCoverage,
                        overlapFor(primary, *vbop_best), studentPhaseTrainCount,
                        studentPrimaryThresholdPct, studentExtraThresholdPct)) {
                extra = primary;
                primary = *vbop_best;
                stats.deliveryFlips++;
            }
        }

        if (!discovery.empty() && !globalResidualTap && !globalRoute) {
            // All global entries are replaced after this selection. Reject
            // unsupported entries only after their full evaluation phase.
            if (globalMinConfirm) {
                for (size_t i = 0; i < GlobalSlots; ++i) {
                    auto &entry = studentEntries[firstGlobal + i];
                    if (entry.valid) {
                        DPRINTF(CompoundBOP, "C %d %d %d\n", i, entry.offset,
                            unsigned(globalConfirm[i]));
                        entry.valid = globalConfirm[i] >= globalMinConfirm;
                    }
                }
            }
            const auto pair = compound_bop::challengePair(
                studentEntries, {primary, extra}, firstGlobal,
                studentPhaseTrainCount, studentPrimaryThresholdPct,
                studentExtraThresholdPct, globalMinGainPct,
                globalMode != GlobalMode::Extra,
                [this](size_t a, size_t b) { return overlapFor(a, b); });
            if (pair.gain) {
                stats.globalOpportunities++;
                stats.globalCoverageGain += pair.gain;
            }
            for (size_t g = firstGlobal; g < studentEntries.size(); ++g) {
                const auto &entry = studentEntries[g];
                if (entry.valid) {
                    DPRINTF(CompoundBOP, "G %d %d %d %d %d\n", g,
                        entry.offset, entry.currentCoverage,
                        overlapFor(primary, g), extra ? overlapFor(*extra, g) : 0);
                }
            }
            DPRINTF(CompoundBOP, "P %d %d %d %d %d %d %d %d\n",
                studentPhaseTrainCount, studentEntries[primary].offset,
                studentEntries[primary].currentCoverage,
                extra ? studentEntries[*extra].offset : 0,
                extra ? compound_bop::marginalCoverage(
                    studentEntries[*extra].currentCoverage,
                    overlapFor(primary, *extra)) : 0,
                studentEntries[pair.primary].offset,
                pair.extra ? studentEntries[*pair.extra].offset : 0, pair.gain);
            if (globalMode != GlobalMode::Shadow) {
                primary = pair.primary;
                extra = pair.extra;
            }
        }

        const uint32_t primary_coverage =
            studentEntries[primary].currentCoverage;
        studentSelectedValid = true;
        studentSelectedEnable =
            static_cast<uint64_t>(primary_coverage) * 100 >=
            static_cast<uint64_t>(studentPrimaryThresholdPct) *
                studentPhaseTrainCount;
        stats.studentPrimaryCoveragePctDist.sample(
            coveragePct(primary_coverage, studentPhaseTrainCount));

        if (studentSelectedEnable) {
            studentSelectedOffsets.push_back({
                studentEntries[primary].offset,
                studentEntries[primary].family,
                studentEntries[primary].global ||
                studentEntries[primary].discovered});
            if (studentSelectedOffsets.back().global) {
                stats.globalPrimary++;
            }
            stats.studentPrimaryOffsetDist.sample(
                studentEntries[primary].offset);

            if (extra) {
                const uint32_t overlap = overlapFor(primary, *extra);
                const uint32_t marginal = compound_bop::marginalCoverage(
                    studentEntries[*extra].currentCoverage, overlap);
                if (timedPBOPOverlap && primary >= studentVBOPSlots) {
                    const uint32_t raw = crossFamilyOverlap[
                        *extra * studentPBOPSlots + primary - studentVBOPSlots];
                    assert(raw >= overlap);
                    stats.studentTimedOverlapRemoved += raw - overlap;
                    const uint32_t old = compound_bop::marginalCoverage(
                        studentEntries[*extra].currentCoverage, raw);
                    if (compound_bop::meetsThreshold(marginal,
                            studentExtraThresholdPct, studentPhaseTrainCount) &&
                            !compound_bop::meetsThreshold(old,
                            studentExtraThresholdPct, studentPhaseTrainCount)) {
                        stats.studentTimedExtraAdmitted++;
                    }
                    DPRINTF(CompoundBOP, "O %u %u %u %u %u %u\n",
                        primary, *extra, raw, overlap, old, marginal);
                }
                stats.studentExtraMarginalPctDist.sample(
                    coveragePct(marginal, studentPhaseTrainCount));
                stats.studentCrossOverlapPctDist.sample(
                    coveragePct(overlap, studentPhaseTrainCount));
                if (static_cast<uint64_t>(marginal) * 100 >=
                        static_cast<uint64_t>(studentExtraThresholdPct) *
                            studentPhaseTrainCount) {
                    studentSelectedOffsets.push_back({
                        studentEntries[*extra].offset,
                        studentEntries[*extra].family,
                        studentEntries[*extra].global ||
                        studentEntries[*extra].discovered});
                    if (studentSelectedOffsets.back().global) {
                        stats.globalExtra++;
                    }
                }
            }
        }
    } else {
        studentSelectedValid = false;
        studentSelectedEnable = false;
    }

    if (globalResidualTap) {
        residualFixedExtra = studentSelectedOffsets.size() == 2 ?
            studentSelectedOffsets[1].offset : 0;
        if (!studentSelectedOffsets.empty()) {
            const auto main = studentSelectedOffsets.front().offset;
            uint32_t marginal = 0;
            if (residualFixedExtra) {
                const auto a = *vbop_best;
                const auto b = *pbop_best;
                const auto runner = studentEntries[a].offset == main ? b : a;
                marginal = compound_bop::marginalCoverage(
                    studentEntries[runner].currentCoverage, overlapFor(a, b));
            }
            // The RR score is relative to the previous phase's selection.
            // Protect the new fixed pair using its current filter marginal.
            const auto winner = compound_bop::residualWinner(
                residualHits, residualExtraHits, studentPhaseTrainCount,
                globalMinGainPct, marginal, globalProtectPct);
            DPRINTF(CompoundBOP, "R %d %d %d %d %d %d %d\n", main,
                residualFixedExtra, marginal, residualExtraHits,
                residualHits[0], residualHits[1], winner ? int(*winner) : -1);
            if (winner) {
                const auto &entry = studentEntries[firstGlobal + *winner];
                assert(entry.valid);
                studentSelectedOffsets.resize(1);
                studentSelectedOffsets.push_back({entry.offset, entry.family, true});
                stats.globalExtra++;
                stats.globalOpportunities++;
                stats.globalCoverageGain += residualHits[*winner] - residualExtraHits;
            }
        }
        residualHits.fill(0);
        residualExtraHits = 0;
    }
    const bool extra_changed = old_extra != selectedExtra();
    if (globalGuardExtra && extra_changed) {
        extraContinuity.changed(routeSamples == 0);
    }
    if (studentSelectedOffsets.size() == 2) {
        stats.studentExtraOffsetDist.sample(studentSelectedOffsets[1].offset);
    }
    DPRINTF(CompoundBOP, "S %d %d %d\n", studentPhaseTrainCount,
        studentSelectedOffsets.empty() ? 0 : studentSelectedOffsets[0].offset,
        studentSelectedOffsets.size() < 2 ? 0 : studentSelectedOffsets[1].offset);
    updateStudentEntryConfidence();
    for (const auto winner : teacher_winners) {
        insertTeacherWinner(winner);
    }
    if (poolVotes) {
        admitPoolNominee();
    }
    if (!globalRoute) {
        nominateGlobalOffsets();
    }
    if (globalVerify >= Verification::FilterNative || globalResidualVote) {
        updateFilterRoles();
    }
    clearStudentPhase(extra_changed);
}

void
CompoundBOP::clearStudentPhase(bool extra_changed)
{
    std::fill(crossFamilyOverlap.begin(), crossFamilyOverlap.end(), 0);
    if (timedPBOPOverlap) {
        std::fill(timedPBOPFilter.begin(), timedPBOPFilter.end(), 0);
        std::fill(timedCrossOverlap.begin(), timedCrossOverlap.end(), 0);
        timedHits = 0;
    }
    // Clear each verification column together with its pending prefix.
    // The discovery window always closes on its original boundary.
    const auto clear = compound_bop::pairClear(globalPairReset, extra_changed);
    if (clear.scores) {
        // Only evidence against this rival counts at the next vote.
        verifyMatches = verifyCost = verifyExtraOnly = 0;
        if (globalPairReset == PairReset::CurrentExtra) {
            // The incumbent can still fill holes until the next vote.
            mayReplace = false;
            bypassThird = false;
        }
    }
    if ((broadcastVBOP && !delivery) || timedPBOPOverlap ||
            (globalVerify == Verification::FilterFromRR && clear.extra)) {
        skipExtraSources = rrDelayQueue.size();
    }
    if (clear.trial) {
        skipTrialSources = rrDelayQueue.size();
    }
    stats.studentDelayQueueOccupancyDist.sample(studentDelayQueue.size());
    if (globalVerify >= Verification::FilterNative) {
        // The fixed slots reset on every phase, independently of the pair.
        const uint64_t mirror = globalPrimaryPolicy == PrimaryPolicy::Mirror ?
            1ULL << (firstGlobal + GlobalSlots) : 0;
        clearFilterBits(lowMask(firstGlobal + clear.extra + clear.trial) | mirror);
    } else {
        std::fill(studentFilter.begin(), studentFilter.end(), 0);
        studentDelayQueue.clear();
        globalDelayQueue.clear();
    }
    std::fill(globalOverlap.begin(), globalOverlap.end(), 0);
    studentPhaseTrainCount = 0;
    for (auto &entry : studentEntries) {
        entry.currentCoverage = 0;
    }
}

CompoundBOP::RecentKey
CompoundBOP::recentKey(const PrefetchInfo &pfi, Addr addr) const
{
    return {
        blockAddress(addr),
        pfi.hasContextId() ? pfi.contextId() : InvalidContextID,
        pfi.isSecure(),
        delivery ? pfi.getPaddr() >> 12 : 0,
        delivery ? pfi.getRequestorId() : RequestorID(0),
        delivery && pfi.isWrite()};
}

bool
CompoundBOP::recentFilterAccept(const RecentKey &key)
{
    if (recentFilterEntries == 0) {
        return true;
    }
    if (recentFilterSet.find(key) != recentFilterSet.end()) {
        return false;
    }
    if (recentFilterOrder.size() == recentFilterEntries) {
        recentFilterSet.erase(recentFilterOrder.front());
        recentFilterOrder.pop_front();
    }
    recentFilterOrder.push_back(key);
    recentFilterSet.insert(key);
    return true;
}

void
CompoundBOP::enqueueCandidate(const PrefetchInfo &pfi, int64_t offset,
        Role role, bool global, Family port, bool third)
{
    const Addr train_addr = blockAddress(pfi.getAddr());
    const Addr prefetch_addr = train_addr + static_cast<Addr>(
        offset * static_cast<int64_t>(blkSize));

    prefetchStats.pfGenerated++;
    if (global) {
        stats.globalGenerated++;
    }
    if (third) {
        stats.thirdGenerated++;
    }
    stats.issuedOffsetDist.sample(offset);
    if (role == Role::Primary) {
        stats.primaryGeneratedCount++;
    } else {
        stats.extraGeneratedCount++;
    }

    if ((delivery && ((offset < 0 && prefetch_addr > train_addr) ||
                      (offset > 0 && prefetch_addr < train_addr))) ||
            (!crossPage && !samePage(train_addr, prefetch_addr))) {
        prefetchStats.pfFiltered++;
        return;
    }

    const RecentKey key = recentKey(pfi, prefetch_addr);
    const bool duplicate = delivery ? recentFilterSet.count(key) != 0 :
        !recentFilterAccept(key);
    if (duplicate) {
        prefetchStats.pfFiltered++;
        if (role == Role::Primary) {
            stats.primaryRecentFilteredCount++;
        } else {
            stats.extraRecentFilteredCount++;
        }
        return;
    }

    auto &fifo = third ? thirdFifo :
        (port == Family::VBOP ? primaryFifo : extraFifo);
    if (delivery) {
        // The delivery buffers only deduplicate live requests, across
        // all queues. A full queue drops the newcomer.
        if (fifo.full()) {
            stats.deliveryFull++;
            if (third) {
                stats.thirdFull++;
            }
            return;
        }
        recentFilterSet.insert(key);
    }
    PendingRequest pending{
        AddrPriority(prefetch_addr, 32, PrefetchSourceType::HWP_BOP,
            pfi.trigger_info),
        role,
        key,
        curTick(),
        false, global};
    if (delivery) {
        fifo.push(std::move(pending));
        if (third) {
            stats.thirdEnqueued++;
        }
        if (role == Role::Primary) {
            stats.primaryEnqueuedCount++;
        } else {
            stats.extraEnqueuedCount++;
        }
    } else if (role == Role::Primary) {
        const auto overwritten = primaryFifo.push(std::move(pending));
        stats.primaryEnqueuedCount++;
        if (overwritten) {
            stats.primaryOverwrittenCount++;
        }
    } else {
        const auto overwritten = extraFifo.push(std::move(pending));
        stats.extraEnqueuedCount++;
        if (overwritten) {
            stats.extraOverwrittenCount++;
        }
    }
}

void
CompoundBOP::observeLocalFifoLate(const PrefetchInfo &pfi)
{
    const RecentKey demand = recentKey(pfi, pfi.getAddr());
    for (auto *fifo : {&primaryFifo, &extraFifo, &thirdFifo}) {
        for (auto &entry : fifo->entries()) {
            if (!entry.lateObserved && entry.key == demand) {
                entry.lateObserved = true;
                if (fifo == &thirdFifo) {
                    stats.thirdLocalLate++;
                }
                if (entry.role == Role::Primary) {
                    stats.primaryLocalLateCount++;
                } else {
                    stats.extraLocalLateCount++;
                }
            }
        }
    }
}

void
CompoundBOP::recordDownstreamLate(Addr addr)
{
    const Addr key = blockAddress(addr);
    const auto role = dequeuedRoleByAddress.find(key);
    if (role == dequeuedRoleByAddress.end() ||
            downstreamLateRecorded.find(key) !=
                downstreamLateRecorded.end()) {
        return;
    }
    if (role->second == Role::Primary) {
        stats.primaryDownstreamLateCount++;
    } else {
        stats.extraDownstreamLateCount++;
    }
    downstreamLateRecorded.insert(key);
}

void
CompoundBOP::recordRoleEvent(Addr addr,
        statistics::Scalar &primary_stat, statistics::Scalar &extra_stat,
        bool erase)
{
    const Addr key = blockAddress(addr);
    const auto role = dequeuedRoleByAddress.find(key);
    if (role == dequeuedRoleByAddress.end()) {
        return;
    }
    if (role->second == Role::Primary) {
        primary_stat++;
    } else {
        extra_stat++;
    }
    if (erase) {
        dequeuedRoleByAddress.erase(role);
        downstreamLateRecorded.erase(key);
    }
}

void
CompoundBOP::recordUseful(Addr addr)
{
    recordRoleEvent(
        addr, stats.primaryUsefulCount, stats.extraUsefulCount, true);
}

void
CompoundBOP::recordUnused(Addr addr)
{
    recordRoleEvent(
        addr, stats.primaryUnusedCount, stats.extraUnusedCount, true);
}

void
CompoundBOP::calculatePrefetch(const PrefetchInfo &pfi,
        std::vector<AddrPriority> &addresses)
{
    calculatePrefetch(pfi, addresses, false);
}

void
CompoundBOP::calculatePrefetch(const PrefetchInfo &pfi,
        std::vector<AddrPriority> &addresses, bool late, bool merged)
{
    (void)addresses;
    const Addr addr = blockAddress(pfi.getAddr());
    observeLocalFifoLate(pfi);
    if (late) {
        recordDownstreamLate(addr);
    }

    if (!delivery) {
        commitTraining(pfi);
        return;
    }
    // A normal acquire consumes the prefetched bit in delivery. gem5
    // retains ever-prefetched, so use the first hit as the default proxy.
    if (!pfi.isCacheMiss() && !pfi.isPfFirstHit() && !repeatHits) {
        stats.deliverySkippedHits++;
        return;
    }
    if (trainBuffer.size() == 4) {
        stats.deliveryTrainFull++;
        return;
    }
    // Do not copy data pointers owned by the caller's transient PFI.
    auto copy = std::make_unique<PrefetchInfo>(pfi, pfi.getAddr());
    copy->setXsMetadata(pfi.getXsMetadata());
    copy->setEverPrefetched(pfi.isEverPrefetched());
    copy->setPfHit(pfi.isPfHit());
    copy->setPfFirstHit(pfi.isPfFirstHit());
    if (pfi.trigger_info.pfi_old) {
        copy->trigger_info = pfi.trigger_info;
    }
    trainBuffer.push_back({std::move(copy), merged && pfi.isCacheMiss()});
    scheduleDelivery(nextCycle());
}

void
CompoundBOP::scheduleDelivery(Tick when)
{
    if (!deliveryEvent.scheduled()) {
        schedule(deliveryEvent, when);
    } else if (deliveryEvent.when() > when) {
        reschedule(deliveryEvent, when);
    }
}

void
CompoundBOP::deliveryStep()
{
    const Tick now = curTick();
    rrReadMask = 0;
    bool writing = false;
    while (!filterWrites.empty() && filterWrites.front().readyTick <= now) {
        const auto &cmd = filterWrites.front();
        studentFilter[cmd.filterIndex] |= cmd.mask;
        filterWrites.pop_front();
        writing = true;
    }

    if (tail && !phaseFreeze && now >= nextTrain) {
        issueOffsets(*tail, globalRoute ? std::optional<uint8_t>(0) :
                     std::nullopt);
        tail.reset();
    }
    const bool frozen = tail && phaseFreeze && now >= phaseFreeze;
    if (frozen) {
        // Freeze bases, drain old s1/s2 writes and then rank and retire.
        if (phaseCommit && now >= phaseCommit) {
            finishStudentPhase(tailWinners);
            firstTeacherDone = true;
            issueOffsets(*tail, globalRoute ? std::optional<uint8_t>(0) :
                        std::nullopt);
            updateFamilyIssueConfidence();
            tailWinners.clear();
            tail.reset();
            phaseCommit = 0;
        } else if (!writing && filterWrites.empty()) {
            phaseCommit = nextCycle();
        }
    } else if (!tail && !trainBuffer.empty() && now >= nextTrain) {
        if (writing) {
            stats.deliveryWriteStalls++;
        } else {
            auto &train = trainBuffer.front();
            commitTraining(*train.pfi, train.merged);
            trainBuffer.pop_front();
        }
    }

    // Enqueue uses start-of-cycle capacity. RR and Student advance
    // independently, with at least one edge between the two consumers.
    const bool release = rrDone && !frozen;
    if (rrDone < rrDelayQueue.size() &&
            rrDelayQueue[rrDone].readyTick <= now) {
        const auto &ready = rrDelayQueue[rrDone];
        const unsigned bank = rrIndex(ready.rrEntry.fullAddr) & 3;
        if (rrReadMask & (1U << bank)) {
            stats.deliveryRrRetries++;
        } else {
            insertIntoRR(ready.rrEntry);
            consumeHistory(ready);
            ++rrDone;
        }
    }
    if (release) {
        const Addr addr = rrDelayQueue.front().rrEntry.fullAddr;
        writeDelayedFixed(addr);
        if (globalVerify == Verification::FilterFromRR) {
            writeDelayedSource(addr);
        }
        --rrDone;
        rrDelayQueue.pop_front();
    }
    if (!trainBuffer.empty() || tail || rrDone) {
        scheduleDelivery(nextCycle());
    } else {
        if (!filterWrites.empty()) {
            scheduleDelivery(filterWrites.front().readyTick);
        }
        if (!rrDelayQueue.empty()) {
            scheduleDelivery(std::max(nextCycle(), rrDelayQueue.front().readyTick));
        }
    }
}

void
CompoundBOP::commitTraining(const PrefetchInfo &pfi, bool merged)
{
    const Addr addr = blockAddress(pfi.getAddr());
    // A demand merged into an outstanding prefetch approximates mergeA:
    // it trains like a hit, while its parent cache still records a miss.
    const bool miss = pfi.isCacheMiss() && !merged;
    if (delivery) {
        stats.deliveryCommits++;
        if (merged) {
            stats.deliveryMerges++;
        }
        if (!miss) {
            stats.deliveryHitCommits++;
        }
        DPRINTF(CompoundBOP, "D %#x %u %u %u %u\n", addr,
            miss, pfi.isPfFirstHit() || merged, rrDone, rrDelayQueue.size());
    }
    std::optional<uint8_t> source;
    if (globalRoute >= 3) {
        source = 0;
    } else if (globalRoute && pfi.hasPC()) {
        source = uint8_t((pfi.getPC() >> 1) ^ (pfi.getPC() >> 9));
    }
    enqueueRR(addr, source);
    if (poolVotes && miss) {
        const auto line = addr >> lBlkSize;
        if (const auto near = poolRegion.lookup(line)) {
            const int delta = compound_bop::tapDelta(line, near->line);
            poolDiscovery[0].observe(curCycle(), 32768 + delta, true, 32768);
        }
        if (poolHistory.size() == 16) {
            const int delta = compound_bop::tapDelta(line, poolHistory.front());
            poolDiscovery[1].observe(curCycle(), 32768 + delta, true, 32768);
        }
    }
    std::vector<int64_t> teacher_winners;
    const bool phase_end = runTeacherTests(addr, pfi, teacher_winners);
    const bool read_filter = globalVerify >= Verification::FilterNative ||
        globalResidualVote;
    const uint64_t hits = read_filter ? studentObserve(addr) : 0;
    if (globalRoute) {
        if (globalMajorityMin) {
            std::optional<uint8_t> tag;
            if (pfi.hasPC()) {
                tag = uint8_t((pfi.getPC() >> 1) ^ (pfi.getPC() >> 9));
            }
            majority.observe(tag);
        }
        if (globalVerify >= Verification::FilterNative &&
                globalVerify != Verification::FilterFromRR) {
            enqueueFilterTrial(addr);
        }
        bool covered = hits & primaryMask;
        if (covered && miss) {
            stats.globalPrimaryMissMatches++;
            // Reuse the discovery FIFO for one comparison per cycle.
            // A second marked miss in that cycle keeps the original mark.
            if (globalConfirmPrimary && curCycle() != lastPrimaryCheck) {
                lastPrimaryCheck = curCycle();
                stats.globalPrimaryChecks++;
                const auto primary = studentSelectedOffsets.front().offset;
                const uint16_t prior = (addr >> lBlkSize) - primary;
                covered = std::any_of(routeHistory.begin(), routeHistory.end(),
                    [prior](const auto &item) { return item.line == prior; });
                if (covered) {
                    stats.globalPrimaryConfirmed++;
                }
            }
        }
        if (globalVerify) {
            scoreGlobalTrial(addr >> lBlkSize, pfi,
                covered ? hits : hits & ~primaryMask, merged);
        }
        const bool feedback = globalFeedback && !miss &&
            (globalFeedback == 2 || pfi.getXsMetadata().prefetchSource ==
             PrefetchSourceType::HWP_BOP);
        if (feedback) {
            stats.deliveryHitVotes++;
        }
        observeRoute(addr >> lBlkSize, source,
            (miss || feedback) && !(globalResidualVote && covered));
    } else if (!discovery.empty()) {
        observeGlobal(addr >> lBlkSize, pfi.isCacheMiss());
    }
    if (!read_filter) {
        studentObserve(addr);
    }
    if (delivery && teacherOffsetIndex == 0) {
        tailWinners = std::move(teacher_winners);
        tail = std::move(trainBuffer.front().pfi);
        phaseFreeze = phase_end ? clockEdge(Cycles(3)) : 0;
        return;
    }
    if (phase_end) {
        finishStudentPhase(teacher_winners);
        firstTeacherDone = true;
    }

    issueOffsets(pfi, source);
    if (phase_end) {
        updateFamilyIssueConfidence();
    }
}

void
CompoundBOP::issueOffsets(const PrefetchInfo &pfi, std::optional<uint8_t> source)
{
    const Addr addr = blockAddress(pfi.getAddr());
    const bool student_issue =
        studentSelectedValid && studentSelectedEnable;
    std::vector<SelectedOffset> selected;
    if (student_issue) {
        selected = studentSelectedOffsets;
    } else if (teacherFallbackValid) {
        selected.push_back(
            {teacherFallbackOffset, offsetFamily(teacherFallbackOffset)});
    }

    const bool vbop_allowed = compound_bop::issueGateAllows(
        familyIssueConfidence[familyIndex(Family::VBOP)],
        issueConfidenceThreshold);
    const bool pbop_allowed = compound_bop::issueGateAllows(
        familyIssueConfidence[familyIndex(Family::PBOP)],
        issueConfidenceThreshold);
    for (const auto &candidate : selected) {
        const bool allowed = candidate.family == Family::VBOP ?
            vbop_allowed : pbop_allowed;
        if (!allowed) {
            if (candidate.family == Family::VBOP) {
                stats.vbopGateBlockedCount++;
            } else {
                stats.pbopGateBlockedCount++;
            }
        }
    }

    auto gated = compound_bop::applyFamilyGates(
        selected, vbop_allowed, pbop_allowed);
    if (selected.size() > 1 && !gated.empty() &&
            gated.front().offset != selected.front().offset) {
        stats.extraPromotedCount++;
    }
    if (!student_issue && !gated.empty()) {
        stats.teacherFallbackIssueCount++;
    }
    const bool early = globalEarly && !studentSelectedValid &&
        (!globalWaitTeacher || firstTeacherDone);
    const bool spare = !globalColdOnly && student_issue && !gated.empty();
    const bool fallback = globalFallback && studentSelectedValid &&
        !studentSelectedEnable;
    if (source && (spare || early || fallback)) {
        routeExtra(pfi, *source, gated);
    }
    trainingTags.insert(addr >> lBlkSize);
    choiceInterval.advance();
    assert(gated.size() <= 2 || (thirdEntries && gated.size() == 3 &&
        gated[1].global != gated[2].global));
    for (size_t rank = 0; rank < gated.size(); ++rank) {
        Family port = gated[rank].family;
        if (delivery && !poolVotes && rank == 1 && gated[rank].global) {
            const auto physical = compound_bop::globalPort(
                port, gated.front().family, borrowPort);
            assert(physical);
            port = *physical;
        }
        enqueueCandidate(pfi, gated[rank].offset,
            rank == 0 ? Role::Primary : Role::Extra, gated[rank].global,
            port, rank == 2);
    }
}

bool
CompoundBOP::hasPFRequestsInBuffer()
{
    return !primaryFifo.empty() || !extraFifo.empty() || !thirdFifo.empty() ||
        !trainBuffer.empty() || bool(tail);
}

bool
CompoundBOP::GetPFRequestsFromBuffer(
        std::vector<AddrPriority> &addresses)
{
    return drainRequests(addresses, false);
}

bool
CompoundBOP::drainRequests(
        std::vector<AddrPriority> &addresses, bool spare)
{
    const auto ready = [this](const auto &fifo) {
        return !fifo.empty() && (!delivery ||
            fifo.entries().front().enqueueTick < curTick());
    };
    const auto role = outputArbiter.choose(ready(primaryFifo), ready(extraFifo));
    using compound_bop::ThirdGrant;
    const auto grant = compound_bop::grantThird(
        ready(thirdFifo), role.has_value(), thirdParallel, spare);
    if (!role && grant == ThirdGrant::Idle) {
        return false;
    }
    forwardRequest(addresses, role);
    // The optional second output never advances the fixed arbiter.
    if (grant == ThirdGrant::Parallel) {
        forwardRequest(addresses, std::nullopt);
        stats.thirdParallel++;
    } else if (grant == ThirdGrant::Wait) {
        stats.thirdWait++;
    }
    return true;
}

void
CompoundBOP::forwardRequest(std::vector<AddrPriority> &addresses,
                            std::optional<Role> role)
{
    // A missing fixed-lane grant denotes the separate third FIFO. The
    // request still carries its logical role and its Global provenance.
    auto pending = !role ? thirdFifo.pop() :
        (*role == Role::Primary ? primaryFifo.pop() : extraFifo.pop());
    assert(pending);
    const uint64_t delay = static_cast<uint64_t>(
        ticksToCycles(curTick() - pending->enqueueTick));
    if (!role) {
        stats.thirdDequeued++;
        stats.thirdQueueDelayCycles += delay;
    }
    if (delivery) {
        recentFilterSet.erase(pending->key);
    }
    if (pending->role == Role::Primary) {
        stats.primaryDequeuedCount++;
        stats.primaryQueueDelayCycles += delay;
        stats.primaryQueueDelayMax = std::max<uint64_t>(
            stats.primaryQueueDelayMax.value(), delay);
    } else {
        stats.extraDequeuedCount++;
        stats.extraQueueDelayCycles += delay;
        stats.extraQueueDelayMax = std::max<uint64_t>(
            stats.extraQueueDelayMax.value(), delay);
    }

    if (pending->global) {
        stats.globalDequeued++;
    }
    const Addr addr = blockAddress(pending->request.addr);
    dequeuedRoleByAddress[addr] = pending->role;
    downstreamLateRecorded.erase(addr);
    addresses.push_back(std::move(pending->request));
}

CompoundBOP::CompoundBOPStats::CompoundBOPStats(
        statistics::Group *parent, unsigned round_max,
        unsigned student_slots, unsigned student_delay_entries)
    : statistics::Group(parent),
      ADD_STAT(deliveryMerges, statistics::units::Count::get(),
          "Committed demands merged with an outstanding prefetch"),
      ADD_STAT(deliveryHeld, statistics::units::Count::get(),
          "Strong winners retested ahead of a different nominee"),
      ADD_STAT(deliveryCommits, statistics::units::Count::get(),
          "Accepted Teacher and Student training events"),
      ADD_STAT(deliveryHitCommits, statistics::units::Count::get(),
          "Committed prefetch-hit training events"),
      ADD_STAT(deliverySkippedHits, statistics::units::Count::get(),
          "Repeated ever-prefetched hits excluded at training input"),
      ADD_STAT(deliveryTrainFull, statistics::units::Count::get(),
          "Training offers dropped at the four-entry input"),
      ADD_STAT(deliveryWriteStalls, statistics::units::Count::get(),
          "Cycles with a waiting demand blocked by a filter write"),
      ADD_STAT(deliveryRrConflicts, statistics::units::Count::get(),
          "Teacher second lanes deferred by a bank conflict"),
      ADD_STAT(deliveryRrRetries, statistics::units::Count::get(),
          "RR delayed writes blocked by a Teacher read"),
      ADD_STAT(deliveryFlips, statistics::units::Count::get(),
          "Second-chance VBOP promotions"),
      ADD_STAT(deliveryFull, statistics::units::Count::get(),
          "Candidates dropped on full domain queues"),
      ADD_STAT(deliveryBorrowed, statistics::units::Count::get(),
          "Global offers using the other physical port"),
      ADD_STAT(deliveryBlocked, statistics::units::Count::get(),
          "Global offers blocked on same-domain pairs"),
      ADD_STAT(deliveryHitVotes, statistics::units::Count::get(),
          "Prefetch hits enabled as global discovery targets"),
      ADD_STAT(deliveryFallback, statistics::units::Count::get(),
          "Verified Global offers during Teacher fallback"),
      ADD_STAT(thirdGenerated, statistics::units::Count::get(),
          "Third offers when a verified Global competes with a live Extra"),
      ADD_STAT(thirdEnqueued, statistics::units::Count::get(),
          "Accepted third candidates"),
      ADD_STAT(thirdFull, statistics::units::Count::get(),
          "Third candidates dropped at a full buffer"),
      ADD_STAT(thirdDequeued, statistics::units::Count::get(),
          "Third candidates forwarded to the shared L2 prefetcher"),
      ADD_STAT(thirdQueueDelayCycles, statistics::units::Cycle::get(),
          "Total local wait of forwarded third candidates in cycles"),
      ADD_STAT(thirdLocalLate, statistics::units::Count::get(),
          "Third requests reached by demand before leaving the FIFO"),
      ADD_STAT(thirdWait, statistics::units::Count::get(),
          "Output opportunities lost by the third FIFO to a fixed lane"),
      ADD_STAT(thirdParallel, statistics::units::Count::get(),
          "Third requests forwarded in parallel with a fixed lane"),
      ADD_STAT(thirdBypass, statistics::units::Count::get(),
          "Winning trials that suppressed the optional third offer"),
      ADD_STAT(thirdRescued, statistics::units::Count::get(),
          "Incumbent Extra offers placed third behind a winning Global"),
      ADD_STAT(teacherPhaseCount, statistics::units::Count::get(),
          "Number of shared Teacher phases"),
      ADD_STAT(teacherTestCount, statistics::units::Count::get(),
          "Number of Teacher offset tests"),
      ADD_STAT(teacherRoundCount, statistics::units::Count::get(),
          "Sum of completed Teacher rounds"),
      ADD_STAT(teacherVBOPBestScoreDist, statistics::units::Count::get(),
          "VBOP family best score at shared Teacher phase end"),
      ADD_STAT(teacherPBOPBestScoreDist, statistics::units::Count::get(),
          "PBOP family best score at shared Teacher phase end"),
      ADD_STAT(teacherVBOPWinnerOffsetDist, statistics::units::Count::get(),
          "Qualified VBOP Teacher winner offsets"),
      ADD_STAT(teacherPBOPWinnerOffsetDist, statistics::units::Count::get(),
          "Qualified PBOP Teacher winner offsets"),
      ADD_STAT(teacherVBOPQualifiedCount, statistics::units::Count::get(),
          "Shared Teacher phases with a qualified VBOP winner"),
      ADD_STAT(teacherVBOPRejectedCount, statistics::units::Count::get(),
          "Shared Teacher phases with a rejected VBOP winner"),
      ADD_STAT(teacherPBOPQualifiedCount, statistics::units::Count::get(),
          "Shared Teacher phases with a qualified PBOP winner"),
      ADD_STAT(teacherPBOPRejectedCount, statistics::units::Count::get(),
          "Shared Teacher phases with a rejected PBOP winner"),
      ADD_STAT(rrDelayQueueFullDropCount, statistics::units::Count::get(),
          "RR insertions dropped because the shared delay queue was full"),
      ADD_STAT(vbopIssueConfidenceDist, statistics::units::Count::get(),
          "VBOP family issue-confidence values after phase updates"),
      ADD_STAT(pbopIssueConfidenceDist, statistics::units::Count::get(),
          "PBOP family issue-confidence values after phase updates"),
      ADD_STAT(vbopGateBlockedCount, statistics::units::Count::get(),
          "VBOP candidates blocked by family issue confidence"),
      ADD_STAT(pbopGateBlockedCount, statistics::units::Count::get(),
          "PBOP candidates blocked by family issue confidence"),
      ADD_STAT(extraPromotedCount, statistics::units::Count::get(),
          "Extra candidates promoted after the original primary was gated"),
      ADD_STAT(studentPhaseCount, statistics::units::Count::get(),
          "Teacher-aligned Student phases"),
      ADD_STAT(studentPoolOccupancyDist, statistics::units::Count::get(),
          "Valid Student entries at phase end"),
      ADD_STAT(studentPrimaryOffsetDist, statistics::units::Count::get(),
          "Student-selected primary offsets"),
      ADD_STAT(studentExtraOffsetDist, statistics::units::Count::get(),
          "Student-selected extra offsets passing marginal threshold"),
      ADD_STAT(studentPrimaryCoveragePctDist, statistics::units::Ratio::get(),
          "Student primary coverage percentage"),
      ADD_STAT(studentExtraMarginalPctDist, statistics::units::Ratio::get(),
          "Student extra marginal coverage percentage"),
      ADD_STAT(studentCrossOverlapPctDist, statistics::units::Ratio::get(),
          "Selected cross-family pair overlap percentage"),
      ADD_STAT(studentVBOPInjectedCount, statistics::units::Count::get(),
          "Qualified Teacher winners inserted into the VBOP Student pool"),
      ADD_STAT(studentPBOPInjectedCount, statistics::units::Count::get(),
          "Qualified Teacher winners inserted into the PBOP Student pool"),
      ADD_STAT(studentVBOPEvictedCount, statistics::units::Count::get(),
          "VBOP Student entries replaced by VBOP Teacher winners"),
      ADD_STAT(studentPBOPEvictedCount, statistics::units::Count::get(),
          "PBOP Student entries replaced by PBOP Teacher winners"),
      ADD_STAT(studentDelayQueueInsertCount, statistics::units::Count::get(),
          "Delayed VBOP Student predictions enqueued"),
      ADD_STAT(studentDelayQueueDrainCount, statistics::units::Count::get(),
          "Delayed VBOP Student predictions made visible"),
      ADD_STAT(studentDelayQueueFullDropCount, statistics::units::Count::get(),
          "Delayed VBOP Student predictions dropped on a full queue"),
      ADD_STAT(studentTimedOverlapRemoved, statistics::units::Count::get(),
          "Selected PBOP/VBOP overlaps lacking a delayed PBOP mark"),
      ADD_STAT(studentTimedExtraAdmitted, statistics::units::Count::get(),
          "VBOP runner-ups admitted only by delayed PBOP overlap"),
      ADD_STAT(studentBroadcastWrites, statistics::units::Count::get(),
          "Fixed Student column writes from RR source broadcasts"),
      ADD_STAT(studentMarginalChanges, statistics::units::Count::get(),
          "Opposite-family runners-up changed before the marginal threshold"),
      ADD_STAT(studentDelayQueueOccupancyDist, statistics::units::Count::get(),
          "VBOP Student delay queue occupancy"),
      ADD_STAT(teacherFallbackIssueCount, statistics::units::Count::get(),
          "Accesses issuing the cold-start global Teacher fallback"),
      ADD_STAT(globalProposed, statistics::units::Count::get(),
          "Out-of-list candidates nominated for the next phase"),
      ADD_STAT(poolAdmitted, statistics::units::Count::get(),
          "Discovered deltas admitted to the fixed Student pool"),
      ADD_STAT(poolFixedEvictions, statistics::units::Count::get(),
          "Fixed members evicted by discovered deltas"),
      ADD_STAT(globalOpportunities, statistics::units::Count::get(),
          "Global pair wins or successful Extra verification windows"),
      ADD_STAT(globalTrainCount, statistics::units::Count::get(),
          "Training accesses with global discovery enabled"),
      ADD_STAT(globalCoverageGain, statistics::units::Count::get(),
          "Extra filter hits, residual hits, or net verification matches"),
      ADD_STAT(globalPrimary, statistics::units::Count::get(),
          "Global primary selections before family gates"),
      ADD_STAT(globalExtra, statistics::units::Count::get(),
          "Global extra selections before family gates"),
      ADD_STAT(globalGenerated, statistics::units::Count::get(),
          "Global predictions after gates, before page and recent filters"),
      ADD_STAT(globalCold, statistics::units::Count::get(),
          "Routed predictions before the first fixed Student selection"),
      ADD_STAT(globalReplaced, statistics::units::Count::get(),
          "Second-slot replacements, including already queued Extra targets"),
      ADD_STAT(globalDequeued, statistics::units::Count::get(),
          "Global requests leaving the local FIFOs"),
      ADD_STAT(globalDelayDrops, statistics::units::Count::get(),
          "Global filter writes dropped on a full scoring delay queue"),
      ADD_STAT(globalDelayInserts, statistics::units::Count::get(),
          "Delayed trial and mirrored Extra filter writes admitted"),
      ADD_STAT(globalPrimaryMissMatches, statistics::units::Count::get(),
          "Training misses marked by the fixed Primary in filter modes"),
      ADD_STAT(globalPrimaryChecks, statistics::units::Count::get(),
          "Primary miss marks checked against the delayed FIFO"),
      ADD_STAT(globalPrimaryConfirmed, statistics::units::Count::get(),
          "Primary miss marks confirmed by the delayed FIFO"),
      ADD_STAT(globalPrimaryTrialOverlap, statistics::units::Count::get(),
          "Verification samples matching both Primary and trial"),
      ADD_STAT(globalPrimaryExtraOverlap, statistics::units::Count::get(),
          "Verification samples matching both Primary and fixed Extra"),
      ADD_STAT(globalRetested, statistics::units::Count::get(),
          "Empty trial windows reused to verify the active winner"),
      ADD_STAT(globalRetestWins, statistics::units::Count::get(),
          "Successful rechecks in otherwise empty trial windows"),
      ADD_STAT(globalExtraProtected, statistics::units::Count::get(),
          "Non-duplicate fixed runners-up kept instead of eligible Global offsets"),
      ADD_STAT(issuedOffsetDist, statistics::units::Count::get(),
          "Generated Compound BOP offsets"),
      ADD_STAT(primaryGeneratedCount, statistics::units::Count::get(),
          "Generated Primary candidates"),
      ADD_STAT(extraGeneratedCount, statistics::units::Count::get(),
          "Generated Extra candidates"),
      ADD_STAT(primaryRecentFilteredCount, statistics::units::Count::get(),
          "Primary candidates removed by RF128"),
      ADD_STAT(extraRecentFilteredCount, statistics::units::Count::get(),
          "Extra candidates removed by RF128"),
      ADD_STAT(primaryEnqueuedCount, statistics::units::Count::get(),
          "Primary candidates enqueued"),
      ADD_STAT(extraEnqueuedCount, statistics::units::Count::get(),
          "Extra candidates enqueued"),
      ADD_STAT(primaryOverwrittenCount, statistics::units::Count::get(),
          "Primary FIFO oldest entries overwritten"),
      ADD_STAT(extraOverwrittenCount, statistics::units::Count::get(),
          "Extra FIFO oldest entries overwritten"),
      ADD_STAT(primaryDequeuedCount, statistics::units::Count::get(),
          "Primary candidates dequeued"),
      ADD_STAT(extraDequeuedCount, statistics::units::Count::get(),
          "Extra candidates dequeued"),
      ADD_STAT(primaryLocalLateCount, statistics::units::Count::get(),
          "Demand accesses catching Primary candidates in the local FIFO"),
      ADD_STAT(extraLocalLateCount, statistics::units::Count::get(),
          "Demand accesses catching Extra candidates in the local FIFO"),
      ADD_STAT(primaryDownstreamLateCount, statistics::units::Count::get(),
          "Late Primary candidates after local dequeue"),
      ADD_STAT(extraDownstreamLateCount, statistics::units::Count::get(),
          "Late Extra candidates after local dequeue"),
      ADD_STAT(primaryUsefulCount, statistics::units::Count::get(),
          "Useful Compound BOP blocks attributed to Primary"),
      ADD_STAT(extraUsefulCount, statistics::units::Count::get(),
          "Useful Compound BOP blocks attributed to Extra"),
      ADD_STAT(primaryUnusedCount, statistics::units::Count::get(),
          "Unused Compound BOP blocks attributed to Primary"),
      ADD_STAT(extraUnusedCount, statistics::units::Count::get(),
          "Unused Compound BOP blocks attributed to Extra"),
      ADD_STAT(primaryQueueDelayCycles, statistics::units::Cycle::get(),
          "Total Primary local FIFO delay"),
      ADD_STAT(extraQueueDelayCycles, statistics::units::Cycle::get(),
          "Total Extra local FIFO delay"),
      ADD_STAT(primaryQueueDelayMax, statistics::units::Cycle::get(),
          "Maximum Primary local FIFO delay"),
      ADD_STAT(extraQueueDelayMax, statistics::units::Cycle::get(),
          "Maximum Extra local FIFO delay")
{
    teacherVBOPBestScoreDist.init(0, round_max + 1, 1)
        .prereq(teacherVBOPBestScoreDist);
    teacherPBOPBestScoreDist.init(0, round_max + 1, 1)
        .prereq(teacherPBOPBestScoreDist);
    teacherVBOPWinnerOffsetDist.init(-512, 513, 1)
        .prereq(teacherVBOPWinnerOffsetDist);
    teacherPBOPWinnerOffsetDist.init(-512, 513, 1)
        .prereq(teacherPBOPWinnerOffsetDist);
    vbopIssueConfidenceDist.init(0, 16, 1)
        .prereq(vbopIssueConfidenceDist);
    pbopIssueConfidenceDist.init(0, 16, 1)
        .prereq(pbopIssueConfidenceDist);
    studentPoolOccupancyDist.init(0, student_slots + 1, 1)
        .prereq(studentPoolOccupancyDist);
    studentPrimaryOffsetDist.init(-512, 513, 1)
        .prereq(studentPrimaryOffsetDist);
    studentExtraOffsetDist.init(-512, 513, 1)
        .prereq(studentExtraOffsetDist);
    studentPrimaryCoveragePctDist.init(0, 101, 1)
        .prereq(studentPrimaryCoveragePctDist);
    studentExtraMarginalPctDist.init(0, 101, 1)
        .prereq(studentExtraMarginalPctDist);
    studentCrossOverlapPctDist.init(0, 101, 1)
        .prereq(studentCrossOverlapPctDist);
    studentDelayQueueOccupancyDist.init(
        0, student_delay_entries + 1, 1)
        .prereq(studentDelayQueueOccupancyDist);
    issuedOffsetDist.init(-512, 513, 1).prereq(issuedOffsetDist);
}

} // namespace prefetch
} // namespace gem5
