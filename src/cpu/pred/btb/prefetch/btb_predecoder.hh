/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#ifndef __CPU_PRED_BTB_BTB_PREDECODER_HH__
#define __CPU_PRED_BTB_BTB_PREDECODER_HH__

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "base/types.hh"
#include "cpu/pred/btb/branch_outcome.hh"
#include "cpu/pred/btb/prefetch/btb_prefetch_types.hh"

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

class BtbPredecoder
{
  public:
    enum class TracePredecodeMode : uint8_t
    {
        StaticPreScan = 0,
        OnlineSeen = 1,
    };

    static constexpr Addr kLineSize = 64;
    static constexpr Addr kLineMask = ~(kLineSize - 1);

    BtbPredecoder() = default;

    void configureTraceMode(bool enabled, TracePredecodeMode mode)
    {
        traceMode = enabled;
        tracePredecodeMode = mode;
    }

    bool isTraceMode() const { return traceMode; }
    TracePredecodeMode getTracePredecodeMode() const
    {
        return tracePredecodeMode;
    }
    bool isTracePrescanComplete() const { return tracePrescanComplete; }
    void setTracePrescanComplete(bool v) { tracePrescanComplete = v; }

    static BranchInfo decodeRiscvInst(Addr pc, uint32_t instBits,
                                      uint8_t instSize);

    static uint8_t riscvInstSize(uint16_t lowParcel)
    {
        return ((lowParcel & 0x3) != 0x3) ? 2 : 4;
    }

    BtbPredecodeResult decodeLine(const BtbPredecodeRequest &req,
                                 bool rvcSync, const uint8_t *bytes,
                                 bool hasNext2Bytes, uint16_t next2Bytes);

    static void decodeRiscvLine(Addr lineBase, const uint8_t *bytes,
                               bool extraNext2BytesValid,
                               uint16_t extraNext2Bytes,
                               std::vector<BranchInfo> &out,
                               bool *missingTail = nullptr);

    static void decodeRiscvShadowRegions(
        Addr lineBase, const uint8_t *bytes, bool extraNext2BytesValid,
        uint16_t extraNext2Bytes, Addr entryStartPC, Addr exitEndPC,
        bool doHead, bool doTail, std::vector<BranchInfo> &out,
        bool *missingTail = nullptr);

    /** Decode using the cached phase and any explicit instruction anchor. */
    void decodeRiscvLineSynced(
        uint16_t fullAsid, uint32_t codeEpoch, Addr lineBase,
        const uint8_t *bytes, bool extraNext2BytesValid,
        uint16_t extraNext2Bytes, bool hasAnchor, Addr anchorPC,
        bool anchorIsControlTarget, std::vector<BranchInfo> &out,
        bool &fullyDecodedOut, bool &missingCrossLineTailOut);

    /** Exact-control-boundary Skia shadow region predecoder:
     *  - Head is scanned ONLY when `entryInThisLine && entryIsControlTarget`
     *    and `known0` is valid (and verifies the length chain reaches
     *    `entryStartPC`);
     *  - Handles cold `entryStartPC == lineBase` (`rawOff == 0`) properly so
     *    Tail is NOT skipped when a control transfer lands at line start;
     *  - Tail is scanned ONLY when `exitInThisLine` is true, starting at the
     *    exact byte after the taken exit instruction (`actualExitEndPC`)
     *    without skipping an aligned instruction at +2 or +66. */
    void decodeRiscvShadowRegionsSynced(
        uint16_t fullAsid, uint32_t codeEpoch, Addr lineBase,
        const uint8_t *bytes, bool extraNext2BytesValid,
        uint16_t extraNext2Bytes, bool entryInThisLine, Addr entryStartPC,
        bool entryIsControlTarget, bool exitInThisLine, Addr actualExitEndPC,
        bool doHead, bool doTail, std::vector<BranchInfo> &out,
        bool *missingTail = nullptr, bool *fullyDecoded = nullptr);

    void recordRvcLineEntryPhase(uint16_t fullAsid, Addr lineBase, bool skip0,
                                 uint32_t codeEpoch = 0);
    bool lookupRvcLineEntryPhase(uint16_t fullAsid, Addr lineBase,
                                 bool &skip0Out, uint32_t codeEpoch = 0) const;
    void clearRvcPhaseTable();

