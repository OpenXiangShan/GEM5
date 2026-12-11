/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "cpu/pred/btb/prefetch/btb_predecoder.hh"

#include <algorithm>
#include <cstring>

#include "base/bitfield.hh"

#ifndef UNIT_TEST
#include "base/logging.hh"
#include "cpu/o3/trace/TraceReader.hh"

#endif

namespace gem5
{
namespace branch_prediction
{
namespace btb_pred
{
#ifdef UNIT_TEST
namespace test
{
#endif

namespace
{

inline uint16_t
readLe16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0]) |
           (static_cast<uint16_t>(p[1]) << 8);
}

inline bool
isLinkReg(unsigned reg)
{
    return reg == 1 || reg == 5;
}

} // namespace

BranchInfo
BtbPredecoder::decodeRiscvInst(Addr pc, uint32_t inst, uint8_t size)
{
    BranchInfo br;
    if (size == 2) {
        const unsigned op = bits(inst, 1, 0);
        if (op == 0x1) {
            const unsigned funct3 = bits(inst, 15, 13);
            if (funct3 == 5) {
                // C.J (RV64: funct3=1 is C.ADDIW, not C.JAL)
                const int64_t disp = sext<12>(
                    (bits(inst, 12) << 11) | (bits(inst, 11) << 4) |
                    (bits(inst, 10, 9) << 8) | (bits(inst, 8) << 10) |
                    (bits(inst, 7) << 6) | (bits(inst, 6) << 7) |
                    (bits(inst, 5, 3) << 1) | (bits(inst, 2) << 5));
                br.pc = pc;
                br.target = static_cast<Addr>(static_cast<int64_t>(pc) + disp);
                br.size = 2;
                br.isDirect = true;
                return br;
            }
            if (funct3 == 6 || funct3 == 7) {
                // C.BEQZ / C.BNEZ
                const int64_t disp = sext<9>(
                    (bits(inst, 12) << 8) | (bits(inst, 11, 10) << 3) |
                    (bits(inst, 6, 5) << 6) | (bits(inst, 4, 3) << 1) |
                    (bits(inst, 2) << 5));
                br.pc = pc;
                br.target = static_cast<Addr>(static_cast<int64_t>(pc) + disp);
                br.size = 2;
                br.isCond = true;
                br.isDirect = true;
                return br;
            }
        } else if (op == 0x2) {
            const unsigned funct4 = bits(inst, 15, 12);
            const unsigned rs1 = bits(inst, 11, 7);
            const unsigned rs2 = bits(inst, 6, 2);
            if (funct4 == 0x8 && rs2 == 0 && rs1 != 0) {
                // C.JR rs1 -> jalr x0, 0(rs1)
                br.pc = pc;
                br.target = 0;
                br.size = 2;
                br.isIndirect = true;
                br.isReturn = isLinkReg(rs1);
                return br;
            }
            if (funct4 == 0x9 && rs2 == 0 && rs1 != 0) {
                // C.JALR rs1 -> jalr x1, 0(rs1) (rs1==0 is C.EBREAK)
                br.pc = pc;
                br.target = 0;
                br.size = 2;
                br.isIndirect = true;
                br.isCall = true;
                br.isReturn = (rs1 == 5);
                return br;
            }
        }
        return BranchInfo();
    }

    if (size == 4 && bits(inst, 1, 0) == 0x3) {
        const unsigned opcode = bits(inst, 6, 0);
        if (opcode == 0x6f) {
            // JAL rd, offset
            const unsigned rd = bits(inst, 11, 7);
            const int64_t disp = sext<21>(
                (bits(inst, 31) << 20) | (bits(inst, 19, 12) << 12) |
                (bits(inst, 20) << 11) | (bits(inst, 30, 21) << 1));
            br.pc = pc;
            br.target = static_cast<Addr>(static_cast<int64_t>(pc) + disp);
            br.size = 4;
            br.isDirect = true;
            br.isCall = isLinkReg(rd);
            return br;
        }
        if (opcode == 0x67 && bits(inst, 14, 12) == 0) {
            // JALR rd, rs1, offset
            const unsigned rd = bits(inst, 11, 7);
            const unsigned rs1 = bits(inst, 19, 15);
            const bool rdLink = isLinkReg(rd);
            const bool rs1Link = isLinkReg(rs1);
            br.pc = pc;
            br.target = 0;
            br.size = 4;
            br.isIndirect = true;
            br.isCall = rdLink;
            br.isReturn = rs1Link && (!rdLink || rd != rs1);
            return br;
        }
        if (opcode == 0x63) {
            // Conditional BRANCH
            const unsigned funct3 = bits(inst, 14, 12);
            if (funct3 == 2 || funct3 == 3) {
                return BranchInfo();
            }
            const int64_t disp = sext<13>(
                (bits(inst, 31) << 12) | (bits(inst, 7) << 11) |
                (bits(inst, 30, 25) << 5) | (bits(inst, 11, 8) << 1));
            br.pc = pc;
            br.target = static_cast<Addr>(static_cast<int64_t>(pc) + disp);
            br.size = 4;
            br.isCond = true;
            br.isDirect = true;
            return br;
        }
    }
    return BranchInfo();
}

BtbPredecodeResult
BtbPredecoder::decodeLine(
    const BtbPredecodeRequest &req, bool rvcSync, const uint8_t *bytes,
    bool hasNext2Bytes, uint16_t next2Bytes)
{
    BtbPredecodeResult result;
    const auto &line = req.line;
    if (isTraceMode()) {
        if (req.shadowRegions) {
            lookupTraceShadowRegions(
                line.lineVaddr, line.entryStartPC, line.actualExitEndPC,
                req.doHead && line.entryInThisLine &&
                    line.entryIsControlTarget,
                req.doTail && line.exitInThisLine, result.branches);
        } else {
            lookupTraceLine(line.lineVaddr, result.branches);
        }
        result.fullyDecoded =
            getTracePredecodeMode() == TracePredecodeMode::StaticPreScan &&
            isTracePrescanComplete();
        return result;
    }
    if (!bytes) {
        return result;
    }
    if (!rvcSync) {
        if (req.shadowRegions) {
            decodeRiscvShadowRegions(
                line.lineVaddr, bytes, hasNext2Bytes, next2Bytes,
                line.entryStartPC, line.actualExitEndPC,
                req.doHead && line.entryInThisLine &&
                    line.entryIsControlTarget,
                req.doTail && line.exitInThisLine, result.branches,
                &result.missingCrossLineTail);
        } else {
            decodeRiscvLine(line.lineVaddr, bytes, hasNext2Bytes, next2Bytes,
                            result.branches, &result.missingCrossLineTail);
        }
        result.fullyDecoded = !result.missingCrossLineTail;
    } else if (req.shadowRegions) {
        decodeRiscvShadowRegionsSynced(
            line.fullAsid, line.codeEpoch, line.lineVaddr, bytes,
            hasNext2Bytes, next2Bytes, line.entryInThisLine, line.entryStartPC,
            line.entryIsControlTarget, line.exitInThisLine,
            line.actualExitEndPC, req.doHead, req.doTail, result.branches,
            &result.missingCrossLineTail, &result.fullyDecoded);
    } else {
        decodeRiscvLineSynced(
            line.fullAsid, line.codeEpoch, line.lineVaddr, bytes,
            hasNext2Bytes, next2Bytes, req.hasAnchor, req.anchorPC,
            req.anchorIsControlTarget, result.branches, result.fullyDecoded,
            result.missingCrossLineTail);
    }
    return result;
}

BtbPredecoder::RiscvScan
BtbPredecoder::scanRiscvSlots(
    Addr lineBase, const uint8_t *bytes, bool extraNext2BytesValid,
    uint16_t extraNext2Bytes, size_t startOff, size_t endOff)
{
    RiscvScan scan{};
    for (size_t off = startOff; off < endOff;) {
        const uint16_t low = readLe16(bytes + off);
        const uint8_t size = riscvInstSize(low);
        const size_t nextOff = off + size;

        if (off < 32 && nextOff >= 32) {
            scan.learned32 = true;
            scan.nextSkip32 = nextOff > 32;
        }
        if (nextOff >= kLineSize) {
            scan.learned64 = true;
            scan.nextSkip64 = nextOff > kLineSize;
        }

        auto &slot = scan.slots[scan.count++];
        slot.pc = lineBase + off;
        slot.size = size;
        if (size == 2) {
            slot.branch = decodeRiscvInst(slot.pc, low, size);
        } else if (nextOff <= kLineSize || extraNext2BytesValid) {
            const uint16_t high = nextOff <= kLineSize ?
                readLe16(bytes + off + 2) : extraNext2Bytes;
            const uint32_t full = low | (uint32_t(high) << 16);
            slot.branch = decodeRiscvInst(slot.pc, full, size);
        } else {
            // The low parcel still determines the slot and next-line phase.
            scan.missingCrossLineTail = true;
        }
        off = nextOff;
    }
    return scan;
}

void
BtbPredecoder::decodeRiscvLine(
    Addr lineBase, const uint8_t *bytes, bool extraNext2BytesValid,
    uint16_t extraNext2Bytes, std::vector<BranchInfo> &out, bool *missingTail)
{
    out.clear();
    const auto scan = bytes ?
        scanRiscvSlots(lineBase & kLineMask, bytes, extraNext2BytesValid,
                       extraNext2Bytes, 0) : RiscvScan{};
    for (const auto &slot : scan) {
        if (slot.branch.size > 0) {
            out.push_back(slot.branch);
        }
    }
    if (missingTail) {
        *missingTail = scan.missingCrossLineTail;
    }
}

void
BtbPredecoder::decodeRiscvShadowRegions(
    Addr lineBase, const uint8_t *bytes, bool extraNext2BytesValid,
    uint16_t extraNext2Bytes, Addr entryStartPC, Addr exitEndPC,
    bool doHead, bool doTail, std::vector<BranchInfo> &out, bool *missingTail)
{
    out.clear();
    if (missingTail) {
        *missingTail = false;
    }
    if (!bytes) {
        return;
    }
    lineBase &= kLineMask;

    // Legacy completeness follows the byte-zero chain. Reuse its slots for
    // a shadow region whenever its first instruction is on that chain.
    RiscvScan lineScan{};
    if (missingTail) {
        lineScan = scanRiscvSlots(
            lineBase, bytes, extraNext2BytesValid, extraNext2Bytes, 0);
        *missingTail = lineScan.missingCrossLineTail;
    }
    const auto appendRegion = [&](size_t start, size_t end) {
        const auto append = [&](auto first, auto last) {
            for (; first != last && first->pc - lineBase < end; ++first) {
                if (first->branch.size > 0) {
                    out.push_back(first->branch);
                }
            }
        };
        const auto first = std::find_if(
            lineScan.begin(), lineScan.end(),
            [&](const auto &slot) { return slot.pc == lineBase + start; });
        if (first != lineScan.end()) {
            append(first, lineScan.end());
        } else {
            const auto region = scanRiscvSlots(
                lineBase, bytes, extraNext2BytesValid, extraNext2Bytes,
                start, end);
            if (missingTail && region.missingCrossLineTail) {
                *missingTail = true;
            }
            append(region.begin(), region.end());
        }
    };

    // 1. Head region: [lineBase, entryStartPC) with Skia path validation
    if (doHead && entryStartPC > lineBase &&
        (entryStartPC - lineBase) <= kLineSize &&
        ((entryStartPC & 1) == 0)) {
        const size_t targetOff = static_cast<size_t>(entryStartPC - lineBase);
        size_t chosenStart = kLineSize;
        unsigned validPathCount = 0;

        // Count valid paths from every preceding halfword.
        for (size_t candStart = 0;
             candStart < targetOff && validPathCount <= 6; candStart += 2) {
            size_t p = candStart;
            while (p < targetOff) {
                const uint16_t low = readLe16(bytes + p);
                p += riscvInstSize(low);
            }
            if (p == targetOff) {
                if (validPathCount == 0) {
                    chosenStart = candStart;
                }
                ++validPathCount;
            }
        }

        if (validPathCount > 0 && validPathCount <= 6 &&
            chosenStart < targetOff) {
            appendRegion(chosenStart, targetOff);
        }
    }

    // Tail starts at the first instruction after the predicted exit.
    if (doTail && exitEndPC >= lineBase &&
        (exitEndPC - lineBase) < kLineSize &&
        ((exitEndPC & 1) == 0)) {
        appendRegion(exitEndPC - lineBase, kLineSize);
    }
}

const BtbPredecoder::RvcLinePhaseEntry *
BtbPredecoder::findPhaseEntry(uint16_t fullAsid, uint32_t codeEpoch,
                              Addr lineBase) const
{
    lineBase &= kLineMask;
    const size_t setIdx = (lineBase >> 6) & (kPhaseSets - 1);
    for (const auto &way : rvcPhaseTable[setIdx]) {
        if (way.valid && way.fullAsid == fullAsid &&
            way.codeEpoch == codeEpoch && way.lineBase == lineBase) {
            return &way;
        }
    }
    return nullptr;
}

BtbPredecoder::RvcLinePhaseEntry &
BtbPredecoder::ensurePhaseEntry(uint16_t fullAsid, uint32_t codeEpoch,
                                Addr lineBase)
{
    lineBase &= kLineMask;
    const size_t setIdx = (lineBase >> 6) & (kPhaseSets - 1);
    auto &set = rvcPhaseTable[setIdx];
    for (auto &way : set) {
        if (way.valid && way.fullAsid == fullAsid &&
            way.lineBase == lineBase) {
            if (way.codeEpoch != codeEpoch) {
                way.codeEpoch = codeEpoch;
                way.known0 = false;
                way.skip0 = false;
                way.known32 = false;
                way.skip32 = false;
            }
            way.lruTick = ++rvcPhaseClock;
            return way;
        }
    }
    for (auto &way : set) {
        if (!way.valid) {
            way = RvcLinePhaseEntry{};
            way.valid = true;
            way.fullAsid = fullAsid;
            way.codeEpoch = codeEpoch;
            way.lineBase = lineBase;
            way.lruTick = ++rvcPhaseClock;
            return way;
        }
    }
    auto victim = std::min_element(
        set.begin(), set.end(),
        [](const RvcLinePhaseEntry &a, const RvcLinePhaseEntry &b) {
            return a.lruTick < b.lruTick;
        });
    *victim = RvcLinePhaseEntry{};
    victim->valid = true;
    victim->fullAsid = fullAsid;
    victim->codeEpoch = codeEpoch;
    victim->lineBase = lineBase;
    victim->lruTick = ++rvcPhaseClock;
    return *victim;
}

void
BtbPredecoder::recordRvcLineEntryPhase(uint16_t fullAsid, Addr lineBase,
                                       bool skip0, uint32_t codeEpoch)
{
    auto &e = ensurePhaseEntry(fullAsid, codeEpoch, lineBase);
    e.known0 = true;
    e.skip0 = skip0;
}

void
BtbPredecoder::recordRvcLineMidPhase(uint16_t fullAsid, uint32_t codeEpoch,
                                     Addr lineBase, bool skip32)
{
    auto &e = ensurePhaseEntry(fullAsid, codeEpoch, lineBase);
    e.known32 = true;
    e.skip32 = skip32;
}

bool
BtbPredecoder::lookupRvcLineEntryPhase(uint16_t fullAsid, Addr lineBase,
                                       bool &skip0Out,
                                       uint32_t codeEpoch) const
{
    const RvcLinePhaseEntry *e = findPhaseEntry(fullAsid, codeEpoch, lineBase);
    if (e && e->known0) {
        skip0Out = e->skip0;
        return true;
    }
    return false;
}

void
BtbPredecoder::clearRvcPhaseTable()
{
    for (auto &set : rvcPhaseTable) {
        for (auto &way : set) {
            way = RvcLinePhaseEntry{};
        }
    }
    rvcPhaseClock = 0;
}

void
BtbPredecoder::decodeRiscvLineSynced(
    uint16_t fullAsid, uint32_t codeEpoch, Addr lineBase,
    const uint8_t *bytes, bool extraNext2BytesValid,
    uint16_t extraNext2Bytes, bool hasAnchor, Addr anchorPC,
    bool anchorIsControlTarget, std::vector<BranchInfo> &out,
    bool &fullyDecodedOut, bool &missingCrossLineTailOut)
{
    out.clear();
    fullyDecodedOut = false;
    missingCrossLineTailOut = false;
    if (!bytes) {
        return;
    }
    lineBase &= kLineMask;

    const RvcLinePhaseEntry *phase =
        findPhaseEntry(fullAsid, codeEpoch, lineBase);
    const bool known0 = (phase && phase->known0);
    const bool skip0 = known0 ? phase->skip0 : false;
    const bool known32 = (phase && phase->known32);
    const bool skip32 = known32 ? phase->skip32 : false;

    const bool validAnchor = hasAnchor && anchorPC >= lineBase &&
        (anchorPC - lineBase) < kLineSize && (anchorPC & 1ULL) == 0ULL;
    const size_t anchorOff = validAnchor ? anchorPC - lineBase : kLineSize;
    size_t startOff = kLineSize;
    bool lineEntryPhaseConflict = false;
    if (hasAnchor && anchorIsControlTarget && anchorPC == lineBase) {
        startOff = 0;
        lineEntryPhaseConflict = known0 && skip0;
        if (!known0) {
            recordRvcLineEntryPhase(fullAsid, lineBase, false, codeEpoch);
        }
        fullyDecodedOut = !lineEntryPhaseConflict;
    } else if (known0) {
        startOff = skip0 ? 2u : 0u;
        fullyDecodedOut = true;
    } else if (validAnchor) {
        if (anchorIsControlTarget || ((anchorPC & 31ULL) != 0ULL)) {
            startOff = anchorOff;
            if (anchorOff == 0u) {
                recordRvcLineEntryPhase(fullAsid, lineBase, false, codeEpoch);
                fullyDecodedOut = true;
            }
        } else if (anchorOff == 32u && known32) {
            startOff = skip32 ? 34u : 32u;
        }
    }

    if (startOff >= kLineSize) {
        return;
    }

    auto scan = scanRiscvSlots(
        lineBase, bytes, extraNext2BytesValid, extraNext2Bytes, startOff);
    if (known0 && validAnchor && anchorIsControlTarget &&
        startOff < anchorOff &&
        std::none_of(scan.begin(), scan.end(),
                     [anchorPC](const auto &slot) {
                         return slot.pc == anchorPC;
                     })) {
        // A cached instruction boundary crossed the explicit target.
        lineEntryPhaseConflict = true;
        fullyDecodedOut = false;
        scan = scanRiscvSlots(
            lineBase, bytes, extraNext2BytesValid, extraNext2Bytes, anchorOff);
    }

    missingCrossLineTailOut = scan.missingCrossLineTail;
    fullyDecodedOut &= !missingCrossLineTailOut;
    if (!lineEntryPhaseConflict) {
        learnRvcPhases(fullAsid, codeEpoch, lineBase, scan);
    }
    for (const auto &slot : scan) {
        if (slot.branch.size > 0) {
            out.push_back(slot.branch);
        }
    }
}

void
BtbPredecoder::learnRvcPhases(
    uint16_t fullAsid, uint32_t codeEpoch, Addr lineBase,
    const RiscvScan &scan)
{
    if (scan.learned32) {
        recordRvcLineMidPhase(fullAsid, codeEpoch, lineBase, scan.nextSkip32);
    }
    if (scan.learned64) {
        recordRvcLineEntryPhase(
            fullAsid, lineBase + kLineSize, scan.nextSkip64, codeEpoch);
    }
}

void
BtbPredecoder::decodeRiscvShadowRegionsSynced(
    uint16_t fullAsid, uint32_t codeEpoch, Addr lineBase, const uint8_t *bytes,
    bool extraNext2BytesValid, uint16_t extraNext2Bytes,
    bool entryInThisLine, Addr entryStartPC, bool entryIsControlTarget,
    bool exitInThisLine, Addr actualExitEndPC,
    bool doHead, bool doTail, std::vector<BranchInfo> &out,
    bool *missingTail, bool *fullyDecoded)
{
    out.clear();
    if (missingTail) {
        *missingTail = false;
    }
    if (fullyDecoded) {
        *fullyDecoded = false;
    }
    if (!bytes || (!doHead && !doTail)) {
        return;
    }
    lineBase &= kLineMask;

    const RvcLinePhaseEntry *phase =
        findPhaseEntry(fullAsid, codeEpoch, lineBase);
    const bool known0 = (phase && phase->known0);
    const bool skip0 = known0 ? phase->skip0 : false;
    const bool known32 = (phase && phase->known32);
    const bool skip32 = known32 ? phase->skip32 : false;

    size_t resolvedEntryOff = kLineSize;
    if (entryInThisLine && entryStartPC >= lineBase &&
        (entryStartPC - lineBase) < kLineSize &&
        ((entryStartPC & 1ULL) == 0ULL)) {
        const size_t rawOff = static_cast<size_t>(entryStartPC - lineBase);
        if (entryIsControlTarget || ((entryStartPC & 31ULL) != 0ULL)) {
            resolvedEntryOff = rawOff;
            if (rawOff == 0u && !known0) {
                recordRvcLineEntryPhase(fullAsid, lineBase, false, codeEpoch);
            }
        } else if (rawOff == 0u && known0) {
            resolvedEntryOff = skip0 ? 2u : 0u;
        } else if (rawOff == 32u && known32) {
            resolvedEntryOff = skip32 ? 34u : 32u;
        } else if (known0) {
            size_t cur = skip0 ? 2u : 0u;
            while (cur < rawOff && cur < kLineSize) {
                cur += riscvInstSize(readLe16(bytes + cur));
            }
            resolvedEntryOff = cur;
        }
    } else if (!entryInThisLine && known0) {
        // Sequential entry into the second cache line of a fetch window
        resolvedEntryOff = skip0 ? 2u : 0u;
    }

    size_t scanStartOff = kLineSize;
    bool startedFromLineEntry = false;
    bool lineEntryPhaseConflict = false;
    if (entryInThisLine && entryIsControlTarget && entryStartPC == lineBase) {
        scanStartOff = 0;
        startedFromLineEntry = true;
        lineEntryPhaseConflict = known0 && skip0;
        if (!known0) {
            recordRvcLineEntryPhase(fullAsid, lineBase, false, codeEpoch);
        }
    } else if (known0 || (entryInThisLine && resolvedEntryOff == 0u)) {
        scanStartOff = (known0 && skip0) ? 2u : 0u;
        startedFromLineEntry = true;
    } else if (resolvedEntryOff < kLineSize) {
        scanStartOff = resolvedEntryOff;
    } else if (doTail && exitInThisLine && actualExitEndPC >= lineBase &&
               (actualExitEndPC - lineBase) < kLineSize &&
               ((actualExitEndPC & 1ULL) == 0ULL)) {
        scanStartOff = static_cast<size_t>(actualExitEndPC - lineBase);
    }

    if (scanStartOff >= kLineSize) {
        return;
    }

    auto scan = scanRiscvSlots(
        lineBase, bytes, extraNext2BytesValid, extraNext2Bytes, scanStartOff);

    // Verify Head length-chain consistency: if we started from known0 before
    // a mid-line control target `resolvedEntryOff`, the decoded chain MUST
    // hit `lineBase + resolvedEntryOff` cleanly. If data-in-text bytes caused
    // a 32-bit parcel to straddle `resolvedEntryOff`, reject the Head chain
    // and rescan cleanly from `resolvedEntryOff`.
    bool headChainValid = false;
    if (startedFromLineEntry && entryInThisLine && entryIsControlTarget &&
        resolvedEntryOff > 0u && resolvedEntryOff < kLineSize) {
        const Addr targetEntryPC = lineBase + resolvedEntryOff;
        headChainValid = std::any_of(
            scan.begin(), scan.end(), [targetEntryPC](const auto &slot) {
                return slot.pc == targetEntryPC;
            });
        if (!headChainValid) {
            startedFromLineEntry = false;
            lineEntryPhaseConflict = true;
            scan = scanRiscvSlots(
                lineBase, bytes, extraNext2BytesValid, extraNext2Bytes,
                resolvedEntryOff);
        }
    }

    if (missingTail) {
        *missingTail = scan.missingCrossLineTail;
    }
    if (fullyDecoded) {
        *fullyDecoded = startedFromLineEntry && !scan.missingCrossLineTail &&
                        !lineEntryPhaseConflict;
    }
    if (!lineEntryPhaseConflict) {
        learnRvcPhases(fullAsid, codeEpoch, lineBase, scan);
    }

    const Addr realEntryPC =
        resolvedEntryOff <= kLineSize ? lineBase + resolvedEntryOff : lineBase;

    // Exact Tail start: ONLY active when the block's architectural/predicted
    // exit actually falls inside this cache line (`exitInThisLine`). Never
    // skip an instruction that already starts at `actualExitEndPC`; only
    // advance if the exit PC fell strictly inside the instruction.
    const bool tailAllowed =
        doTail && exitInThisLine && actualExitEndPC >= lineBase &&
        (actualExitEndPC - lineBase) < kLineSize;
    size_t realExitEndOff = tailAllowed ?
        static_cast<size_t>(actualExitEndPC - lineBase) : kLineSize;
    if (tailAllowed) {
        for (const auto &slot : scan) {
            const size_t slotOff = static_cast<size_t>(slot.pc - lineBase);
            if (slotOff < realExitEndOff &&
                slotOff + slot.size > realExitEndOff) {
                realExitEndOff = slotOff + slot.size;
                break;
            }
            if (slotOff >= realExitEndOff) {
                break;
            }
        }
    }

    const bool headAllowed =
        doHead && entryInThisLine && entryIsControlTarget &&
        headChainValid && (realEntryPC > lineBase);

    for (const auto &slot : scan) {
        if (slot.branch.size == 0) {
            continue;
        }
        const size_t slotOff = static_cast<size_t>(slot.pc - lineBase);
        if (headAllowed && slot.pc < realEntryPC) {
            out.push_back(slot.branch);
        } else if (tailAllowed && slotOff >= realExitEndOff &&
                   slotOff < kLineSize) {
            out.push_back(slot.branch);
        }
    }
}

void
BtbPredecoder::recordCommittedBranches(
    const std::vector<BranchOutcome> &branches)
{
    if (!isTraceMode() ||
        getTracePredecodeMode() != TracePredecodeMode::OnlineSeen) {
        return;
    }
    for (const auto &outcome : branches) {
        const auto &branch = outcome.branch;
        if (!outcome.taken &&
            (branch.isIndirect || (branch.isCond &&
             branch.target == branch.pc + branch.size))) {
            continue;
        }
        recordTraceBranch(branch);
    }
}

void
BtbPredecoder::recordTraceBranch(const BranchInfo &branch)
{
    if (branch.size == 0) {
        return;
    }
    BranchInfo sanitized = branch;
    if (sanitized.isIndirect || sanitized.isReturn) {
        sanitized.target = 0;
    }
    const Addr lineBase = sanitized.pc & kLineMask;
    auto &vec = traceLineBranches[lineBase];
    auto it = std::lower_bound(
        vec.begin(), vec.end(), sanitized.pc,
        [](const BranchInfo &a, Addr pc) { return a.pc < pc; });
    if (it != vec.end() && it->pc == sanitized.pc) {
        // If an earlier observation was a not-taken conditional without target
        // (target == 0 or target == fallthrough) and now we observe a real
        // taken direct target, upgrade the static direct target!
        if (sanitized.isDirect && sanitized.target != 0 &&
            sanitized.target != sanitized.pc + sanitized.size &&
            (it->target == 0 || it->target == it->pc + it->size)) {
            it->target = sanitized.target;
        }
        return;
    }
    vec.insert(it, sanitized);
    ++totalIndexedBranches;
}

void
BtbPredecoder::lookupTraceLine(Addr lineBase,
                               std::vector<BranchInfo> &out) const
{
    out.clear();
    auto it = traceLineBranches.find(lineBase & kLineMask);
    if (it == traceLineBranches.end()) {
        return;
    }
    for (const auto &br : it->second) {
        // A conditional branch whose taken target was never resolved in trace
        // cannot provide a valid direct target.
        if (br.isDirect && br.isCond &&
            (br.target == 0 || br.target == br.pc + br.size)) {
            continue;
        }
        out.push_back(br);
    }
}

void
BtbPredecoder::lookupTraceShadowRegions(Addr lineBase, Addr entryStartPC,
                                        Addr exitEndPC, bool doHead,
                                        bool doTail,
                                        std::vector<BranchInfo> &out) const
{
    out.clear();
    lineBase &= kLineMask;
    const Addr lineEnd = lineBase + kLineSize;
    auto it = traceLineBranches.find(lineBase);
    if (it == traceLineBranches.end()) {
        return;
    }
    for (const auto &br : it->second) {
        if (br.isDirect && br.isCond &&
            (br.target == 0 || br.target == br.pc + br.size)) {
            continue;
        }
        const bool inHead = doHead && entryStartPC > lineBase &&
                            br.pc >= lineBase && br.pc < entryStartPC;
        const bool inTail = doTail && exitEndPC < lineEnd &&
                            br.pc >= exitEndPC && br.pc < lineEnd;
        if (inHead || inTail) {
            out.push_back(br);
        }
    }
}

#ifndef UNIT_TEST
size_t
BtbPredecoder::prescanTraceFile(const std::string &format,
                                const std::string &traceFile,
                                uint64_t addrBase, uint64_t addrSize,
                                const std::string &addrMapMode,
                                bool pageAlign, uint64_t maxInsts)
{
    tracePrescanComplete = false;
    if (traceFile.empty()) {
        return 0;
    }
    auto reader = o3::createTraceReader(
        format, traceFile, "btb_predecode_prescan",
        addrBase, addrSize, addrMapMode, pageAlign, nullptr);
    if (!reader || !reader->init()) {
        warn("BtbPredecoder: cannot prescan trace %s (format=%s)\n",
             traceFile, format);
        return 0;
    }

    uint64_t count = 0;
    bool reachedTraceEnd = reader->isEOF();
    while (!reader->isEOF() && (maxInsts == 0 || count < maxInsts)) {
        o3::TraceInstruction inst = reader->getNextInstruction();
        if (!inst.isValid()) {
            reachedTraceEnd = true;
            break;
        }
        ++count;
        if (!inst.getBranch()) {
            continue;
        }

        BranchInfo br;
        br.pc = inst.getPC();
        br.size = inst.getInstSizeBytes() ? inst.getInstSizeBytes() : 4;
        using IT = o3::TraceInstruction::InstType;
        switch (inst.getInstType()) {
          case IT::COND_BRANCH:
            br.isCond = true;
            br.isDirect = true;
            if (inst.getHasBranchTarget()) {
                br.target = inst.getBranchTarget();
            }
            break;
          case IT::UNCOND_DIRECT_BRANCH:
            br.isDirect = true;
            br.target = inst.getHasBranchTarget() ? inst.getBranchTarget() : 0;
            break;
          case IT::CALL_DIRECT:
            br.isDirect = true;
            br.isCall = true;
            br.target = inst.getHasBranchTarget() ? inst.getBranchTarget() : 0;
            break;
          case IT::UNCOND_INDIRECT_BRANCH:
            br.isIndirect = true;
            br.target = 0;
            break;
          case IT::CALL_INDIRECT:
            br.isIndirect = true;
            br.isCall = true;
            br.target = 0;
            break;
          case IT::RETURN:
            br.isIndirect = true;
            br.isReturn = true;
            br.target = 0;
            break;
          default:
            continue;
        }
        recordTraceBranch(br);
    }
    tracePrescanComplete = reachedTraceEnd || reader->isEOF();

    inform("BtbPredecoder: prescanned %lu trace instructions from %s, "
           "indexed %lu static branches across %lu 64B lines\n",
           static_cast<unsigned long>(count), traceFile,
           static_cast<unsigned long>(totalIndexedBranches),
           static_cast<unsigned long>(traceLineBranches.size()));
    return totalIndexedBranches;
}
#endif

#ifdef UNIT_TEST
} // namespace test
#endif
} // namespace btb_pred
} // namespace branch_prediction
} // namespace gem5
