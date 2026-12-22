/*
 * Copyright (c) 2021 The Regents of the University of California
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

#include "arch/riscv/pmp.hh"

#include "arch/generic/tlb.hh"
#include "arch/riscv/faults.hh"
#include "arch/riscv/insts/zicfiss.hh"
#include "arch/riscv/isa.hh"
#include "arch/riscv/regs/misc.hh"
#include "base/addr_range.hh"
#include "base/types.hh"
#include "cpu/thread_context.hh"
#include "debug/PMP.hh"
#include "mem/request.hh"
#include "params/PMP.hh"
#include "sim/sim_object.hh"

namespace gem5
{

PMP::PMP(const Params &params) :
    SimObject(params),
    pmpEntries(params.pmp_entries),
    numRules(0)
{
    pmpTable.resize(pmpEntries);
}

Fault
PMP::pmpCheck(const RequestPtr &req, BaseMMU::Mode mode,
              RiscvISA::PrivilegeMode pmode, ThreadContext *tc,
              Addr vaddr)
{
    const bool ss = RiscvISA::isSsAccess(req);
    if (ss) {
        // The XS platform configures the device window as uncacheable.
        if (req->isUncacheable() && req->isStrictlyOrdered())
            return createAddrfault(req->getVaddr(), BaseMMU::Write);
        mode = BaseMMU::Write;
    }
    // First determine if pmp table should be consulted
    if (!shouldCheckPMP(pmode, mode, tc))
        return NoFault;

    if (req->hasVaddr()) {
        DPRINTF(PMP, "Checking pmp permissions for va: %#x , pa: %#x\n",
                req->getVaddr(), req->getPaddr());
    }
    else { // this access is corresponding to a page table walk
        DPRINTF(PMP, "Checking pmp permissions for pa: %#x\n",
                req->getPaddr());
    }

    // An access should be successful if there are
    // no rules defined yet or we are in M mode (based
    // on specs v1.10)
    if (numRules == 0 || (pmode == RiscvISA::PrivilegeMode::PRV_M))
        return NoFault;

    // AddrRange uses an exclusive end. A stack slot may end exactly
    // at a PMP boundary. The first overlapping rule must cover all bytes.
    const Addr first = req->getPaddr();
    const Addr last = first + req->getSize() - 1;
    uint8_t required = mode == BaseMMU::Read ? PMP_READ :
        mode == BaseMMU::Write ? PMP_WRITE : PMP_EXEC;
    if (ss && (req->getFlags() & RiscvISA::SsPopLoad))
        required |= PMP_READ;

    for (const auto &rule : pmpTable) {
        const auto &range = rule.pmpAddr;
        if (pmpGetAField(rule.pmpCfg) == PMP_OFF ||
            range.start() >= range.end() ||
            range.start() > last || range.end() <= first)
            continue;
        if (range.contains(first) && range.contains(last) &&
            (rule.pmpCfg & required) == required)
            return NoFault;
        break;
    }
    return createAddrfault(req->hasVaddr() ? req->getVaddr() : vaddr, mode);
}

Fault
PMP::createAddrfault(Addr vaddr, BaseMMU::Mode mode)
{
    RiscvISA::ExceptionCode code;
    if (mode == BaseMMU::Read) {
        code = RiscvISA::ExceptionCode::LOAD_ACCESS;
    } else if (mode == BaseMMU::Write) {
        code = RiscvISA::ExceptionCode::STORE_ACCESS;
    } else {
        code = RiscvISA::ExceptionCode::INST_ACCESS;
    }
    warn("pmp access fault.mode %d  vaddr %lx \n",mode , vaddr);
    return std::make_shared<RiscvISA::AddressFault>(vaddr, 0, code);
}

inline uint8_t
PMP::pmpGetAField(uint8_t cfg)
{
    // to get a field from pmpcfg register
    uint8_t a = cfg >> 3;
    return (a & 0x03);
}


void
PMP::pmpUpdateCfg(uint32_t pmp_index, uint8_t this_cfg)
{
    DPRINTF(PMP, "Update pmp config with %u for pmp entry: %u \n",
                                    (unsigned)this_cfg, pmp_index);

    warn_if((PMP_LOCK & this_cfg), "pmp lock feature is not supported.\n");

    pmpTable[pmp_index].pmpCfg = this_cfg;
    pmpUpdateRule(pmp_index);

}

uint64_t
PMP::pmpTorMask()
{
    return -((uint64_t)1 << (CONFIG_PMP_GRANULARITY - PMP_SHIFT));
}

void
PMP::pmpUpdateRule(uint32_t pmp_index)
{
    // In qemu, the rule is updated whenever
    // pmpaddr/pmpcfg is written

    numRules = 0;
    Addr prevAddr = 0;

    if (pmp_index >= 1) {
        prevAddr = pmpTable[pmp_index - 1].rawAddr;
    }

    Addr this_addr = pmpTable[pmp_index].rawAddr;
    uint8_t this_cfg = pmpTable[pmp_index].pmpCfg;
    AddrRange this_range;

    switch (pmpGetAField(this_cfg)) {
      // checking the address matching mode of pmp entry
      case PMP_OFF:
        // null region (pmp disabled)
        this_range = AddrRange(0, 0);
        break;
      case PMP_TOR:
        // top of range mode
        this_range = AddrRange(prevAddr << 2, this_addr << 2);
        break;
      case PMP_NA4:
        // naturally aligned four byte region
        this_range = AddrRange(this_addr << 2, (this_addr << 2) + 4);
        break;
      case PMP_NAPOT:
        // naturally aligned power of two region, >= 8 bytes
        this_range = AddrRange(pmpDecodeNapot(this_addr));
        break;
      default:
        this_range = AddrRange(0,0);
    }

    pmpTable[pmp_index].pmpAddr = this_range;

    for (int i = 0; i < pmpEntries; i++) {
        const uint8_t a_field = pmpGetAField(pmpTable[i].pmpCfg);
      if (PMP_OFF != a_field) {
          numRules++;
      }
    }
}
bool
PMP::pmp_read_config(uint64_t cfg)
{
    return (cfg & PMP_A) >= NEMU_PMP_NAPOT;
}
uint64_t
PMP::pmpcfg_from_index(uint32_t pmp_index){
    int xlen =64;
    assert(pmp_index <16);
    int cfgPerCSR = xlen / 8;
    int cfg_csr_addr = 0;
    switch (pmp_index / cfgPerCSR) {
        case 0:
            cfg_csr_addr = 0;
            break;  // MISCREG_PMPCFG0
        case 1:
            cfg_csr_addr = 8;
            break;  // MISCREG_PMPCFG1
        default:
            assert(0);
    }
    uint32_t now_pmp_index = (pmp_index % cfgPerCSR) + cfg_csr_addr;
    DPRINTF(PMP, "return num %x yushu %d\n", pmpTable[now_pmp_index].pmpCfg, pmp_index % cfgPerCSR);
    return pmpTable[now_pmp_index].pmpCfg;
}
void
PMP::pmpUpdateAddr(uint32_t pmp_index, Addr this_addr)
{
    DPRINTF(PMP, "Update pmp addr %#x for pmp entry %u \n",
                                      this_addr, pmp_index);

    // just writing the raw addr in the pmp table
    // will convert it into a range, once cfg
    // reg is written
    pmpTable[pmp_index].rawAddr = this_addr;
    for (int index = 0; index < pmpEntries; index++) {
        pmpUpdateRule(index);
    }
}

bool
PMP::shouldCheckPMP(RiscvISA::PrivilegeMode pmode,
            BaseMMU::Mode mode, ThreadContext *tc)
{
    // instruction fetch in S and U mode
    bool cond1 = (mode == BaseMMU::Execute &&
            (pmode != RiscvISA::PrivilegeMode::PRV_M));

    // data access in S and U mode when MPRV in mstatus is clear
    if (tc == nullptr)
        assert(0);
    RiscvISA::STATUS status =
            tc->readMiscRegNoEffect(RiscvISA::MISCREG_STATUS);
    bool cond2 = (mode != BaseMMU::Execute &&
                 (pmode != RiscvISA::PrivilegeMode::PRV_M)
                 && (!status.mprv));

    // data access in any mode when MPRV bit in mstatus is set
    // and the MPP field in mstatus is S or U
    bool cond3 = (mode != BaseMMU::Execute && (status.mprv)
    && (status.mpp != RiscvISA::PrivilegeMode::PRV_M));

    return (cond1 || cond2 || cond3);
}

AddrRange
PMP::pmpDecodeNapot(Addr pmpaddr)
{
    if (pmpaddr == -1) {
        AddrRange this_range(0, -1);
        return this_range;
    } else {
        uint64_t t1 = ctz64(~pmpaddr);
        if (t1 >= 61)
            return AddrRange(0, MaxAddr);
        uint64_t range = uint64_t(1) << (t1 + 3);

        // pmpaddr reg encodes bits 55-2 of a
        // 56 bit physical address for RV64
        uint64_t base = mbits(pmpaddr, 63, t1) << 2;
        AddrRange this_range(base, base+range);
        return this_range;
    }
}

} // namespace gem5
