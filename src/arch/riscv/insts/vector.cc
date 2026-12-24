/*
 * Copyright (c) 2022 PLCT Lab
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

#include "arch/riscv/insts/vector.hh"

#include <sstream>
#include <string>

#include "arch/riscv/decoder.hh"
#include "arch/riscv/insts/static_inst.hh"
#include "arch/riscv/utility.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/static_inst.hh"

namespace gem5
{

namespace RiscvISA
{

RegVal
readVectorLength(ExecContext *xc, const StaticInst *inst, int src)
{
    if (dynamic_cast<o3::DynInst *>(xc))
        return xc->getRegOperand(inst, src);
    return xc->readMiscReg(MISCREG_VL);
}

RegVal
readVectorStart(ExecContext *xc)
{
    const RegVal vstart = xc->readMiscReg(MISCREG_VSTART);
    if (vstart == 0)
        return 0;

    // Vector configuration instructions clear vstart at commit. Their
    // consumers can execute while an older instruction delays retirement.
    if (auto *inst = dynamic_cast<o3::DynInst *>(xc)) {
        const auto begin = inst->cpu->instList.begin();
        for (auto it = inst->getInstListIt(); it != begin;) {
            const auto &older = *--it;
            if (older->threadNumber == inst->threadNumber &&
                !older->isSquashed() && older->staticInst->isVectorConfig()) {
                return 0;
            }
        }
    }
    return vstart;
}

VTYPE
VConfOp::decodedVtype() const
{
    VTYPE vtype = 0;
    vtype.vtype8 = machInst.vtype8;
    vtype.vill = machInst.vill;
    return vtype;
}

constexpr RegVal IllegalVtype = 1ULL << (XLEN - 1);

VTYPE
VConfOp::legalizeVtype(VTYPE requested)
{
    const float lmul = getVflmul(requested.vlmul);
    if ((requested >> 8) != 0 || requested.vsew > 3 ||
        lmul < 0.125f || getSew(requested.vsew) > std::min(lmul, 1.0f) * ELEN) {
        return IllegalVtype;
    }
    return requested;
}

VTYPE
VConfOp::vtypeForKeepVl(VTYPE old_vtype, VTYPE requested)
{
    if (old_vtype.vill || vtype_VLMAX(old_vtype) != vtype_VLMAX(requested))
        return IllegalVtype;
    return requested;
}

RegVal
VConfOp::setVectorConfig(ExecContext *xc, VTYPE vtype, RegVal avl) const
{
    auto *dyn_inst = dynamic_cast<o3::DynInst *>(xc);
    if (vlsrcIdx >= 0) {
        // O3 carries the preceding speculative VTYPE with the instruction.
        const VTYPE old_vtype = dyn_inst ?
            decodedVtype() : VTYPE(xc->readMiscReg(MISCREG_VTYPE));
        vtype = vtypeForKeepVl(old_vtype, vtype);
    }

    xc->setMiscReg(MISCREG_VSTART, 0);
    xc->setMiscReg(MISCREG_VTYPE, vtype);
    RegVal vl = 0;
    if (vlDestIdx >= 0) {
        if (vlsrcIdx >= 0 && !vtype.vill) {
            // The keep-VL form forwards the old length without clamping it.
            vl = readVectorLength(xc, this, vlsrcIdx);
        } else if (!vtype.vill) {
            const uint32_t vlen = xc->readMiscReg(MISCREG_VLENB) * 8;
            vl = std::min<RegVal>(avl, getVlmax(vtype, vlen));
        }
        xc->setMiscReg(MISCREG_VL, vl);
        if (dyn_inst)
            dyn_inst->setRegOperand(this, vlDestIdx, vl);
    }
    if (dyn_inst) {
        dyn_inst->setRegOperand(this, numDestRegs() - 1, vtype);
    } else if (!vtypeIsImm) {
        // The register-sourced VTYPE first becomes available at execution.
        xc->tcBase()->getDecoderPtr()->as<Decoder>().setVtype(vtype);
    }
    return vl;
}

std::string
VConfOp::generateDisassembly(Addr pc, const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(destRegIdx(0)) << ", ";
    if (bit31 && bit30 == 0) {
        ss << registerName(srcRegIdx(0)) << ", " << registerName(srcRegIdx(1));
    } else if (bit31 && bit30) {
        ss << uimm << ", " << generateZimmDisassembly();
    } else {
        ss << registerName(srcRegIdx(0)) << ", " << generateZimmDisassembly();
    }
    return ss.str();
}

std::string
VConfOp::generateZimmDisassembly() const
{
    std::stringstream s;

    // VSETIVLI uses ZIMM10 and VSETVLI uses ZIMM11
    uint64_t zimm = (bit31 && bit30) ? zimm10 : zimm11;

    if (earlyVtype.vill) {
        s << csprintf("%#x", zimm);
        return s.str();
    }
    bool frac_lmul = bits(zimm, 2);
    int sew = 1 << (bits(zimm, 5, 3) + 3);
    int lmul = bits(zimm, 1, 0);
    auto vta = bits(zimm, 6) == 1 ? "ta" : "tu";
    auto vma = bits(zimm, 7) == 1 ? "ma" : "mu";
    s << "e" << sew;
    if (frac_lmul) {
        std::string lmul_str = "";
        switch(lmul){
        case 3:
            lmul_str = "f2";
            break;
        case 2:
            lmul_str = "f4";
            break;
        case 1:
            lmul_str = "f8";
            break;
        default:
            panic("Unsupport fractional LMUL");
        }
        s << ", m" << lmul_str;
    } else {
        s << ", m" << (1 << lmul);
    }
    s << ", " << vta << ", " << vma;
    return s.str();
}

std::string
VectorNonSplitInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(destRegIdx(0)) << ", "
        << registerName(srcRegIdx(1));
    if (machInst.vm == 0) ss << ", v0.t";
    return ss.str();
}

std::string VectorArithMicroInst::generateDisassembly(Addr pc,
        const Loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(destRegIdx(0)) << ", ";
    if (machInst.funct3 == 0x3) {
        // OPIVI
      ss  << registerName(srcRegIdx(0)) << ", " << machInst.vecimm;
    } else {
      ss  << registerName(srcRegIdx(1)) << ", " << registerName(srcRegIdx(0));
    }
    if (machInst.vm == 0) ss << ", v0.t";
    return ss.str();
}

std::string VectorArithMacroInst::generateDisassembly(Addr pc,
        const Loader::SymbolTable *symtab) const
{
    // Only the micro-ops have dependency arrays. Use the encoded operands
    // for the architectural instruction.
    const unsigned funct3 = machInst.funct3;
    const unsigned funct6 = machInst.vfunct6;
    const bool opi = funct3 == 0 || funct3 == 3 || funct3 == 4;
    const bool opf = funct3 == 1 || funct3 == 5;
    const bool opm = funct3 == 2 || funct3 == 6;
    const bool mergeOrMove = funct6 == 0x17 && (opi || funct3 == 5);
    const bool move = mergeOrMove && machInst.vm;
    // Destructive multiply-adds spell the multiplicand before vs2.
    // Integer encodings in 0x28..0x2f use only the odd funct6 values.
    const bool multiplyAdd = ((opf || (opm && (funct6 & 1))) &&
                              funct6 >= 0x28 && funct6 <= 0x2f) ||
                             ((opf || opm) && funct6 >= 0x3c);

    std::stringstream ss;
    ss << mnemonic << ' ' << VecRegNames[machInst.vd] << ", ";
    if (!move && !multiplyAdd)
        ss << VecRegNames[machInst.vs2] << ", ";
    switch (funct3) {
      case 0x3: // OPIVI
        // Gather, slide, shift and narrowing clip take an unsigned uimm5.
        if (funct6 == 0x0c || funct6 == 0x0e || funct6 == 0x0f ||
            funct6 == 0x25 || (funct6 >= 0x28 && funct6 <= 0x2f)) {
            ss << machInst.vecimm;
        } else {
            ss << static_cast<int64_t>(sext<5>(machInst.vecimm));
        }
        break;
      case 0x4: // OPIVX
      case 0x6: // OPMVX
        ss << int_reg::RegNames[machInst.rs1];
        break;
      case 0x5: // OPFVF
        ss << float_reg::RegNames[machInst.rs1];
        break;
      default: // OPIVV, OPFVV, OPMVV
        ss << VecRegNames[machInst.vs1];
        break;
    }
    if (multiplyAdd)
        ss << ", " << VecRegNames[machInst.vs2];
    if (!machInst.vm) {
        // Merge and add/subtract with carry consume v0 as an operand.
        const bool carry = opi && funct6 >= 0x10 && funct6 <= 0x13;
        ss << (mergeOrMove || carry ? ", v0" : ", v0.t");
    }
    return ss.str();
}

std::string VectorVMUNARY0MicroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(destRegIdx(0));
    if (machInst.vm == 0) ss << ", v0.t";
    return ss.str();
}

std::string VectorVMUNARY0MacroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << VecRegNames[machInst.vd];
    if (machInst.vm == 0) ss << ", v0.t";
    return ss.str();
}

std::string VectorSlideMicroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(destRegIdx(0)) <<  ", ";
    if (machInst.funct3 == 0x3) {
      ss  << registerName(srcRegIdx(0)) << "|" << registerName(srcRegIdx(1)) << ", " << machInst.vecimm;
    } else {
      ss  << registerName(srcRegIdx(1)) << "|" << registerName(srcRegIdx(2)) << ", " << registerName(srcRegIdx(0));
    }
    if (machInst.vm == 0) ss << ", v0.t";
    return ss.str();
}

std::string VleMicroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(destRegIdx(0)) << ", "
       << vmi.offset << '(' << registerName(srcRegIdx(0)) << ')' << ", "
       << registerName(srcRegIdx(1));
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VleffMicroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(destRegIdx(0)) << ", "
       << VLENB * microIdx << '(' << registerName(srcRegIdx(0)) << ')' << ", "
       << registerName(srcRegIdx(1));
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VlWholeMicroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(destRegIdx(0)) << ", "
       << VLENB * microIdx << '(' << registerName(srcRegIdx(0)) << ')';
    return ss.str();
}

std::string VseMicroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(srcRegIdx(1)) << ", "
       << vmi.offset  << '(' << registerName(srcRegIdx(0)) << ')';
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VsWholeMicroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(srcRegIdx(1)) << ", "
       << VLENB * microIdx << '(' << registerName(srcRegIdx(0)) << ')';
    return ss.str();
}

std::string VleMacroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << VecRegNames[machInst.vd] << ", " <<
        '(' << int_reg::RegNames[machInst.rs1] << ')';
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VlWholeMacroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << VecRegNames[machInst.vd] << ", " <<
        '(' << int_reg::RegNames[machInst.rs1] << ')';
    return ss.str();
}

std::string VseMacroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << VecRegNames[machInst.vs3] << ", " <<
        '(' << int_reg::RegNames[machInst.rs1] << ')';
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VsWholeMacroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << VecRegNames[machInst.vs3] << ", " <<
        '(' << int_reg::RegNames[machInst.rs1] << ')';
    return ss.str();
}

std::string VlStrideMacroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << VecRegNames[machInst.vd] << ", " <<
        '(' << int_reg::RegNames[machInst.rs1] << ')' <<
        ", " << int_reg::RegNames[machInst.rs2];
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VlStrideMicroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(destRegIdx(0)) << ", " <<
        '(' << registerName(srcRegIdx(0)) << ')' <<
        ", "<< registerName(srcRegIdx(1));
    if (microIdx != 0 || machInst.vtype8.vma == 0 || machInst.vtype8.vta == 0)
        ss << ", " << registerName(srcRegIdx(2));
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VsStrideMacroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << VecRegNames[machInst.vs3] << ", " <<
        '(' << int_reg::RegNames[machInst.rs1] << ')' <<
        ", " << int_reg::RegNames[machInst.rs2];
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VsStrideMicroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(srcRegIdx(2)) << ", " <<
        '(' << registerName(srcRegIdx(0)) << ')' <<
        ", "<< registerName(srcRegIdx(1));
    if (microIdx != 0 || machInst.vtype8.vma == 0 || machInst.vtype8.vta == 0)
        ss << ", " << registerName(srcRegIdx(2));
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VlIndexMacroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << VecRegNames[machInst.vd] << ", "
        << '(' << int_reg::RegNames[machInst.rs1] << "),"
        << VecRegNames[machInst.vs2];
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VlIndexMicroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    uint32_t vdElemIdx = vmi.rs % (VLEN / getSew(machInst.vtype8.vsew));
    uint32_t vs2ElemIdx = vmi.rs % (VLEN / width_EEW(machInst.width));
    ss << mnemonic << ' '
        << registerName(destRegIdx(0)) << "[" << uint16_t(vdElemIdx) << "], "
        << '(' << registerName(srcRegIdx(0)) << "), "
        << registerName(srcRegIdx(1)) << "[" << uint16_t(vs2ElemIdx) << "]";
    if (microIdx != 0 || machInst.vtype8.vma == 0 || machInst.vtype8.vta == 0)
        ss << ", " << registerName(srcRegIdx(2));
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VsIndexMacroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << VecRegNames[machInst.vs3] << ", "
        << '(' << int_reg::RegNames[machInst.rs1] << "),"
        << VecRegNames[machInst.vs2];
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string VsIndexMicroInst::generateDisassembly(Addr pc,
        const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    uint32_t vs3ElemIdx = vmi.rs % (VLEN / getSew(machInst.vtype8.vsew));
    uint32_t vs2ElemIdx = vmi.rs % (VLEN / width_EEW(machInst.width));
    ss << mnemonic << ' '
        << registerName(srcRegIdx(2)) << "[" << uint16_t(vs3ElemIdx) << "], "
        << '(' << registerName(srcRegIdx(0)) << "), "
        << registerName(srcRegIdx(1)) << "[" << uint16_t(vs2ElemIdx) << "]";
    if (!machInst.vm) ss << ", v0.t";
    return ss.str();
}

std::string
VMvWholeMacroInst::generateDisassembly(Addr pc,
    const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << VecRegNames[machInst.vd] << ", " <<
        VecRegNames[machInst.vs2];
    return ss.str();
}

std::string
VMvWholeMicroInst::generateDisassembly(Addr pc,
    const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(destRegIdx(0)) << ", " <<
        registerName(srcRegIdx(1));
    return ss.str();
}

VleffEndMicroInst::VleffEndMicroInst(ExtMachInst extMachInst, uint8_t _numSrcs)
    : VectorMicroInst("VleffEnd", extMachInst,
    VectorIntegerArithOp, 0)
{
    setRegIdxArrays(
        reinterpret_cast<RegIdArrayPtr>(
            &std::remove_pointer_t<decltype(this)>::srcRegIdxArr),
        reinterpret_cast<RegIdArrayPtr>(
            &std::remove_pointer_t<decltype(this)>::destRegIdxArr));
    _numSrcRegs = 0;
    _numDestRegs = 0;
    for (uint8_t i = 0; i < _numSrcs; i++) {
        setSrcRegIdx(_numSrcRegs++, RegId(VecRegClass, VecTempReg0 + i));
    }
    setDestRegIdx(_numDestRegs++, VecRenamedVLReg);
    _numTypedDestRegs[RMiscRegClass]++;
    this->numSrcs = _numSrcs;

    flags[IsNonSpeculative] = true;
    flags[IsSerializeAfter] = true;
}

Fault
VleffEndMicroInst::execute(ExecContext* xc, Trace::InstRecord* traceData) const
{
    vreg_t cnt[8];
    for (uint8_t i = 0; i < this->numSrcs; i++) {
        xc->getRegOperand(this, i, cnt + i);
    }

    uint64_t new_vl = 0;
    for (uint8_t i = 0; i < this->numSrcs; i++) {
        new_vl += cnt[i].as<uint64_t>()[0];
    }
    // Publish the renamed value to O3 consumers and retain the CSR for commit.
    if (dynamic_cast<o3::DynInst *>(xc))
        xc->setRegOperand(this, 0, new_vl);
    xc->setMiscReg(MISCREG_VL, new_vl);

    if (traceData)
        traceData->setData(new_vl);
    return NoFault;
}

std::string
VleffEndMicroInst::generateDisassembly(Addr pc, const loader::SymbolTable *symtab) const
{
    return mnemonic;
}

} // namespace RiscvISA
} // namespace gem5
