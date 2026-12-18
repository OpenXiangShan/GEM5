/*
 * Copyright (c) 2015 RISC-V Foundation
 * Copyright (c) 2017 The University of Virginia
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

#include "arch/riscv/insts/mem.hh"

#include <algorithm>
#include <array>
#include <cstring>
#include <sstream>
#include <string>

#include "arch/riscv/insts/static_inst.hh"
#include "arch/riscv/utility.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/inst_queue.hh"
#include "cpu/o3/lsq_unit.hh"
#include "cpu/static_inst.hh"

namespace gem5
{

namespace RiscvISA
{

std::string
Load::generateDisassembly(Addr pc, const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    ss << mnemonic << ' ' << registerName(destRegIdx(0)) << ", " <<
        offset << '(' << registerName(srcRegIdx(0)) << ')';
    return ss.str();
}

std::string
Store::generateDisassembly(Addr pc, const loader::SymbolTable *symtab) const
{
    std::stringstream ss;
    if (memAccessFlags & Request::CACHE_BLOCK_ZERO) {
        ss << mnemonic << " (" << registerName(srcRegIdx(0)) << ')';
        return ss.str();
    }
    ss << mnemonic << ' ' << registerName(srcRegIdx(1)) << ", " <<
        offset << '(' << registerName(srcRegIdx(0)) << ')';
    return ss.str();
}

Fault
StoreData::execute(ExecContext *xc, Trace::InstRecord *) const
{
    auto inst = dynamic_cast<o3::DynInst *>(xc);

    // STD does not enter the STA store-pipe S0. Consume the physical-SQ
    // replay marker at the start of each retry before checking the window.
    if (inst->needPhysicalSQFullReplay()) {
        inst->clearReplayType();
        inst->clearReplayFlags();
        inst->clearNeedReplay();
    }

    // If no space left in the physical SQ,
    // then defer the STD operation, will be replayed by IQ.
    if (!inst->instQueue->storeQueueWriteReady(inst)) {
        inst->setPhysicalSQFullReplay();
        inst->instQueue->deferPhysicalSQFullReplay(inst);
        return NoFault;
    }

    std::array<uint8_t, RiscvISA::VLENB> data{};
    assert(memsize > 0 && memsize <= static_cast<int>(data.size()));
    assert(memsize <= static_cast<int>(inst->sqIt->DataSize));
    size_t offset = 0;
    for (uint8_t i = 0; i < numSrcRegs(); ++i) {
        const RegId &src = srcRegIdx(i);
        const size_t rem = offset < static_cast<size_t>(memsize)
                               ? static_cast<size_t>(memsize) - offset
                               : 0;
        const size_t count = std::min<size_t>(sizeof(uint64_t), rem);
        if (src.is(VecRegClass)) {
            RiscvISA::VecRegContainer value;
            inst->getRegOperand(inst->staticInst.get(), i, &value);
            if (count > 0) {
                std::memcpy(data.data() + offset, value.as<uint8_t>(),
                            std::min<size_t>(count, RiscvISA::VLENB));
            }
        } else {
            const uint64_t value =
                inst->getRegOperand(inst->staticInst.get(), i);
            if (count > 0) {
                std::memcpy(data.data() + offset, &value, count);
            }
        }
        offset += count;
    }

    if (inst->sqIt->instruction()->getFault() == NoFault) {
        // STD does not compute the address or initiate memory access.  It only
        // supplies the data half of the shared SQ entry; STA owns address,
        // translation, and request state.
        // if instruction has already faulted, then skip executing std
        if (inst->sqIt->instruction()->memData)
            memcpy(inst->sqIt->instruction()->memData, data.data(), memsize);
        memcpy(inst->sqIt->data(), data.data(), memsize);
        inst->sqIt->setStatus(o3::SplitStoreStatus::DataReady);
        inst->instQueue->recordAddrOrDataReady(inst);
        inst->sqIt->setStatus(o3::SplitStoreStatus::StdPipeFinish);
    }

    return NoFault;
}

} // namespace RiscvISA
} // namespace gem5
