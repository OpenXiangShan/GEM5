/*
 * Copyright (c) 2012 Google
 * Copyright (c) The University of Virginia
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

#include "arch/riscv/decoder.hh"

#include "arch/riscv/insts/unknown.hh"
#include "arch/riscv/isa.hh"
#include "arch/riscv/types.hh"
#include "base/bitfield.hh"
#include "cpu/thread_context.hh"
#include "debug/Decode.hh"

namespace gem5
{

namespace RiscvISA
{

GenericISA::BasicDecodeCache<Decoder, ExtMachInst, 1> Decoder::defaultCache;

Decoder::Decoder(const RiscvDecoderParams &p)
    : InstDecoder(p, &machInst)
#if GEM5_ENABLE_MATRIX
    , isa(static_cast<const ISA *>(p.isa))
#endif
{
    reset();
}

// Return true for instructions that require a valid VTYPE to execute.
static bool
requiresVtype(ExtMachInst inst)
{
    switch (inst.opcode7) {
      case 0x57: // OP-V, except vector configuration
        return inst.funct3 != 7;
      case 0x07: // LOAD-FP
      case 0x27: { // STORE-FP
        // Vector widths share these opcodes with scalar floating point.
        // Only whole-register transfers ignore VTYPE.
        const bool whole_transfer = inst.mop == 0 && inst.lumop == 8;
        return (inst.width == 0 || inst.width >= 5) &&
               !whole_transfer;
      }
      default:
        return false;
    }
}

void Decoder::reset()
{
    machInst = 0;
    emi = 0;
    instDone = false;
    outOfBytes = true;
}

void
Decoder::syncFromTC(const ThreadContext &tc)
{
    setVtype(tc.readMiscRegNoEffect(MISCREG_VTYPE));
}

void
Decoder::moreBytes(const PCStateBase &pc, Addr fetchPC)
{
    // Get the instruction from machInst buffer
    auto inst = letoh(machInst);

    DPRINTF(Decode, "Requesting bytes 0x%08x from address %#x\n", inst,
        fetchPC);

    // O3 supplies a complete instruction at its PC. Simple CPUs supply
    // aligned words and advance fetchOffset when decode() needs more.
    if (fetchPC != pc.instAddr()) {
        if (fetchPC + 2 == pc.instAddr()) {
            inst >>= 16;
            if (!compressed(inst)) {
                emi.instBits = inst;
                instDone = false;
                outOfBytes = true;
                return;
            }
        } else {
            assert(fetchPC == pc.instAddr() + 2);
            inst = (inst << 16) | emi.instBits;
        }
    }
    emi.instBits = inst;

    // For compressed instruction, we only need the lower 16 bits
    if (compressed(inst)) {
        constexpr size_t mid_bit = sizeof(machInst) * 4 - 1; // 15 for 32-bit machInst
        emi.instBits = bits(inst, mid_bit, 0);
    }

    // For any instruction (compressed or not), we've received enough data
    instDone = true;

    // For 32-bit instructions, we still need all 4 bytes
    // For 16-bit instructions, we already have enough bytes
    outOfBytes = !compressed(emi); // not used !!!
}

StaticInstPtr
Decoder::decode(ExtMachInst mach_inst, Addr addr)
{
    DPRINTF(Decode, "Decoding instruction 0x%08x at address %#x\n",
            mach_inst.instBits, addr);

    StaticInstPtr si = defaultCache.decode(this, mach_inst, addr);

    DPRINTF(Decode, "Decode: Decoded %s instruction: %#x\n",
            si->getName(), mach_inst);
    return si;
}

StaticInstPtr
Decoder::decode(PCStateBase &_next_pc)
{
    if (!instDone)
        return nullptr;
    instDone = false;

    auto &next_pc = _next_pc.as<PCState>();

    if (compressed(emi)) {
        next_pc.npc(next_pc.instAddr() + sizeof(machInst) / 2);
        next_pc.compressed(true);
    } else {
        next_pc.npc(next_pc.instAddr() + sizeof(machInst));
        next_pc.compressed(false);
    }

#if GEM5_ENABLE_MATRIX
    // Include the ISA capability in the shared decode-cache key.
    emi.matrixEnabled = isa && isa->isMatrixEnabled();
#endif
    emi.vtype8 = machVtype.vtype8;
    emi.vill = machVtype.vill;
    if (emi.vill && requiresVtype(emi))
        return new Unknown(emi.instBits);

    StaticInstPtr inst = decode(emi, next_pc.instAddr());
    if (inst->isVectorConfig()) {
        auto vset = static_cast<VConfOp*>(inst.get());
        // A register-sourced VTYPE reaches fetch on the commit redirect.
        if (vset->vtypeIsImm) {
            this->setVtype(vset->earlyVtype);
        }
    }

    return inst;
}

void
Decoder::setPCStateWithInstDesc(const bool &compressed, PCStateBase &_next_pc)
{
    auto &next_pc = _next_pc.as<PCState>();
    if (compressed) {
        next_pc.npc(next_pc.instAddr() + sizeof(machInst) / 2);
        next_pc.compressed(true);
    } else {
        next_pc.npc(next_pc.instAddr() + sizeof(machInst));
        next_pc.compressed(false);
    }
}

void
Decoder::setVtype(VTYPE vtype) {
    this->machVtype = vtype;
}

} // namespace RiscvISA
} // namespace gem5
