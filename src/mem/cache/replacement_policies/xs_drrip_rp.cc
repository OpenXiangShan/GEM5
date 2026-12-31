/**
 * Copyright (c) 2024 XiangShan
 * All rights reserved.
 *
 * Unified implementation of XiangShan RRIP replacement policy series
 */

#include "mem/cache/replacement_policies/xs_drrip_rp.hh"

#include <array>
#include <cassert>
#include <memory>

#include "base/logging.hh"
#include "params/XSDRRIPRP.hh"

namespace gem5
{

GEM5_DEPRECATED_NAMESPACE(ReplacementPolicy, replacement_policy);
namespace replacement_policy
{

XSDRRIP::XSDRRIP(const Params &p)
  : Base(p),
    mode(static_cast<Mode>(p.mode)),
    numSets(p.num_sets),
    numWays(p.num_ways),
    numSlices(p.num_slices),
    pselCounters(numSlices, SatCounter32(PSEL_WIDTH, PSEL_THRESHOLD)),
    entryCount(0),
    duelingStats(this)
{
    fatal_if(!isPowerOf2(numSlices) || numWays == 0,
             "XSDRRIP requires a power-of-two slice count and nonzero ways");
    // DRRIP mode requires Set Dueling parameters
    if (mode == DRRIP_MODE) {
        fatal_if(numSets < 4, "DRRIP mode requires at least 4 sets for proper set dueling");

        fatal_if(numSlices > 1 && numSets < 8,
                 "Sliced DRRIP requires at least 8 sets per slice");

        setBits = floorLog2(numSets);
        halfSetBits = setBits - setBits / 2 - 1;
        setMask = (1 << (setBits - setBits / 2)) - 1;
    }
}

bool
XSDRRIP::useBRRIP(const std::shared_ptr<ReplacementData>& replacement_data) const
{
    std::shared_ptr<XSDRRIPReplData> casted_data =
        std::static_pointer_cast<XSDRRIPReplData>(replacement_data);

    // SRRIP mode or SRRIP dedicated set → use SRRIP logic
    if (mode == SRRIP_MODE || casted_data->setType == 0) {
        return false;
    }

    // BRRIP mode or BRRIP dedicated set → use BRRIP logic
    if (mode == BRRIP_MODE || casted_data->setType == 1) {
        return true;
    }

    // Follower set in DRRIP mode → decide based on PSEL counter value
    // When PSEL >= threshold, BRRIP performs better; otherwise SRRIP performs better
    bool use_brrip = (pselCounters[casted_data->slice] >= PSEL_THRESHOLD);
    if (use_brrip) {
        duelingStats.followerUseBrrip++;
    } else {
        duelingStats.followerUseSrrip++;
    }
    return use_brrip;
}

XSDRRIP::Access
XSDRRIP::classify(bool release, bool prefetch, bool inst_get)
{
    if (release)
        return prefetch ? Access::PrefetchRelease : Access::Release;
    if (inst_get)
        return Access::InstGet;
    return prefetch ? Access::Prefetch : Access::Demand;
}

static XSDRRIP::Access
packetAccess(PacketPtr pkt)
{
    if (!pkt)
        return XSDRRIP::Access::Unknown;

    // XiangShan L1I sends demand and FDIP misses to CoupledL2 as TileLink
    // Get (ICacheMshr.scala), which Directory.scala excludes from updateHit
    // and refills with refill_prefetch=false.
    const bool release = pkt->isWrite() || pkt->isEviction();
    const bool prefetch = pkt->req && pkt->req->isPrefetch();
    const bool inst_get = pkt->req && pkt->req->isInstFetch();
    return XSDRRIP::classify(release, prefetch, inst_get);
}

uint8_t
XSDRRIP::getHitRRPV(Access access, bool reuse, bool use_brrip) const
{
    // Mirrors CoupledL2 Replacer.scala get_next_state on hit (refill=0):
    // - Acquire hit (req_type[2:0]==0) or Release reuse (req_type==12) -> 0
    // - Release first-use (req_type==4) or PrefetchRelease
    //   (req_type[2:0]==6) -> SRRIP: 2, BRRIP: 3
    // Access::InstGet and Access::Prefetch are handled early in touch().
    switch (access) {
      case Access::Demand:
        return 0;
      case Access::Release:
        return reuse ? 0 : (use_brrip ? 3 : 2);
      case Access::PrefetchRelease:
      case Access::Unknown:
      default:
        assert(access != Access::InstGet && access != Access::Prefetch);
        return use_brrip ? 3 : 2;
    }
}

uint8_t
XSDRRIP::getFillRRPV(Access access, bool use_brrip) const
{
    // Mirrors CoupledL2 Replacer.scala get_next_state on refill (refill=1):
    // - Non-prefetch refill (req_type[2:0]==1, incl. InstGet) -> 0
    // - Prefetch refill (req_type[2:0]==3, HintAck && dsWen) -> 1
    // - Release first-use (req_type==4) or PrefetchRelease
    //   (req_type[2:0]==6) -> SRRIP: 2, BRRIP: 3
    switch (access) {
      case Access::Demand:
      case Access::InstGet:
        return 0;
      case Access::Prefetch:
        return 1;
      case Access::Release:
      case Access::PrefetchRelease:
      case Access::Unknown:
        return use_brrip ? 3 : 2;
    }
    return use_brrip ? 3 : 2;
}

void
XSDRRIP::invalidate(const std::shared_ptr<ReplacementData>& replacement_data)
{
    std::shared_ptr<XSDRRIPReplData> casted_replacement_data =
        std::static_pointer_cast<XSDRRIPReplData>(replacement_data);

    casted_replacement_data->valid = false;
    casted_replacement_data->originBit = false;
    casted_replacement_data->rrpv.saturate();
}

void
XSDRRIP::touch(const std::shared_ptr<ReplacementData>& replacement_data,
               const PacketPtr pkt)
{
    // XiangShan ICache uses TileLink-UL (ICache.scala:38-42) and never sends
    // Channel C Releases. Ignore classic read-only L1I clean evictions
    // (including stale FDIP discard evicts) without updating RRPV, originBit,
    // or hitsByAccess.
    if (pkt && pkt->isCleanEviction() &&
        ((pkt->req && pkt->req->isInstFetch()) ||
         pkt->isPrefetchDiscardEvict())) {
        return;
    }
    touch(replacement_data, packetAccess(pkt));
}

void
XSDRRIP::touch(const std::shared_ptr<ReplacementData>& replacement_data,
               Access access)
{
    ++duelingStats.hitsByAccess[static_cast<unsigned>(access)];
    // CoupledL2 Directory.scala excludes Get from updateHit: neither RRPV
    // nor originBit changes on an instruction Get hit.
    if (access == Access::InstGet) {
        return;
    }

    std::shared_ptr<XSDRRIPReplData> casted_replacement_data =
        std::static_pointer_cast<XSDRRIPReplData>(replacement_data);

    // CoupledL2 Replacer.scala keeps RRPV unchanged on Hint hit while
    // Directory.scala still updates originBit = hit_s3 (true).
    if (access != Access::Prefetch) {
        bool use_brrip = useBRRIP(replacement_data);
        casted_replacement_data->rrpv = SatCounter8(
            2, getHitRRPV(access, casted_replacement_data->originBit,
                          use_brrip));
    }

    // Update originBit: mark this block as accessed
    casted_replacement_data->originBit = true;
}

void
XSDRRIP::touch(const std::shared_ptr<ReplacementData>& replacement_data) const
{
    std::shared_ptr<XSDRRIPReplData> casted_replacement_data =
        std::static_pointer_cast<XSDRRIPReplData>(replacement_data);

    // No packet info, set RRPV=0
    casted_replacement_data->rrpv.reset();
}

void
XSDRRIP::reset(const std::shared_ptr<ReplacementData>& replacement_data,
               const PacketPtr pkt)
{
    reset(replacement_data, packetAccess(pkt));
}

void
XSDRRIP::reset(const std::shared_ptr<ReplacementData>& replacement_data,
              Access access)
{
    ++duelingStats.fillsByAccess[static_cast<unsigned>(access)];
    std::shared_ptr<XSDRRIPReplData> casted_replacement_data =
        std::static_pointer_cast<XSDRRIPReplData>(replacement_data);

    // DRRIP mode: update PSEL counter (only in leader sets)
    if (mode == DRRIP_MODE) {
        auto &pselCounter = pselCounters[casted_replacement_data->slice];
        unsigned set_type = casted_replacement_data->setType;

        if (set_type == 0) {
            // SRRIP region miss → PSEL++ (favor BRRIP)
            pselCounter++;
            duelingStats.srripMisses++;
        } else if (set_type == 1) {
            // BRRIP region miss → PSEL-- (favor SRRIP)
            pselCounter--;
            duelingStats.brripMisses++;
        }

        // Update PSEL statistics value
        duelingStats.pselValue = pselCounter;
    }

    // Initialize originBit=0 (indicates newly inserted block, first-use)
    casted_replacement_data->originBit = false;

    // Decide which logic to use based on mode and pre-computed set type
    bool use_brrip = useBRRIP(replacement_data);

    // Determine RRPV based on refill access type and mode
    casted_replacement_data->rrpv =
        SatCounter8(2, getFillRRPV(access, use_brrip));

    casted_replacement_data->valid = true;
}

void
XSDRRIP::reset(const std::shared_ptr<ReplacementData>& replacement_data) const
{
    std::shared_ptr<XSDRRIPReplData> casted_replacement_data =
        std::static_pointer_cast<XSDRRIPReplData>(replacement_data);

    // No packet info, use default RRPV
    // Depends on mode: SRRIP=2, BRRIP=3
    bool use_brrip = useBRRIP(replacement_data);

    casted_replacement_data->rrpv = SatCounter8(2, use_brrip ? 3 : 2);
    casted_replacement_data->valid = true;
}

ReplaceableEntry*
XSDRRIP::getVictim(const ReplacementCandidates& candidates) const
{
    assert(candidates.size() > 0);

    // Find entry with maximum RRPV
    ReplaceableEntry* victim = candidates[0];
    std::shared_ptr<XSDRRIPReplData> victim_repl_data =
        std::static_pointer_cast<XSDRRIPReplData>(
            victim->replacementData);

    for (const auto& candidate : candidates) {
        std::shared_ptr<XSDRRIPReplData> candidate_repl_data =
            std::static_pointer_cast<XSDRRIPReplData>(
                candidate->replacementData);

        // Prioritize selecting invalid entry
        if (!candidate_repl_data->valid) {
            return candidate;
        }

        // Update victim to entry with larger RRPV
        if (candidate_repl_data->rrpv > victim_repl_data->rrpv) {
            victim = candidate;
            victim_repl_data = candidate_repl_data;
        }
    }

    // Calculate aging increment
    int victim_rrpv = victim_repl_data->rrpv;
    int increcement = MAX_RRPV - victim_rrpv;

    // Perform aging
    if (increcement > 0) {
        for (const auto& candidate : candidates) {
            std::shared_ptr<XSDRRIPReplData> candidate_repl_data =
                std::static_pointer_cast<XSDRRIPReplData>(
                    candidate->replacementData);

            if (candidate_repl_data->valid) {
                candidate_repl_data->rrpv += increcement;
            }
        }
    }

    return victim;
}

std::shared_ptr<ReplacementData>
XSDRRIP::instantiateEntry()
{
    auto repl_data = std::make_shared<XSDRRIPReplData>();

    // Allocate set ID
    // entryCount / numWays = set index
    const unsigned physicalSet = entryCount / numWays;
    repl_data->slice = physicalSet % numSlices;
    entryCount++;

    // Pre-compute set type for DRRIP mode (optimization: compute once, use many times)
    // This avoids repeated bit-pattern matching in the hot path (touch/reset)
    if (mode == DRRIP_MODE) {
        unsigned set_id = physicalSet / numSlices;

        bool match_srrip = (set_id >> halfSetBits) == (set_id & setMask);
        bool match_brrip = (set_id >> halfSetBits) == ((~set_id) & setMask);

        // Determine set type using bit-pattern matching
        if (match_srrip) {
            repl_data->setType = 0;  // SRRIP dedicated
        } else if (match_brrip) {
            repl_data->setType = 1;  // BRRIP dedicated
        } else {
            repl_data->setType = 2;  // Follower
        }
    }

    return repl_data;
}

XSDRRIP::XSDRRIPStats::XSDRRIPStats(statistics::Group* parent)
  : statistics::Group(parent),
    ADD_STAT(srripMisses, "Number of misses in SRRIP leader sets"),
    ADD_STAT(brripMisses, "Number of misses in BRRIP leader sets"),
    ADD_STAT(followerUseSrrip, "Number of times follower sets used SRRIP"),
    ADD_STAT(followerUseBrrip, "Number of times follower sets used BRRIP"),
    ADD_STAT(pselValue, "PSEL value of the last slice trained or consulted on fill"),
    ADD_STAT(hitsByAccess, "Replacement touches by transaction type"),
    ADD_STAT(fillsByAccess, "Replacement insertions by transaction type")
{
    static constexpr std::array<const char *, 6> labels = {
        "demand", "release", "prefetch", "prefetchRelease",
        "instGet", "unknown"
    };
    static_assert(labels.size() ==
                  static_cast<unsigned>(Access::Unknown) + 1);
    for (auto *stat : {&hitsByAccess, &fillsByAccess}) {
        stat->init(labels.size());
        unsigned i = 0;
        for (const char *label : labels)
            stat->subname(i++, label);
    }
}

} // namespace replacement_policy
} // namespace gem5
