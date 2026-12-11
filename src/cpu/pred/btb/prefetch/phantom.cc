/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "cpu/pred/btb/prefetch/phantom.hh"

#include <atomic>
#include <cstring>
#include <memory>

#include "base/logging.hh"

#ifndef UNIT_TEST
#include "mem/packet.hh"
#include "sim/system.hh"

#endif

namespace gem5::branch_prediction::btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

namespace
{

constexpr unsigned GROUP_BRANCHES = 6;
// 80 bits: 6-bit mask, 13-bit region, 16-bit ASID and three segments.
constexpr unsigned HEADER_BYTES = 10;
constexpr unsigned RECORD_BYTES = 9; // 32-bit PC and target, 8-bit metadata.
constexpr unsigned MASK_BITS = 6;
constexpr unsigned REGION_BITS = 13;
constexpr unsigned REGION_TAG_BITS = REGION_BITS;
constexpr unsigned ASID_TAG_BITS = 16;
constexpr unsigned SEG_BITS = 15; // Address bits [47:33].
constexpr unsigned LOW_BITS = 32;     // addr[32:1]
static_assert(HEADER_BYTES + GROUP_BRANCHES * RECORD_BYTES == 64);

uint64_t
readLE(const uint8_t *bytes, unsigned size)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i) {
        value |= uint64_t(bytes[i]) << (8 * i);
    }
    return value;
}

void
writeLE(uint8_t *bytes, unsigned size, uint64_t value)
{
    for (unsigned i = 0; i < size; ++i) {
        bytes[i] = value >> (8 * i);
    }
}

bool
isCanonicalSv48Even(Addr addr)
{
    return ((addr & 1ULL) == 0ULL) &&
           (static_cast<Addr>(sext<48>(addr & mask(48))) == addr);
}

uint16_t
extractSeg15(Addr addr)
{
    return static_cast<uint16_t>((addr >> 33) & mask(SEG_BITS));
}

uint32_t
extractLow32(Addr addr)
{
    return static_cast<uint32_t>((addr >> 1) & mask(LOW_BITS));
}

Addr
reconstructSv48Addr(uint16_t seg15, uint32_t low32)
{
    return (static_cast<Addr>(sext<SEG_BITS>(seg15 & mask(SEG_BITS))) << 33) |
           (static_cast<Addr>(low32) << 1);
}

enum PackedBranchType : uint8_t
{
    Cond, DirectJump, DirectCall, IndirectJump, IndirectCall, Return,
    CallReturn
};

PackedBranchType
packBranchType(const BTBEntry &entry)
{
    if (entry.branch.isCond) {
        return Cond;
    }
    if (entry.branch.isReturn) {
        return entry.branch.isCall ? CallReturn : Return;
    }
    if (entry.branch.isIndirect) {
        return entry.branch.isCall ? IndirectCall : IndirectJump;
    }
    return entry.branch.isCall ? DirectCall : DirectJump;
}

// Count, region, full ASID, thread, code epoch and shared-segment flag.
constexpr unsigned L2CountBits = 3;
constexpr unsigned L2RegionOffset = L2CountBits;
constexpr unsigned L2AsidOffset = L2RegionOffset + REGION_TAG_BITS;
constexpr unsigned L2ThreadOffset = L2AsidOffset + ASID_TAG_BITS;
constexpr unsigned L2ThreadBits = 4;
constexpr unsigned L2EpochOffset = L2ThreadOffset + L2ThreadBits;
constexpr unsigned L2SharedSegmentOffset = L2EpochOffset + 32;
constexpr unsigned L2IdentityBits = L2SharedSegmentOffset + 1;
constexpr unsigned L2PayloadBits = 64 * 8;
constexpr unsigned L2SharedRecordBits = 4 + 2 * LOW_BITS;
static_assert(L2IdentityBits + SEG_BITS +
              GROUP_BRANCHES * L2SharedRecordBits <= L2PayloadBits);

uint32_t
allocatePhantomCodeEpoch()
{
    static std::atomic<uint64_t> nextEpoch{1};
    const auto epoch = nextEpoch.fetch_add(1, std::memory_order_relaxed);
    panic_if(epoch > UINT32_MAX, "Phantom L2 code epochs exhausted");
    return epoch;
}

void
putBits(uint8_t *bytes, unsigned offset, unsigned width, uint64_t value)
{
    for (unsigned i = 0; i < width; ++i) {
        bytes[(offset + i) / 8] |=
            ((value >> i) & 1) << ((offset + i) % 8);
    }
}

uint64_t
getBits(const uint8_t *bytes, unsigned offset, unsigned width)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i) {
        value |= uint64_t((bytes[(offset + i) / 8] >>
                          ((offset + i) % 8)) & 1) << i;
    }
    return value;
}

} // anonymous namespace

