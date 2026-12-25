/*
 * Copyright (c) 2026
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

#ifndef __CPU_O3_TRACE_TRACE_STATIC_INST_HH__
#define __CPU_O3_TRACE_TRACE_STATIC_INST_HH__

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

#include "arch/riscv/insts/static_inst.hh"
#include "arch/riscv/types.hh"
#include "cpu/o3/trace/TraceInstruction.hh"
#include "cpu/o3/trace/TraceRegMap.hh"

namespace gem5
{
namespace o3
{

/**
 * Compact signature identifying a TraceStaticInst instance for caching.
 * Two trace records with the same InstType, byte length, memory access width,
 * and mapped source/destination register sets share one StaticInstPtr.
 */
struct TraceStaticInstKey
{
    uint8_t instType = 0;
    uint8_t instSizeBytes = 4;
    uint8_t memAccessBytes = 0;
    uint8_t numSrc = 0;
    uint8_t numDst = 0;
    uint8_t storeAddrSrcs = 0;
    std::array<uint8_t, TraceInstruction::MAX_SRC_REGS> srcRegs{};
    std::array<uint8_t, TraceInstruction::MAX_DST_REGS> dstRegs{};

    bool operator==(const TraceStaticInstKey &o) const
    {
        return instType == o.instType &&
               instSizeBytes == o.instSizeBytes &&
               memAccessBytes == o.memAccessBytes &&
               numSrc == o.numSrc &&
               numDst == o.numDst &&
               storeAddrSrcs == o.storeAddrSrcs &&
               srcRegs == o.srcRegs &&
               dstRegs == o.dstRegs;
    }
};

struct TraceStaticInstKeyHash
{
    size_t operator()(const TraceStaticInstKey &k) const noexcept
    {
        uint64_t h = 14695981039346656037ULL;
        auto mix = [&](uint8_t b) {
            h ^= static_cast<uint64_t>(b);
            h *= 1099511628211ULL;
        };
        mix(k.instType);
        mix(k.instSizeBytes);
        mix(k.memAccessBytes);
        mix(k.numSrc);
        mix(k.numDst);
        mix(k.storeAddrSrcs);
        for (uint8_t i = 0; i < k.numSrc; ++i) {
            mix(k.srcRegs[i]);
        }
        for (uint8_t i = 0; i < k.numDst; ++i) {
            mix(k.dstRegs[i]);
        }
        return static_cast<size_t>(h);
    }
};

/**
 * Dedicated StaticInst subclass for metadata-only traces (ChampSim, CBP2025,
 * and RVC/synthetic fallbacks). Bypasses the 32-bit RISC-V MachInst encoding
 * bottleneck so O3CPU directly sees:
 *   - All source (up to 6) and destination (up to 4) register dependencies,
 *     including AArch64/x86 FP/SIMD regs (32..63) and displaced GPRs (64..96)
 *     without x0 drops or fake x1/x5 RAS link side effects.
 *   - Exact memory access width (1..VLENB bytes, default 8B when absent) with
 *     unmasked byte-level virtual addresses.
 *   - Exact instruction byte length (including variable-length 1..15B x86).
 */
class TraceStaticInst : public RiscvISA::RiscvStaticInst
{
  private:
    RegId srcRegIdxArr[TraceInstruction::MAX_SRC_REGS];
    RegId destRegIdxArr[TraceInstruction::MAX_DST_REGS];

    TraceInstruction::InstType traceInstType;
    uint8_t instSizeBytes;
    uint8_t memAccessBytes;
    uint8_t storeAddrSrcs;

  public:
    static constexpr uint8_t DEFAULT_MEM_ACCESS_BYTES = 8;
    static constexpr uint8_t MAX_MEM_ACCESS_BYTES =
        static_cast<uint8_t>(RiscvISA::VLENB);

    static TraceStaticInstKey buildKey(const TraceInstruction &traceInstr);

    explicit TraceStaticInst(const TraceStaticInstKey &key);

    uint8_t getInstSizeBytes() const { return instSizeBytes; }
    uint8_t getMemAccessBytes() const { return memAccessBytes; }
    uint8_t splitStoreAddrSrcCount() const override { return storeAddrSrcs; }
    uint8_t splitStoreDataBytes() const override
    {
        return memAccessBytes ? memAccessBytes : DEFAULT_MEM_ACCESS_BYTES;
    }

    Fault execute(ExecContext *xc,
                  Trace::InstRecord *traceData) const override;
    Fault initiateAcc(ExecContext *xc,
                      Trace::InstRecord *traceData) const override;
    Fault completeAcc(PacketPtr pkt, ExecContext *xc,
                      Trace::InstRecord *traceData) const override;

    std::unique_ptr<PCStateBase> branchTarget(
        const PCStateBase &pc) const override;
    std::unique_ptr<PCStateBase> branchTarget(
        ::gem5::ThreadContext *tc) const override;

    bool supportsLldp() const override { return false; }

    std::string generateDisassembly(
        Addr pc, const loader::SymbolTable *symtab) const override;
};

/**
 * Bounded signature cache of TraceStaticInst objects owned by TraceFetch.
 */
class TraceStaticInstCache
{
  private:
    static constexpr size_t MAX_ENTRIES = 65536;
    std::unordered_map<TraceStaticInstKey, StaticInstPtr,
                       TraceStaticInstKeyHash> cache;

  public:
    StaticInstPtr getOrCreate(const TraceInstruction &traceInstr);
    void clear() { cache.clear(); }
    size_t size() const { return cache.size(); }
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_TRACE_TRACE_STATIC_INST_HH__
