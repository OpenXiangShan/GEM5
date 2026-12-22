// XiangShan RV64 shadow stack. The low byte of Request flags is ISA-owned.
#ifndef __ARCH_RISCV_INSTS_ZICFISS_HH__
#define __ARCH_RISCV_INSTS_ZICFISS_HH__

#include "arch/riscv/pagetable.hh"
#include "arch/riscv/types.hh"
#include "config/gem5_enable_zicfiss.hh"
#include "cpu/static_inst.hh"
#include "mem/request.hh"

namespace gem5::RiscvISA
{

class ISA;

enum SsAccess : Request::FlagsType
{
    SsPageEnabled = 0x08, // S/VS-stage PTE interpretation, independent of U SSE
    SsPushStore = 0x10,
    SsPushCheck = 0x20,
    SsPopLoad = 0x40,
    SsSwap = 0x80,
    SsMask = SsPushStore | SsPushCheck | SsPopLoad | SsSwap
};

inline bool
isSsAccess(const RequestPtr &req)
{
    return GEM5_ENABLE_ZICFISS && req && (req->getFlags() & SsMask);
}

inline bool
ssNeedsDirty(const RequestPtr &req)
{
    return isSsAccess(req) && !(req->getFlags() & SsPopLoad);
}

inline bool
isSsPte(const PTE &pte)
{
    return GEM5_ENABLE_ZICFISS && pte.v && !pte.r && pte.w && !pte.x;
}

// Only S/VS may interpret XWR=010 as a leaf. SSE and access permissions
// are checked on every hit, independently of the cached PTE encoding.
inline bool
validStage1Pte(const PTE &pte)
{
    return pte.v && (pte.r || !pte.w || isSsPte(pte));
}

inline bool
stage1Leaf(const PTE &pte)
{
    return validStage1Pte(pte) && (pte.r || pte.x || pte.w);
}

// Implicit reads of VS page tables require R and A. Only the final SS
// access needs W, and POP does not require D.
inline bool
ssGuestLeafPermitted(const RequestPtr &req, const PTE &pte, bool finalAccess)
{
    return pte.v && pte.u && pte.r && pte.a &&
           (!finalAccess || (pte.w && (!ssNeedsDirty(req) || pte.d)));
}

inline bool
isShadowStackEncoding(uint32_t bits)
{
    // Zcmop, SYSTEM/MOP, and the SSAMOSWAP major encoding.
    return (bits & 0xfcff) == 0x6081 || (bits & 0x707f) == 0x4073 ||
           (bits & 0xf800007f) == 0x4800002f;
}

StaticInstPtr decodeShadowStack(ExtMachInst inst, const ISA &isa);

} // namespace gem5::RiscvISA

#endif