void
PhantomBtbPrefetcher::packVirtualGroup(
    uint8_t (&out)[64], const GroupKey &key,
    const std::vector<BTBEntry> &entries)
{
    std::fill(std::begin(out), std::end(out), 0);
    uint16_t seg_dict[3]{};
    unsigned seg_count = 0;
    auto allocSeg = [&](uint16_t seg) -> int {
        for (unsigned s = 0; s < seg_count; ++s) {
            if (seg_dict[s] == seg) {
                return static_cast<int>(s);
            }
        }
        if (seg_count >= 3) {
            return -1;
        }
        seg_dict[seg_count] = seg;
        return static_cast<int>(seg_count++);
    };

    uint32_t valid_mask = 0;
    for (unsigned i = 0; i < entries.size() && i < GROUP_BRANCHES; ++i) {
        const auto &entry = entries[i];
        if (!isCanonicalSv48Even(entry.branch.pc) ||
            !isCanonicalSv48Even(entry.branch.target) ||
            (entry.branch.size != 2 && entry.branch.size != 4)) {
            continue;
        }
        const unsigned saved_count = seg_count;
        const int pc_seg = allocSeg(extractSeg15(entry.branch.pc));
        if (pc_seg < 0) {
            seg_count = saved_count;
            continue;
        }
        int tgt_seg = 3; // 3 = zero target
        uint32_t tgt_low = 0;
        if (entry.branch.target != 0) {
            tgt_seg = allocSeg(extractSeg15(entry.branch.target));
            if (tgt_seg < 0) {
                seg_count = saved_count;
                continue;
            }
            tgt_low = extractLow32(entry.branch.target);
        }

        const uint32_t pc_low = extractLow32(entry.branch.pc);
        const uint8_t meta =
            static_cast<uint8_t>(pc_seg & 0x3) |
            static_cast<uint8_t>((tgt_seg & 0x3) << 2) |
            static_cast<uint8_t>((packBranchType(entry) & 0x7) << 4) |
            static_cast<uint8_t>(unsigned(entry.branch.size == 2) << 7);

        auto *rec = out + HEADER_BYTES + i * RECORD_BYTES;
        writeLE(rec, 4, pc_low);
        writeLE(rec + 4, 4, tgt_low);
        rec[8] = meta;
        valid_mask |= 1u << i;
    }

    const uint64_t hdr_lo =
        uint64_t(valid_mask & mask(MASK_BITS)) |
        (uint64_t(key.regionTag & mask(REGION_TAG_BITS)) << MASK_BITS) |
        (uint64_t(key.asidTag & mask(ASID_TAG_BITS)) <<
            (MASK_BITS + REGION_TAG_BITS)) |
        (uint64_t(seg_dict[0] & mask(SEG_BITS)) << 35) |
        ((uint64_t(seg_dict[1] & mask(14))) << 50);
    const uint16_t hdr_hi =
        uint16_t((seg_dict[1] >> 14) & 0x1) |
        uint16_t((seg_dict[2] & mask(SEG_BITS)) << 1);
    writeLE(out, 8, hdr_lo);
    writeLE(out + 8, 2, hdr_hi);
}

std::vector<BTBEntry>
PhantomBtbPrefetcher::unpackVirtualGroup(
    const uint8_t (&in)[64], const GroupKey &expected)
{
    const uint64_t hdr_lo = readLE(in, 8);
    const uint16_t hdr_hi = static_cast<uint16_t>(readLE(in + 8, 2));
    const auto valid_mask = hdr_lo & mask(MASK_BITS);
    const auto region_tag = (hdr_lo >> MASK_BITS) & mask(REGION_TAG_BITS);
    const auto asid_tag =
        (hdr_lo >> (MASK_BITS + REGION_TAG_BITS)) & mask(ASID_TAG_BITS);
    if (!valid_mask ||
        region_tag != (expected.regionTag & mask(REGION_TAG_BITS)) ||
        asid_tag != (expected.asidTag & mask(ASID_TAG_BITS))) {
        return {};
    }

    const uint16_t seg_dict[3] = {
        static_cast<uint16_t>((hdr_lo >> 35) & mask(SEG_BITS)),
        static_cast<uint16_t>(((hdr_lo >> 50) & mask(14)) |
                              (uint16_t(hdr_hi & 0x1) << 14)),
        static_cast<uint16_t>((hdr_hi >> 1) & mask(SEG_BITS)),
    };

    std::vector<BTBEntry> entries;
    for (unsigned i = 0; i < GROUP_BRANCHES; ++i) {
        if (!(valid_mask & (1u << i))) {
            continue;
        }

        const auto *rec = in + HEADER_BYTES + i * RECORD_BYTES;
        const uint32_t pc_low = static_cast<uint32_t>(readLE(rec, 4));
        const uint32_t tgt_low = static_cast<uint32_t>(readLE(rec + 4, 4));
        const uint8_t meta = rec[8];
        const unsigned pc_seg = meta & 0x3;
        const unsigned tgt_seg = (meta >> 2) & 0x3;
        const unsigned type = (meta >> 4) & 0x7;
        const bool is_2b = (meta >> 7) & 0x1;
        if (pc_seg >= 3 || type > CallReturn) {
            return {};
        }

        BranchInfo branch;
        branch.pc = reconstructSv48Addr(seg_dict[pc_seg], pc_low);
        branch.target = (tgt_seg == 3)
            ? 0ULL
            : reconstructSv48Addr(seg_dict[tgt_seg], tgt_low);
        branch.isCond = type == Cond;
        branch.isIndirect = type >= IndirectJump;
        branch.isDirect = !branch.isIndirect;
        branch.isCall = type == DirectCall || type == IndirectCall ||
                        type == CallReturn;
        branch.isReturn = type == Return || type == CallReturn;
        branch.size = is_2b ? 2 : 4;
        entries.emplace_back(branch);
        entries.back().ctr = branch.isCond ? -1 : 0;
    }
    return entries;
}

