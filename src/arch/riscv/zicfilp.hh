// Zicfilp privilege selection shared by NewCSR/xRET and the O3 pipeline.
#ifndef __ARCH_RISCV_ZICFILP_HH__
#define __ARCH_RISCV_ZICFILP_HH__

#include "arch/riscv/isa.hh"
#include "arch/riscv/regs/misc.hh"

namespace gem5::RiscvISA
{

// The handler's privilege and LPE need not match the return target's.
template<class Context>
inline bool
targetLPE(Context *xc, RegVal prv, bool virt)
{
    if (prv == PRV_M)
        return xc->readMiscReg(MISCREG_MSECCFG) & MSECCFG_MLPE;
    if (prv == PRV_S) {
        return virt ? (xc->readMiscReg(MISCREG_HENVCFG) & HENVCFG_LPE) :
                      (xc->readMiscReg(MISCREG_MENVCFG) & MENVCFG_LPE);
    }
    return xc->readMiscReg(MISCREG_SENVCFG) & SENVCFG_LPE;
}

inline RegVal
zicfilpLPEMask(int reg)
{
    switch (reg) {
      case MISCREG_MSECCFG: return MSECCFG_MLPE;
      case MISCREG_MENVCFG: return MENVCFG_LPE;
      case MISCREG_HENVCFG: return HENVCFG_LPE;
      case MISCREG_SENVCFG: return SENVCFG_LPE;
      default: return 0;
    }
}

} // namespace gem5::RiscvISA

#endif // __ARCH_RISCV_ZICFILP_HH__
