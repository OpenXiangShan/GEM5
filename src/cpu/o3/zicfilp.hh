// Zicfilp predicates shared by SpecZicfilp and ArchZicfilp.
#ifndef __CPU_O3_ZICFILP_HH__
#define __CPU_O3_ZICFILP_HH__

#include <cstdint>

#include "arch/riscv/faults.hh"
#include "arch/riscv/insts/static_inst.hh"
#include "arch/riscv/regs/int.hh"
#include "arch/riscv/zicfilp.hh"
#include "cpu/thread_context.hh"

namespace gem5::o3
{

inline uint32_t
zicfilpInstBits(const StaticInstPtr &inst)
{
    const auto *rv = dynamic_cast<const RiscvISA::RiscvStaticInst *>(
        inst.get());
    return rv ? rv->machInst.instBits : 0;
}

// Zicfilp LPE selection follows the active privilege/virtualization level.
inline bool
isZicfilpEnabled(gem5::ThreadContext *tc)
{
    using namespace RiscvISA;
    return targetLPE(tc, tc->readMiscReg(MISCREG_PRV),
                     tc->readMiscReg(MISCREG_VIRMODE));
}

// Zicfilp: an AUIPC x0 encoding only qualifies as LPAD when aligned.
inline bool
isZicfilpEncoding(uint32_t raw)
{
    return (raw & 0xfff) == 0x17;
}

inline bool
isZicfilpLPAD(uint32_t raw, Addr pc)
{
    return isZicfilpEncoding(raw) && (pc & 3) == 0;
}

inline bool
zicfilpLabelMatches(uint32_t raw, RegVal x7)
{
    const uint32_t label = raw >> 12;
    return !label || label == (static_cast<uint32_t>(x7) >> 12);
}

// Zicfilp: exclude x1, x5 and x7 as in XiangShan JumpUnit.
inline bool
isZicfilpJalr(uint32_t raw)
{
    unsigned rs1;
    if ((raw & 0x707f) == 0x67) {
        rs1 = (raw >> 15) & 0x1f;
    } else if ((raw & 0x3) == 0x2 && ((raw >> 13) & 0x7) == 0x4 &&
               ((raw >> 2) & 0x1f) == 0) {
        // Zicfilp: C.JR/C.JALR carry rs1 in bits 11:7.
        rs1 = (raw >> 7) & 0x1f;
        if (rs1 == 0) // C.EBREAK or reserved
            return false;
    } else {
        return false;
    }
    return rs1 != 1 && rs1 != 5 && rs1 != 7;
}

// A landing-pad check precedes execution faults, including EBREAK.
// Keep fetch faults, interrupts and simulator-specific faults intact.
inline bool
canRaiseZicfilp(const Fault &fault)
{
    using namespace RiscvISA;
    if (fault == NoFault)
        return true;
    if (dynamic_cast<const AddressFault *>(fault.get())) {
        switch (fault->exception()) {
          case LOAD_ADDR_MISALIGNED:
          case STORE_ADDR_MISALIGNED:
          case LOAD_ACCESS:
          case STORE_ACCESS:
          case LOAD_PAGE:
          case STORE_PAGE:
          case LOAD_G_PAGE:
          case STORE_G_PAGE:
            return true;
          default:
            return false;
        }
    }
    return dynamic_cast<const InstFault *>(fault.get()) ||
           dynamic_cast<const HVFault *>(fault.get()) ||
           dynamic_cast<const SyscallFault *>(fault.get()) ||
           dynamic_cast<const BreakpointFault *>(fault.get());
}

} // namespace gem5::o3

#endif // __CPU_O3_ZICFILP_HH__