PhantomBtbPrefetcher::L2EncodeResult
PhantomBtbPrefetcher::packL2Group(
    uint8_t (&out)[64], const GroupKey &key, ThreadID tid, uint32_t codeEpoch,
    const std::vector<BTBEntry> &entries)
{
    std::fill(std::begin(out), std::end(out), 0);
    if (static_cast<unsigned>(tid) > mask(L2ThreadBits) || entries.empty()) {
        return {0, !entries.empty()};
    }
    putBits(out, L2RegionOffset, REGION_TAG_BITS, key.regionTag);
    putBits(out, L2AsidOffset, ASID_TAG_BITS, key.asidTag);
    putBits(out, L2ThreadOffset, L2ThreadBits, tid);
    putBits(out, L2EpochOffset, 32, codeEpoch);

    const auto encodable = [](const BranchInfo &br) {
        return isCanonicalSv48Even(br.pc) && isCanonicalSv48Even(br.target)
            && (br.size == 2 || br.size == 4);
    };
    const auto shared = extractSeg15(entries.front().branch.pc);
    const bool sharedSegment = std::all_of(
        entries.begin(), entries.end(), [&](const BTBEntry &entry) {
            const auto &br = entry.branch;
            return encodable(br) && extractSeg15(br.pc) == shared &&
                extractSeg15(br.target) == shared;
        });
    unsigned encodedCount = 0;
    if (sharedSegment) {
        putBits(out, L2SharedSegmentOffset, 1, 1);
        putBits(out, L2IdentityBits, SEG_BITS, shared);
        unsigned pos = L2IdentityBits + SEG_BITS;
        // Full halfword addresses fit without per-address segment or width.
        for (const auto &entry : entries) {
            if (encodedCount == GROUP_BRANCHES)
                break;
            const auto &br = entry.branch;
            const unsigned meta =
                packBranchType(entry) | (unsigned(br.size == 2) << 3);
            putBits(out, pos, 4, meta);
            putBits(out, pos + 4, LOW_BITS, extractLow32(br.pc));
            putBits(out, pos + 4 + LOW_BITS, LOW_BITS,
                    extractLow32(br.target));
            pos += L2SharedRecordBits;
            ++encodedCount;
        }
        putBits(out, 0, L2CountBits, encodedCount);
        return {encodedCount, encodedCount != entries.size()};
    }

    std::array<uint16_t, 3> segments{};
    std::array<uint32_t, 3> previous{};
    unsigned segmentCount = 0;
    unsigned pos = L2IdentityBits + 3 * SEG_BITS;
    // Encode each halfword address relative to the last address in its
    // Sv48 segment. The length selector fits short deltas in one byte.
    const auto segmentFor = [&](Addr addr, unsigned &count, auto &dict) {
        const auto segment = extractSeg15(addr);
        const auto end = dict.begin() + count;
        const auto it = std::find(dict.begin(), end, segment);
        if (it != end || count == dict.size()) {
            return unsigned(it - dict.begin());
        }
        dict[count] = segment;
        return count++;
    };
    const auto widthFor = [](uint32_t delta) {
        const auto value = static_cast<int64_t>(sext<32>(delta));
        for (const unsigned width : {8, 16, 24}) {
            const int64_t limit = int64_t{1} << (width - 1);
            if (value >= -limit && value < limit) {
                return width;
            }
        }
        return 32u;
    };
    const auto writeDelta = [&](uint32_t delta, unsigned width) {
        putBits(out, pos, 2, width / 8 - 1);
        pos += 2;
        putBits(out, pos, width, delta);
        pos += width;
    };

    for (unsigned i = 0; i < entries.size() && i < GROUP_BRANCHES; ++i) {
        const auto &entry = entries[i];
        const auto &br = entry.branch;
        if (!encodable(br)) {
            continue;
        }

        auto dict = segments;
        auto count = segmentCount;
        const unsigned pcSeg = segmentFor(br.pc, count, dict);
        const unsigned tgtSeg = br.target ?
            segmentFor(br.target, count, dict) : 3;
        if (pcSeg == 3 || (br.target && tgtSeg == 3)) {
            continue;
        }

        const auto pcLow = extractLow32(br.pc);
        const uint32_t pcDelta = pcLow - previous[pcSeg];
        const unsigned pcWidth = widthFor(pcDelta);
        const auto tgtLow = extractLow32(br.target);
        const uint32_t tgtDelta = tgtSeg == 3 ? 0 :
            tgtLow - (tgtSeg == pcSeg ? pcLow : previous[tgtSeg]);
        const unsigned tgtWidth = tgtSeg == 3 ? 0 : widthFor(tgtDelta);
        const unsigned extra = tgtWidth ? 2 + tgtWidth : 0;
        if (pos + 8 + 2 + pcWidth + extra > L2PayloadBits) {
            continue;
        }

        ++encodedCount;
        const unsigned meta = pcSeg | (tgtSeg << 2) |
            (packBranchType(entry) << 4) | (unsigned(br.size == 2) << 7);
        putBits(out, pos, 8, meta);
        pos += 8;
        writeDelta(pcDelta, pcWidth);
        previous[pcSeg] = pcLow;
        if (tgtWidth) {
            writeDelta(tgtDelta, tgtWidth);
            previous[tgtSeg] = tgtLow;
        }
        segments = dict;
        segmentCount = count;
    }
    for (unsigned i = 0; i < segmentCount; ++i) {
        putBits(out, L2IdentityBits + i * SEG_BITS, SEG_BITS, segments[i]);
    }
    putBits(out, 0, L2CountBits, encodedCount);
    return {encodedCount, encodedCount != entries.size()};
}