    /** Hardware-equivalent bytes for the 512-entry RVC phase table. */
    static constexpr uint64_t rvcPhaseTableHardwareBytes()
    {
        // 44 bits per entry: 1 valid, 16 ASID, 20 tag, 4 phase, 3 PLRU.
        return (512ULL * 44ULL + 7ULL) / 8ULL;
    }

#ifndef UNIT_TEST
    size_t prescanTraceFile(const std::string &format,
                            const std::string &traceFile,
                            uint64_t addrBase, uint64_t addrSize,
                            const std::string &addrMapMode, bool pageAlign,
                            uint64_t maxInsts);
#endif

    void recordTraceBranch(const BranchInfo &branch);
    void recordCommittedBranches(const std::vector<BranchOutcome> &branches);
    void lookupTraceLine(Addr lineBase, std::vector<BranchInfo> &out) const;
    void lookupTraceShadowRegions(Addr lineBase, Addr entryStartPC,
                                  Addr exitEndPC, bool doHead, bool doTail,
                                  std::vector<BranchInfo> &out) const;

    size_t numIndexedBranches() const { return totalIndexedBranches; }

  private:
    struct DecodedSlot
    {
        Addr pc;
        uint8_t size;
        BranchInfo branch;
    };

    struct RiscvScan
    {
        std::array<DecodedSlot, kLineSize / 2> slots;
        size_t count = 0;
        bool learned32 = false;
        bool nextSkip32 = false;
        bool learned64 = false;
        bool nextSkip64 = false;
        bool missingCrossLineTail = false;

        auto begin() const { return slots.begin(); }
        auto end() const { return slots.begin() + count; }
    };

    static RiscvScan scanRiscvSlots(
        Addr lineBase, const uint8_t *bytes, bool extraNext2BytesValid,
        uint16_t extraNext2Bytes, size_t startOff,
        size_t endOff = kLineSize);

    void learnRvcPhases(uint16_t fullAsid, uint32_t codeEpoch,
                        Addr lineBase, const RiscvScan &scan);

    bool traceMode = false;
    bool tracePrescanComplete = false;
    TracePredecodeMode tracePredecodeMode = TracePredecodeMode::StaticPreScan;
    std::unordered_map<Addr, std::vector<BranchInfo>> traceLineBranches;
    size_t totalIndexedBranches = 0;

    static constexpr size_t kPhaseSets = 64;
    static constexpr size_t kPhaseWays = 8; // 512 lines
    struct RvcLinePhaseEntry
    {
        bool valid = false;
        uint16_t fullAsid = 0;
        uint32_t codeEpoch = 0;
        Addr lineBase = 0;
        bool known0 = false;
        bool skip0 = false;
        bool known32 = false;
        bool skip32 = false;
        uint64_t lruTick = 0;
    };
    std::array<std::array<RvcLinePhaseEntry, kPhaseWays>, kPhaseSets>
        rvcPhaseTable{};
    uint64_t rvcPhaseClock = 0;

    const RvcLinePhaseEntry *findPhaseEntry(uint16_t fullAsid,
                                            uint32_t codeEpoch,
                                            Addr lineBase) const;
    RvcLinePhaseEntry &ensurePhaseEntry(uint16_t fullAsid,
                                        uint32_t codeEpoch,
                                        Addr lineBase);
    void recordRvcLineMidPhase(uint16_t fullAsid, uint32_t codeEpoch,
                               Addr lineBase, bool skip32);
};

#ifdef UNIT_TEST
} // namespace test
#endif

template <class Plugin, class Predecoder, class ClearStorage>
void
dispatchFalseBranchInvalidation(
    Plugin &plugin, Predecoder &predecoder, ThreadID tid, uint8_t hash,
    Addr pc, bool storage, const ClearStorage &clearStorage)
{
    if (storage) {
        clearStorage(tid, hash, pc);
        if (plugin.usesRvcPredecodeSync()) {
            predecoder.clearRvcPhaseTable();
        }
    }
    plugin.onInvalidateFalseBranch(tid, hash, pc);
}

} // namespace btb_pred
} // namespace branch_prediction
} // namespace gem5

#endif // __CPU_PRED_BTB_BTB_PREDECODER_HH__
