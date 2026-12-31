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

#include "cpu/o3/trace/TraceStaticInst.hh"

#include <algorithm>
#include <cstring>
#include <sstream>
#include <vector>

#include "arch/riscv/regs/misc.hh"
#include "arch/riscv/regs/vector.hh"
#include "base/cprintf.hh"
#include "cpu/exec_context.hh"
#include "mem/request.hh"

namespace gem5
{
namespace o3
{

namespace
{

const char *
mnemonicForTraceType(TraceInstruction::InstType t)
{
    switch (t) {
      case TraceInstruction::InstType::ALU: return "trace_alu";
      case TraceInstruction::InstType::SLOW_ALU: return "trace_mul";
      case TraceInstruction::InstType::FP: return "trace_fp";
      case TraceInstruction::InstType::LOAD: return "trace_ld";
      case TraceInstruction::InstType::STORE: return "trace_st";
      case TraceInstruction::InstType::COND_BRANCH: return "trace_br";
      case TraceInstruction::InstType::UNCOND_DIRECT_BRANCH: return "trace_j";
      case TraceInstruction::InstType::UNCOND_INDIRECT_BRANCH: return "trace_jr";
      case TraceInstruction::InstType::CALL_DIRECT: return "trace_call";
      case TraceInstruction::InstType::CALL_INDIRECT: return "trace_icall";
      case TraceInstruction::InstType::RETURN: return "trace_ret";
      default: return "trace_op";
    }
}

OpClass
opClassForKey(const TraceStaticInstKey &key)
{
    const auto t = static_cast<TraceInstruction::InstType>(key.instType);
    bool has_fp_dst = false;
    for (uint8_t i = 0; i < key.numDst; ++i) {
        if (TraceRegMap::unpackMappedReg(key.dstRegs[i]).is(FloatRegClass)) {
            has_fp_dst = true;
            break;
        }
    }
    bool has_fp_src = false;
    for (uint8_t i = 0; i < key.numSrc; ++i) {
        if (TraceRegMap::unpackMappedReg(key.srcRegs[i]).is(FloatRegClass)) {
            has_fp_src = true;
            break;
        }
    }

    switch (t) {
      case TraceInstruction::InstType::LOAD:
        return has_fp_dst ? FloatMemReadOp : MemReadOp;
      case TraceInstruction::InstType::STORE:
        return has_fp_src ? FloatMemWriteOp : MemWriteOp;
      case TraceInstruction::InstType::COND_BRANCH:
        return IntBrOp;
      case TraceInstruction::InstType::UNCOND_DIRECT_BRANCH:
      case TraceInstruction::InstType::UNCOND_INDIRECT_BRANCH:
      case TraceInstruction::InstType::CALL_DIRECT:
      case TraceInstruction::InstType::CALL_INDIRECT:
      case TraceInstruction::InstType::RETURN:
        return IntJpOp;
      case TraceInstruction::InstType::FP:
        return FloatAddOp;
      case TraceInstruction::InstType::SLOW_ALU:
        return IntMultOp;
      case TraceInstruction::InstType::ALU:
      default:
        return IntAluOp;
    }
}

uint8_t
clampMemBytes(uint32_t raw_size)
{
    if (raw_size == 0) {
        return TraceStaticInst::DEFAULT_MEM_ACCESS_BYTES;
    }
    return static_cast<uint8_t>(std::min<uint32_t>(
        std::max<uint32_t>(raw_size, 1u),
        TraceStaticInst::MAX_MEM_ACCESS_BYTES));
}

} // anonymous namespace

TraceStaticInstKey
TraceStaticInst::buildKey(const TraceInstruction &traceInstr)
{
    TraceStaticInstKey key;
    key.instType = static_cast<uint8_t>(traceInstr.getInstType());
    key.instSizeBytes =
        traceInstr.getInstSizeBytes() ? traceInstr.getInstSizeBytes() : 4;

    if (traceInstr.getLoad() || traceInstr.getStore()) {
        const uint32_t raw_sz = traceInstr.getMemSizes().empty()
            ? 0u
            : traceInstr.getMemSizes()[0];
        key.memAccessBytes = clampMemBytes(raw_sz);
    } else {
        key.memAccessBytes = 0;
    }

    const auto abi = traceInstr.getRegAbi();
    const bool use_raw = traceInstr.hasRawRegs();

    auto appendSrc = [&](uint8_t raw_reg) {
        if (key.numSrc >= TraceInstruction::MAX_SRC_REGS) {
            return;
        }
        auto mapped = TraceRegMap::mapRawReg(abi, raw_reg);
        if (!mapped.has_value()) {
            return;
        }
        key.srcRegs[key.numSrc++] = TraceRegMap::packMappedReg(*mapped);
    };

    auto appendDst = [&](uint8_t raw_reg) {
        if (key.numDst >= TraceInstruction::MAX_DST_REGS) {
            return;
        }
        auto mapped = TraceRegMap::mapRawReg(abi, raw_reg);
        if (!mapped.has_value()) {
            return;
        }
        const uint8_t packed = TraceRegMap::packMappedReg(*mapped);
        // Deduplicate identical destination registers so rename allocates at
        // most one physical register per architectural destination.
        for (uint8_t i = 0; i < key.numDst; ++i) {
            if (key.dstRegs[i] == packed) {
                return;
            }
        }
        key.dstRegs[key.numDst++] = packed;
    };

    uint8_t mapped_addr_srcs = 0;
    if (use_raw) {
        const auto &raw_srcs = traceInstr.getRawSrcRegs();
        const uint8_t raw_addr_count = std::min<uint8_t>(
            traceInstr.getStoreAddrSrcCount(), raw_srcs.size());
        for (uint8_t i = 0; i < raw_srcs.size(); ++i) {
            const uint8_t before = key.numSrc;
            appendSrc(raw_srcs[i]);
            if (i < raw_addr_count && key.numSrc != before)
                ++mapped_addr_srcs;
        }
        if (traceInstr.getStore() && mapped_addr_srcs >= 1 &&
            key.numSrc > mapped_addr_srcs &&
            key.numSrc - mapped_addr_srcs <= TraceInstruction::MAX_SRC_REGS) {
            key.storeAddrSrcs = mapped_addr_srcs;
        }
        for (const uint8_t r : traceInstr.getRawDstRegs()) {
            appendDst(r);
        }
    } else {
        // Fallback if a test/caller populated only legacy normalized regs.
        const auto &srcs = traceInstr.getSrcRegs();
        const uint8_t raw_addr_count = std::min<uint8_t>(
            traceInstr.getStoreAddrSrcCount(), srcs.size());
        for (uint8_t i = 0; i < srcs.size(); ++i) {
            const uint8_t r = srcs[i];
            if (key.numSrc < TraceInstruction::MAX_SRC_REGS && r != 0 &&
                r < 32) {
                key.srcRegs[key.numSrc++] =
                    TraceRegMap::packMappedReg(RegId(IntRegClass, r));
                if (i < raw_addr_count) {
                    ++mapped_addr_srcs;
                }
            }
        }
        if (traceInstr.getStore() && mapped_addr_srcs >= 1 &&
            key.numSrc > mapped_addr_srcs &&
            key.numSrc - mapped_addr_srcs <= TraceInstruction::MAX_SRC_REGS) {
            key.storeAddrSrcs = mapped_addr_srcs;
        }
        for (const uint8_t r : traceInstr.getDstRegs()) {
            if (key.numDst < TraceInstruction::MAX_DST_REGS && r != 0 && r < 32) {
                const uint8_t packed =
                    TraceRegMap::packMappedReg(RegId(IntRegClass, r));
                bool dup = false;
                for (uint8_t i = 0; i < key.numDst; ++i) {
                    if (key.dstRegs[i] == packed) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    key.dstRegs[key.numDst++] = packed;
                }
            }
        }
    }

    return key;
}

TraceStaticInst::TraceStaticInst(const TraceStaticInstKey &key)
    : RiscvISA::RiscvStaticInst(
          mnemonicForTraceType(
              static_cast<TraceInstruction::InstType>(key.instType)),
          0,
          opClassForKey(key)),
      traceInstType(static_cast<TraceInstruction::InstType>(key.instType)),
      instSizeBytes(key.instSizeBytes ? key.instSizeBytes : 4),
      memAccessBytes(key.memAccessBytes),
      storeAddrSrcs(key.storeAddrSrcs)
{
    setRegIdxArrays(
        reinterpret_cast<RegIdArrayPtr>(&TraceStaticInst::srcRegIdxArr),
        reinterpret_cast<RegIdArrayPtr>(&TraceStaticInst::destRegIdxArr));

    for (uint8_t i = 0; i < key.numSrc; ++i) {
        setSrcRegIdx(_numSrcRegs++, TraceRegMap::unpackMappedReg(key.srcRegs[i]));
    }
    for (uint8_t i = 0; i < key.numDst; ++i) {
        const RegId reg = TraceRegMap::unpackMappedReg(key.dstRegs[i]);
        setDestRegIdx(_numDestRegs++, reg);
        _numTypedDestRegs[reg.classValue()]++;
    }

    switch (traceInstType) {
      case TraceInstruction::InstType::LOAD:
        flags[IsLoad] = true;
        flags[IsFloating] = opClass() == FloatMemReadOp;
        flags[IsInteger] = !flags[IsFloating];
        if (memAccessBytes == 1) flags[IsOper8] = true;
        else if (memAccessBytes == 2) flags[IsOper16] = true;
        else if (memAccessBytes == 4) flags[IsOper32] = true;
        else flags[IsOper64] = true;
        break;
      case TraceInstruction::InstType::STORE:
        flags[IsStore] = true;
        flags[IsFloating] = opClass() == FloatMemWriteOp;
        flags[IsInteger] = !flags[IsFloating];
        flags[IsSplitStoreAddr] =
            (storeAddrSrcs > 0 && storeAddrSrcs < _numSrcRegs);
        if (memAccessBytes == 1) flags[IsOper8] = true;
        else if (memAccessBytes == 2) flags[IsOper16] = true;
        else if (memAccessBytes == 4) flags[IsOper32] = true;
        else flags[IsOper64] = true;
        break;
      case TraceInstruction::InstType::COND_BRANCH:
        flags[IsInteger] = true;
        flags[IsControl] = true;
        flags[IsCondControl] = true;
        flags[IsDirectControl] = true;
        break;
      case TraceInstruction::InstType::UNCOND_DIRECT_BRANCH:
        flags[IsInteger] = true;
        flags[IsControl] = true;
        flags[IsUncondControl] = true;
        flags[IsDirectControl] = true;
        break;
      case TraceInstruction::InstType::CALL_DIRECT:
        flags[IsInteger] = true;
        flags[IsControl] = true;
        flags[IsUncondControl] = true;
        flags[IsDirectControl] = true;
        flags[IsCall] = true;
        break;
      case TraceInstruction::InstType::UNCOND_INDIRECT_BRANCH:
        flags[IsInteger] = true;
        flags[IsControl] = true;
        flags[IsUncondControl] = true;
        flags[IsIndirectControl] = true;
        break;
      case TraceInstruction::InstType::CALL_INDIRECT:
        flags[IsInteger] = true;
        flags[IsControl] = true;
        flags[IsUncondControl] = true;
        flags[IsIndirectControl] = true;
        flags[IsCall] = true;
        break;
      case TraceInstruction::InstType::RETURN:
        flags[IsInteger] = true;
        flags[IsControl] = true;
        flags[IsUncondControl] = true;
        flags[IsIndirectControl] = true;
        flags[IsReturn] = true;
        break;
      case TraceInstruction::InstType::FP:
        flags[IsFloating] = true;
        break;
      case TraceInstruction::InstType::SLOW_ALU:
      case TraceInstruction::InstType::ALU:
      default:
        flags[IsInteger] = true;
        break;
    }
}

Fault
TraceStaticInst::execute(ExecContext *xc, Trace::InstRecord *traceData) const
{
    uint64_t acc = 0;
    for (int i = 0; i < _numSrcRegs; ++i) {
        const RegId &src = srcRegIdx(i);
        if (src.is(VecRegClass)) {
            RiscvISA::VecRegContainer v;
            xc->getRegOperand(this, i, &v);
            acc ^= v.as<uint64_t>()[0];
        } else {
            acc ^= xc->getRegOperand(this, i);
        }
    }

    for (int i = 0; i < _numDestRegs; ++i) {
        const RegId &dst = destRegIdx(i);
        if (dst.is(VecRegClass)) {
            RiscvISA::VecRegContainer v;
            v.zero();
            v.as<uint64_t>()[0] = acc;
            xc->setRegOperand(this, i, &v);
        } else {
            xc->setRegOperand(this, i, acc);
        }
    }
    return NoFault;
}

Fault
TraceStaticInst::initiateAcc(ExecContext *xc,
                             Trace::InstRecord *traceData) const
{
    const unsigned sz =
        memAccessBytes ? memAccessBytes : DEFAULT_MEM_ACCESS_BYTES;
    std::vector<bool> byte_enable(sz, true);

    if (isLoad()) {
        // DynInst::initiateMemRead replaces addr with the trace-recorded VA.
        return xc->initiateMemRead(0, sz, Request::Flags(0), byte_enable);
    }

    if (isStore()) {
        std::array<uint8_t, RiscvISA::VLENB> store_buf{};
        if (_numSrcRegs > 0) {
            const RegId &src0 = srcRegIdx(0);
            if (src0.is(VecRegClass)) {
                RiscvISA::VecRegContainer v;
                xc->getRegOperand(this, 0, &v);
                std::memcpy(store_buf.data(), v.as<uint8_t>(),
                            std::min<size_t>(sz, RiscvISA::VLENB));
            } else {
                const uint64_t v = xc->getRegOperand(this, 0);
                std::memcpy(store_buf.data(), &v,
                            std::min<size_t>(sz, sizeof(v)));
            }
        }
        // DynInst::writeMem replaces addr with the trace-recorded VA.
        return xc->writeMem(store_buf.data(), sz, 0, Request::Flags(0),
                            nullptr, byte_enable);
    }

    return NoFault;
}

Fault
TraceStaticInst::completeAcc(PacketPtr pkt, ExecContext *xc,
                             Trace::InstRecord *traceData) const
{
    if (!isLoad() || _numDestRegs == 0) {
        return NoFault;
    }

    uint64_t scalar_val = 0;
    RiscvISA::VecRegContainer vec_val;
    vec_val.zero();
    if (pkt && pkt->getSize() > 0) {
        const uint8_t *raw = pkt->getConstPtr<uint8_t>();
        std::memcpy(&scalar_val, raw,
                    std::min<size_t>(pkt->getSize(), sizeof(scalar_val)));
        std::memcpy(vec_val.as<uint8_t>(), raw,
                    std::min<size_t>(pkt->getSize(), RiscvISA::VLENB));

        // Defer dirtying FS without changing fflags, as in mem.isa.
        if (isFloating()) {
            xc->setMiscReg(RiscvISA::MISCREG_FFLAGS_EXE, 0);
        }
    }

    for (int i = 0; i < _numDestRegs; ++i) {
        const RegId &dst = destRegIdx(i);
        if (dst.is(VecRegClass)) {
            xc->setRegOperand(this, i, &vec_val);
        } else {
            xc->setRegOperand(this, i, scalar_val);
        }
    }
    return NoFault;
}

std::unique_ptr<PCStateBase>
TraceStaticInst::branchTarget(const PCStateBase &pc) const
{
    auto target = std::make_unique<RiscvISA::PCState>(
        pc.instAddr() + instSizeBytes);
    return target;
}

std::unique_ptr<PCStateBase>
TraceStaticInst::branchTarget(::gem5::ThreadContext *tc) const
{
    return branchTarget(tc->pcState());
}

std::string
TraceStaticInst::generateDisassembly(
    Addr pc, const loader::SymbolTable *symtab) const
{
    std::ostringstream ss;
    ss << mnemonic;
    if (memAccessBytes > 0) {
        ss << "." << static_cast<unsigned>(memAccessBytes) << "B";
    }
    auto fmtReg = [](const RegId &r) -> std::string {
        if (r.is(IntRegClass)) {
            return csprintf("x%u", r.index());
        }
        if (r.is(FloatRegClass)) {
            return csprintf("f%u", r.index());
        }
        if (r.is(VecRegClass)) {
            return csprintf("v%u", r.index());
        }
        return csprintf("r%u", r.index());
    };
    if (_numDestRegs > 0) {
        ss << " ";
        for (int i = 0; i < _numDestRegs; ++i) {
            if (i > 0) ss << ",";
            ss << fmtReg(destRegIdx(i));
        }
    }
    if (_numSrcRegs > 0) {
        ss << (_numDestRegs > 0 ? " <- " : " ");
        for (int i = 0; i < _numSrcRegs; ++i) {
            if (i > 0) ss << ",";
            ss << fmtReg(srcRegIdx(i));
        }
    }
    return ss.str();
}

StaticInstPtr
TraceStaticInstCache::getOrCreate(const TraceInstruction &traceInstr)
{
    const TraceStaticInstKey key = TraceStaticInst::buildKey(traceInstr);
    auto it = cache.find(key);
    if (it != cache.end()) {
        return it->second;
    }
    if (cache.size() >= MAX_ENTRIES) {
        cache.clear();
    }
    StaticInstPtr inst(new TraceStaticInst(key));
    cache.emplace(key, inst);
    return inst;
}

} // namespace o3
} // namespace gem5