std::vector<BTBEntry>
PhantomBtbPrefetcher::unpackL2Group(
    const uint8_t (&in)[64], const GroupKey &key, ThreadID tid,
    uint32_t codeEpoch)
{
    const auto count = getBits(in, 0, L2CountBits);
    if (!count || count > GROUP_BRANCHES ||
        getBits(in, L2RegionOffset, REGION_TAG_BITS) != key.regionTag ||
        getBits(in, L2AsidOffset, ASID_TAG_BITS) != key.asidTag ||
        getBits(in, L2ThreadOffset, L2ThreadBits) != static_cast<unsigned>(tid)
        || getBits(in, L2EpochOffset, 32) != codeEpoch) {
        return {};
    }

    const bool sharedSegment = getBits(in, L2SharedSegmentOffset, 1);
    const auto shared = getBits(in, L2IdentityBits, SEG_BITS);
    std::array<uint32_t, 3> previous{};
    unsigned pos = L2IdentityBits + (sharedSegment ? 1 : 3) * SEG_BITS;
    const auto readAddress = [&](unsigned segment, Addr &addr) {
        if (pos + 2 > L2PayloadBits) {
            return false;
        }
        const unsigned width = (getBits(in, pos, 2) + 1) * 8;
        pos += 2;
        if (pos + width > L2PayloadBits) {
            return false;
        }
        const uint32_t delta = getBits(in, pos, width);
        pos += width;
        const uint32_t sign = uint32_t{1} << (width - 1);
        previous[segment] += (delta ^ sign) - sign;
        const auto high =
            getBits(in, L2IdentityBits + segment * SEG_BITS, SEG_BITS);
        addr = reconstructSv48Addr(high, previous[segment]);
        return true;
    };

    std::vector<BTBEntry> entries;
    for (unsigned i = 0; i < count; ++i) {
        BranchInfo br;
        unsigned type;
        if (sharedSegment) {
            const unsigned meta = getBits(in, pos, 4);
            type = meta & 7;
            br.size = (meta & 8) ? 2 : 4;
            br.pc = reconstructSv48Addr(
                shared, getBits(in, pos + 4, LOW_BITS));
            br.target = reconstructSv48Addr(
                shared, getBits(in, pos + 4 + LOW_BITS, LOW_BITS));
            pos += L2SharedRecordBits;
        } else {
            if (pos + 8 > L2PayloadBits) {
                return {};
            }
            const unsigned meta = getBits(in, pos, 8);
            pos += 8;
            const unsigned pcSeg = meta & 3;
            const unsigned tgtSeg = (meta >> 2) & 3;
            type = (meta >> 4) & 7;
            br.size = (meta & 0x80) ? 2 : 4;
            if (pcSeg == 3 || !readAddress(pcSeg, br.pc) ||
                (tgtSeg != 3 && !readAddress(tgtSeg, br.target))) {
                return {};
            }
        }
        if (type > CallReturn) {
            return {};
        }
        br.isCond = type == Cond;
        br.isIndirect = type >= IndirectJump;
        br.isDirect = !br.isIndirect;
        br.isCall = type == DirectCall || type == IndirectCall ||
                    type == CallReturn;
        br.isReturn = type == Return || type == CallReturn;
        entries.emplace_back(br);
        entries.back().ctr = br.isCond ? -1 : 0;
    }
    return entries;
}

#ifdef UNIT_TEST
PhantomBtbPrefetcher::PhantomBtbPrefetcher(
    const Config &config, unsigned width)
    : PhantomBtbPrefetcher({width}, config)
{}
#else
PhantomBtbPrefetcher::PhantomBtbPrefetcher(const PhantomBtbPrefetcherParams &p)
    : PhantomBtbPrefetcher(p, Config{
          p.group_size, p.virtual_groups, p.region_shift, p.pb_entries,
          p.mshr_entries, p.l2_latency_cycles, p.use_real_l2
      })
{}
#endif

PhantomBtbPrefetcher::PhantomBtbPrefetcher(
    const ConstructionParams &p, const Config &config)
    : BaseBtbPrefetcher(p), cfg(config),
      initialCodeEpoch(allocatePhantomCodeEpoch()),
      groupSize(std::clamp(cfg.groupSize, 1u, GROUP_BRANCHES)),
      numVirtualGroups(std::max(1u, cfg.virtualGroups)),
      mshrs(cfg.mshrEntries)
#ifndef UNIT_TEST
    , system(p.system),
      l2RequestorId(system->getRequestorId(this)),
      l2Port(*this),
      fallbackEvent([this] { processFallback(); }, name() + ".fallback")
#endif
{
#ifndef UNIT_TEST
    fatal_if(p.use_real_l2 && system->cacheLineSize() != 64,
             "%s: use_real_l2 requires 64-byte cache lines", name());
    fatal_if(p.port_l2_port_connection_count !=
             static_cast<unsigned>(p.use_real_l2),
             "%s: use_real_l2 requires exactly one l2_port connection",
             name());
#endif
}

#ifndef UNIT_TEST
PhantomBtbPrefetcher::~PhantomBtbPrefetcher()
{
    if (fallbackEvent.scheduled()) {
        deschedule(fallbackEvent);
    }
    for (auto *pkt : l2TxQueue) {
        delete pkt->popSenderState();
        delete pkt;
    }
}
#endif

uint64_t
PhantomBtbPrefetcher::computeStorageBytes() const
{
    // Section 4.1: 40 + (12 + 6*78) + 16*12 + 64*78 = 5704 bits.
    return 5 + (12 + groupSize * 78 + 7) / 8 +
           (uint64_t(mshrs.size()) * 12 + 7) / 8 +
           (uint64_t(cfg.pbEntries) * 78 + 7) / 8;
}

uint64_t
PhantomBtbPrefetcher::computeAuxAdaptationBytes() const
{
    // Per hardware thread: wider records, full ASID, trigger PC, buffer
    // count, squash epoch and promotion cycle. PB and MSHRs are shared.
    constexpr unsigned tid_bits = sizeof(ThreadID) * 8;
    const uint64_t tgg_bits =
        groupSize * 2 + 16 + (64 - 12) + 1 + 3 + 64 + 64 + 1;
    const uint64_t pb_bits =
        uint64_t(cfg.pbEntries) * (2 + 16 + tid_bits + 1);
    const uint64_t mshr_bits =
        mshrs.size() * (16 + tid_bits + 1 + REGION_TAG_BITS + 64 + 64);
    return (tgg_bits + pb_bits + mshr_bits + 64 + 7) / 8;
}

void
PhantomBtbPrefetcher::onS3Lookup(
    ThreadID tid, Addr startAddr, uint8_t asidHash,
    std::vector<BTBEntry> &mbtbEntries)
{
    ++stats.lookupsS3;
    if (startAddr & 1) {
        return;
    }

    auto &state = threadState(tid);
    const uint16_t asid = host ? host->getThreadFullAsid(tid) :
        state.lookupAsid.value_or(asidHash);
    if (foldAsidHash16To4(asid) != asidHash) {
        return;
    }

    const Addr span = windowEnd(startAddr) - startAddr;
    auto promote = pb.end();
    const size_t initialSize = mbtbEntries.size();
    for (auto it = pb.begin(); it != pb.end(); ++it) {
        if (it->tid != tid || it->asid != asid ||
            it->entry.branch.pc - startAddr >= span ||
            containsValidBranchPC(mbtbEntries, it->entry.branch.pc)) {
            continue;
        }
        mbtbEntries.push_back(it->entry);
        if (promote == pb.end() ||
            it->entry.branch.pc < promote->entry.branch.pc) {
            promote = it;
        }
    }

    if (finalizeS3SideSupply(mbtbEntries, initialSize) == 0) {
        return;
    }

    const uint64_t now = nowCycle();
    if (state.lastPromoteCycle == now ||
        !host) {
        return;
    }
    state.lastPromoteCycle = now;
    const BTBEntry entry = promote->entry;
    pb.erase(promote);
    host->insertMbtbEntry(tid, asidHash, entry, true);
    ++stats.promotionsToMbtb;
}

void
PhantomBtbPrefetcher::onDemandBranchMiss(
    ThreadID tid, FetchTargetId, uint16_t fullAsid, Addr missBranchPC)
{
    threadState(tid).lookupAsid = fullAsid;
    triggerRegionPrefetch(tid, fullAsid, missBranchPC);
}

void
PhantomBtbPrefetcher::onCommitBlock(
    ThreadID tid, FetchTargetId, Addr, uint8_t,
    const std::vector<BranchOutcome> &branches)
{
    auto &tgg = threadState(tid).tgg;
    for (const auto &branch : branches) {
        const uint16_t asid = branch.fullAsid;
        if (tgg.asid != asid) {
            tgg = {};
            tgg.asid = asid;
        }
        if (!branch.taken && branch.branch.isCond &&
            branch.branch.target == branch.branch.pc + branch.branch.size) {
            continue;
        }
        if (branch.nativeMbtbHit || branch.nativeUbtbHit) {
            continue;
        }

        if (!tgg.triggerPC) {
            tgg.triggerPC = branch.branch.pc;
        }
        tgg.entries.emplace_back(branch.branch);
        if (tgg.entries.size() == groupSize) {
            flushTggGroup(tid, tgg);
            tgg.triggerPC = branch.branch.pc;
            tgg.entries.clear();
        }
    }
}

void
PhantomBtbPrefetcher::tick(ThreadID tid)
{
#ifdef UNIT_TEST
    completeFallbackReads(tid);
#endif
}

void
PhantomBtbPrefetcher::completeFallbackReads(std::optional<ThreadID> tid)
{
    const uint64_t now = nowCycle();
    for (auto &mshr : mshrs) {
        if (mshr.active && !mshr.realL2 && (!tid || mshr.tid == *tid) &&
            mshr.readyCycle <= now) {
            const auto &line = fallbackVirtualTable[mshr.key.index];
            completeRead(mshr, line.tid == mshr.tid, line.payload.bytes);
        }
    }
}

void
PhantomBtbPrefetcher::onPhantomL2ReadResp(
    ThreadID tid, uint32_t groupIdx, uint64_t reqId, bool l2Hit,
    const uint8_t (&payload)[64])
{
    for (auto &mshr : mshrs) {
        if (mshr.active && mshr.realL2 && mshr.tid == tid &&
            mshr.reqId == reqId && mshr.key.index == groupIdx) {
            completeRead(mshr, l2Hit, payload);
            return;
        }
    }
}

void
PhantomBtbPrefetcher::onSquash(ThreadID tid, FetchTargetId, Addr)
{
    auto &state = threadState(tid);
    ++state.squashEpoch;
}

void
PhantomBtbPrefetcher::onInvalidateFalseBranch(
    ThreadID tid, uint8_t asidHash, Addr falseBranchPC)
{
    const auto pb_before = pb.size();
    const auto keep_end = std::remove_if(pb.begin(), pb.end(),
        [&](const PbEntry &p) {
            return p.tid == tid &&
                   foldAsidHash16To4(p.asid) == asidHash &&
                   p.entry.branch.pc == falseBranchPC;
        });
    pb.erase(keep_end, pb.end());
    auto &state = threadState(tid);
    auto &tgg = state.tgg;
    size_t dropped = 0;
    if (foldAsidHash16To4(tgg.asid) == asidHash) {
        const auto remove_begin = std::remove_if(
            tgg.entries.begin(), tgg.entries.end(),
            [falseBranchPC](const BTBEntry &entry) {
                return entry.branch.pc == falseBranchPC;
            });
        dropped = std::distance(remove_begin, tgg.entries.end());
        tgg.entries.erase(remove_begin, tgg.entries.end());
        if (tgg.triggerPC == falseBranchPC) {
            tgg.triggerPC.reset();
            if (!tgg.entries.empty()) {
                tgg.triggerPC = tgg.entries.front().branch.pc;
            }
        }
    }
    // An older in-flight group could otherwise restore the false branch.
    ++state.squashEpoch;
    stats.falseBranchesInvalidated += pb_before - pb.size() + dropped;
}

void
PhantomBtbPrefetcher::onCodeSyncBarrier(ThreadID tid, uint16_t,
                                       uint32_t)
{
    onSquash(tid, 0, 0);
    auto &state = threadState(tid);
    state.codeEpoch = allocatePhantomCodeEpoch();
    state.tgg = {};
    pb.erase(std::remove_if(pb.begin(), pb.end(),
                 [tid](const PbEntry &p) { return p.tid == tid; }),
             pb.end());
    for (auto &line : fallbackVirtualTable) {
        if (line.tid == tid) {
            line.payload = {};
        }
    }
}

bool
PhantomBtbPrefetcher::useRealL2() const
{
#ifdef UNIT_TEST
    return cfg.useRealL2 && bool(testL2Request);
#else
    return cfg.useRealL2;
#endif
}

PhantomBtbPrefetcher::ThreadState &
PhantomBtbPrefetcher::threadState(ThreadID tid)
{
    const auto need = size_t(tid) + 1;
    if (threads.size() < need) {
        const auto previousSize = threads.size();
        threads.resize(need);
        for (auto i = previousSize; i < need; ++i)
            threads[i].codeEpoch = initialCodeEpoch;
    }
    return threads[tid];
}

uint64_t
PhantomBtbPrefetcher::nowCycle() const
{
    return static_cast<uint64_t>(curCycle());
}

PhantomBtbPrefetcher::GroupKey
PhantomBtbPrefetcher::groupKey(Addr pc, uint16_t asid) const
{
    // Fixed byte regions approximate the paper's 32 instructions on RVC.
    const Addr region = pc >> std::min(cfg.regionShift, 63u);
    const auto index = uint32_t(region % numVirtualGroups);
    const auto region_tag =
        uint16_t((region / numVirtualGroups) & mask(REGION_BITS));
    return {index, region_tag, asid};
}

void
PhantomBtbPrefetcher::flushTggGroup(ThreadID tid, const Tgg &tgg)
{
    const auto key = groupKey(*tgg.triggerPC, tgg.asid);
    GroupPayload payload;
    const bool realL2 = useRealL2();
    if (realL2) {
        const auto result = packL2Group(
            payload.bytes, key, tid, threadState(tid).codeEpoch, tgg.entries);
        if (result.truncated)
            stats.backingStoreBranchesTruncated +=
                tgg.entries.size() - result.encodedCount;
        if (!result.encodedCount)
            return;
    } else {
        packVirtualGroup(payload.bytes, key, tgg.entries);
    }
    if (!(payload.bytes[0] & mask(MASK_BITS))) {
        return;
    }

    if (realL2) {
        if (!enqueueL2(tid, key.index, 0, payload.bytes)) {
            return;
        }
    } else {
        if (fallbackVirtualTable.empty()) {
            fallbackVirtualTable.resize(numVirtualGroups);
        }
        fallbackVirtualTable[key.index] = {tid, payload};
    }
    ++stats.backingStoreWrites;
}

void
PhantomBtbPrefetcher::triggerRegionPrefetch(
    ThreadID tid, uint16_t asid, Addr pc)
{
#ifndef UNIT_TEST
    if (isDraining() || cpuSwitchedOut) {
        return;
    }
#endif
    if (std::any_of(pb.begin(), pb.end(), [&](const PbEntry &p) {
            return p.tid == tid && p.asid == asid && p.entry.branch.pc == pc;
        })) {
        return;
    }

    const bool real_l2 = useRealL2();
    const auto key = groupKey(pc, asid);
    const auto epoch = threadState(tid).squashEpoch;
    MshrEntry *free = nullptr;
    for (auto &mshr : mshrs) {
        if (!mshr.active && !free) {
            free = &mshr;
        }
        if (mshr.active && mshr.tid == tid && mshr.asid == asid &&
            mshr.epochSnapshot == epoch && mshr.key.index == key.index &&
            mshr.key.regionTag == key.regionTag &&
            mshr.realL2 == real_l2) {
            return;
        }
    }
    if (!free) {
        return;
    }
    if (!real_l2 && fallbackVirtualTable.empty()) {
        fallbackVirtualTable.resize(numVirtualGroups);
    }

    const uint64_t req_id = ++nextReqId;
    const uint64_t ready = real_l2 ? 0 :
        nowCycle() + cfg.l2LatencyCycles;
    *free = {key, tid, asid, true, real_l2, req_id, epoch, ready};
    if (!real_l2 || enqueueL2(tid, key.index, req_id, nullptr)) {
        ++stats.backingStoreReads;
    } else if (free->reqId == req_id) {
        free->active = false;
    }
#ifndef UNIT_TEST
    if (!real_l2) {
        scheduleFallback();
    }
#endif
}

void
PhantomBtbPrefetcher::completeRead(
    MshrEntry &mshr, bool hit, const uint8_t (&payload)[64])
{
    const auto request = mshr;
    mshr.active = false;
    const auto tid = request.tid;
    if (!hit || request.epochSnapshot != threads[tid].squashEpoch) {
        return;
    }

    const auto asid_hash = foldAsidHash16To4(request.asid);
    if (request.realL2 && host &&
        host->getThreadFullAsid(tid) != request.asid) {
        return;
    }
    const auto entries = request.realL2 ?
        unpackL2Group(payload, request.key, tid, threads[tid].codeEpoch) :
        unpackVirtualGroup(payload, request.key);
    for (const auto &entry : entries) {
        if (host && containsValidBranchPC(
                host->lookupMbtbNoSideEffect(tid, asid_hash, entry.branch.pc),
                entry.branch.pc)) {
            ++stats.redundantArrivals;
            continue;
        }
        auto existing = std::find_if(pb.begin(), pb.end(),
            [&](const PbEntry &p) {
                return p.tid == tid && p.asid == request.asid &&
                       p.entry.branch.pc == entry.branch.pc;
            });
        if (existing != pb.end()) {
            existing->entry = entry;
        } else if (cfg.pbEntries != 0) {
            if (pb.size() == cfg.pbEntries) {
                pb.pop_front();
                ++stats.sideBufferEvicts;
            }
            pb.push_back({tid, request.asid, entry});
            ++stats.sideBufferInserts;
        }
    }
}

bool
PhantomBtbPrefetcher::enqueueL2(
    ThreadID tid, uint32_t groupIdx, uint64_t reqId,
    const uint8_t *writePayload)
{
#ifdef UNIT_TEST
    return testL2Request(tid, groupIdx, reqId, writePayload);
#else
    constexpr unsigned lineSize = 64;
    if (isDraining() || cpuSwitchedOut ||
        l2TxQueue.size() + l2Outstanding >= 32) {
        return false;
    }
    if (!l2Base) {
        l2Base = findL2Base();
        fatal_if(!l2Base, "%s: no suitable shared L2 address range", name());
    }

    auto req = std::make_shared<Request>(
        groupAddress(*l2Base, groupIdx), lineSize, Request::SECURE,
        l2RequestorId);
    Request::XsMetadata metadata;
    metadata.isSidebandMetadata = true;
    req->setXsMetadata(metadata);

    auto *pkt = new Packet(req, writePayload ? MemCmd::WriteReq :
                                               MemCmd::ReadReq);
    pkt->pushSenderState(new PhantomL2SenderState(groupIdx, reqId, tid));
    pkt->allocate();
    if (writePayload) {
        std::memcpy(pkt->getPtr<uint8_t>(), writePayload, lineSize);
    }
    l2TxQueue.push_back(pkt);
    sendL2Requests();
    return true;
#endif
}

#ifndef UNIT_TEST
Port &
PhantomBtbPrefetcher::getPort(const std::string &if_name, PortID idx)
{
    if (if_name == "l2_port") {
        fatal_if(idx != 0, "%s: l2_port only accepts index 0", name());
        return l2Port;
    }
    return BaseBtbPrefetcher::getPort(if_name, idx);
}

std::optional<Addr>
PhantomBtbPrefetcher::findL2Base() const
{
    const Addr bytes = Addr(numVirtualGroups) * 64;
    const auto routes = l2Port.getAddrRanges();
    const auto ram = system->getPhysMem().getConfAddrRanges();
    std::optional<Addr> base;
    Addr largest = 0;
    for (const auto &route : routes) {
        if (route.interleaved()) {
            continue;
        }
        for (const auto &range : ram) {
            if (range.interleaved()) {
                continue;
            }
            const Addr start = std::max(route.start(), range.start());
            const Addr end = std::min(route.end(), range.end());
            if (end <= start || end - start < bytes ||
                end - start <= largest) {
                continue;
            }
            const Addr aligned = (end - bytes) & ~Addr(63);
            if (aligned < start) {
                continue;
            }
            base = aligned;
            largest = end - start;
        }
    }
    return base;
}

PhantomBtbPrefetcher::L2Port::L2Port(PhantomBtbPrefetcher &owner)
    : RequestPort(owner.name() + ".l2_port"), owner(owner)
{}

bool
PhantomBtbPrefetcher::L2Port::recvTimingResp(PacketPtr pkt)
{
    assert(pkt->req->isSidebandMetadata() && owner.l2Outstanding);
    panic_if(!pkt->senderState, "%s: missing Phantom L2 sender state", name());
    std::unique_ptr<Packet::SenderState> sender_state(pkt->popSenderState());
    const auto *state =
        dynamic_cast<const PhantomL2SenderState *>(sender_state.get());
    panic_if(!state, "%s: missing Phantom L2 sender state", name());
    --owner.l2Outstanding;
    if (pkt->isRead()) {
        const bool hit = !pkt->req->isSidebandMiss();
        uint8_t bytes[64]{};
        if (hit) {
            std::memcpy(bytes, pkt->getConstPtr<uint8_t>(), sizeof(bytes));
        }
        owner.onPhantomL2ReadResp(
            state->tid, state->groupIdx, state->reqId, hit, bytes);
    }
    delete pkt;
    owner.sendL2Requests();
    owner.checkDrain();
    return true;
}

void
PhantomBtbPrefetcher::L2Port::recvReqRetry()
{
    owner.l2RetryPending = false;
    owner.sendL2Requests();
    owner.checkDrain();
}

void
PhantomBtbPrefetcher::sendL2Requests()
{
    while (!l2RetryPending && !l2TxQueue.empty()) {
        if (!l2Port.sendTimingReq(l2TxQueue.front())) {
            l2RetryPending = true;
            break;
        }
        ++l2Outstanding;
        l2TxQueue.pop_front();
    }
}

void
PhantomBtbPrefetcher::scheduleFallback()
{
    auto next = std::numeric_limits<uint64_t>::max();
    for (const auto &mshr : mshrs) {
        if (mshr.active && !mshr.realL2) {
            next = std::min(next, mshr.readyCycle);
        }
    }
    if (next != std::numeric_limits<uint64_t>::max()) {
        const auto now = nowCycle();
        const Tick when = clockEdge(Cycles(next > now ? next - now : 0));
        if (!fallbackEvent.scheduled() || when < fallbackEvent.when()) {
            reschedule(fallbackEvent, when, true);
        }
    }
}

void
PhantomBtbPrefetcher::processFallback()
{
    completeFallbackReads(std::nullopt);
    scheduleFallback();
    checkDrain();
}

bool
PhantomBtbPrefetcher::hasPendingWork() const
{
    return !l2TxQueue.empty() || l2RetryPending || l2Outstanding ||
           fallbackEvent.scheduled();
}

DrainState
PhantomBtbPrefetcher::drain()
{
    return hasPendingWork() ? DrainState::Draining : DrainState::Drained;
}

void
PhantomBtbPrefetcher::checkDrain()
{
    if (drainState() == DrainState::Draining && !hasPendingWork()) {
        signalDrainDone();
    }
}
#endif

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace gem5::branch_prediction::btb_pred
