// XiangShan tableZicfiss, OpenXiangShan/XiangShan@4c87286d5.
#include "arch/riscv/insts/zicfiss.hh"

#include <initializer_list>

#include "arch/generic/memhelpers.hh"
#include "arch/riscv/faults.hh"
#include "arch/riscv/insts/amo.hh"
#include "arch/riscv/isa.hh"
#include "arch/riscv/regs/int.hh"
#include "arch/riscv/regs/misc.hh"
#include "cpu/exec_context.hh"
#include "cpu/o3/dyn_inst.hh"
#include "mem/packet_access.hh"

namespace gem5::RiscvISA
{
namespace
{

// Each RV64 shadow-stack slot contains one XLEN-wide return address.
constexpr int64_t SlotBytes = sizeof(RegVal);

enum class Step
{
    Read, Store, PushCheck, PopLoad, Compare, Add, Write, Release, Finish,
    ReadPointer, SwapW, SwapD, Mop, Illegal, Virtual
};

class SsOp final : public RiscvMicroInst
{
    const Step step;
    RegId src[2], dst[1];

    RegVal operand(ExecContext *xc, int idx) const
    {
        return xc->getRegOperand(this, idx);
    }

    void result(ExecContext *xc, RegVal value) const
    {
        xc->setRegOperand(this, 0, value);
    }

    template<class T>
    Fault swap(ExecContext *xc, Trace::InstRecord *trace, bool timing) const
    {
        const Addr addr = operand(xc, 0);
        if (addr & (sizeof(T) - 1))
            return std::make_shared<AddressFault>(
                addr, 0, STORE_ADDR_MISALIGNED);
        T data = 0;
        auto *op = new AtomicGenericOp<T>(operand(xc, 1),
            [](T *mem, T value) { *mem = value; });
        Request::Flags flags = Request::ATOMIC_RETURN_OP | SsSwap;
        if (timing)
            return initiateMemAMO(xc, trace, addr, data, flags, op);
        Fault fault = amoMemAtomicLE(xc, trace, data, addr, flags, op);
        if (!fault)
            result(xc, sizeof(T) == 4 ? sext<32>(data) : data);
        return fault;
    }

    Fault access(ExecContext *xc, Trace::InstRecord *trace, bool timing) const
    {
        if (step == Step::SwapW)
            return swap<uint32_t>(xc, trace, timing);
        if (step == Step::SwapD)
            return swap<uint64_t>(xc, trace, timing);
        const Addr addr = operand(xc, 0) + getImm();
        if (step == Step::Store) {
            // In O3 the split STD supplies the data to the shared SQ entry.
            const RegVal data = timing && dynamic_cast<o3::DynInst *>(xc) ?
                0 : operand(xc, 1);
            return timing ?
                writeMemTimingLE(xc, trace, data, addr, SsPushStore, nullptr) :
                writeMemAtomicLE(xc, trace, data, addr, SsPushStore, nullptr);
        }

        const bool check = step == Step::PushCheck;
        const Request::Flags flags = check ? SsPushCheck : SsPopLoad;
        RegVal data = 0;
        if (timing)
            return initiateMemRead(xc, trace, addr, data, flags);
        Fault fault = readMemAtomicLE(xc, trace, addr, data, flags);
        if (check)
            result(xc, fault ? 0 : -RegVal(SlotBytes));
        else if (!fault)
            result(xc, data);
        return fault;
    }

  public:
    SsOp(ExtMachInst mi, const char *name, Step s, OpClass op,
         std::initializer_list<RegId> inputs = {},
         std::initializer_list<RegId> outputs = {})
        : RiscvMicroInst(name, mi, op), step(s)
    {
        setRegIdxArrays(reinterpret_cast<RegIdArrayPtr>(&SsOp::src),
                        reinterpret_cast<RegIdArrayPtr>(&SsOp::dst));
        for (const auto &r : inputs)
            setSrcRegIdx(_numSrcRegs++, r);
        for (const auto &r : outputs) {
            setDestRegIdx(_numDestRegs++, r);
            ++_numTypedDestRegs[IntRegClass];
        }
        flags[IsInteger] = true;
        // Read through Finish are the steps of the two split instructions.
        const bool split = s <= Step::Finish;
        flags[IsShadowStack] = split;
        flags[IsFirstMicroop] = !split || s == Step::Read;
        flags[IsLastMicroop] = !split || s == Step::Finish;
        flags[IsDelayedCommit] = split && s != Step::Finish;
        flags[IsMov] = s == Step::Release;
        flags[IsLoad] = s == Step::PushCheck || s == Step::PopLoad;
        flags[IsSplitStoreAddr] = flags[IsStore] = s == Step::Store;
        flags[IsAtomic] = s == Step::SwapW || s == Step::SwapD;
        flags[IsOper64] = s != Step::SwapW;
        flags[IsOper32] = s == Step::SwapW;
        // O3 already authorizes atomics at the ROB head. Keep the normal
        // AMO flags so a delayed translation can retry through the SQ.
        flags[IsNonSpeculative] = s == Step::Read || s == Step::ReadPointer;
        // BlockBack belongs to the final uop, never the internal SSP write.
        flags[IsSerializeAfter] = s == Step::ReadPointer ||
                                  s == Step::Finish || flags[IsAtomic];
    }

    bool supportsLldp() const override { return false; }
    int64_t getImm() const override
    {
        return step == Step::Store || step == Step::PushCheck ? -SlotBytes : 0;
    }
    std::string generateDisassembly(Addr, const loader::SymbolTable *) const
        override { return mnemonic; }

    Fault execute(ExecContext *xc, Trace::InstRecord *trace) const override
    {
        switch (step) {
          case Step::Read:
          case Step::ReadPointer:
            result(xc, xc->readMiscReg(MISCREG_SSP));
            break;
          case Step::Compare:
            if (operand(xc, 0) != operand(xc, 1)) {
                result(xc, 0);
                return std::make_shared<ShadowStackFault>();
            }
            result(xc, SlotBytes);
            break;
          case Step::Add:
            result(xc, operand(xc, 0) + operand(xc, 1));
            break;
          case Step::Write:
            xc->setMiscReg(MISCREG_SSP, operand(xc, 0));
            break;
          case Step::Release:
            result(xc, 0);
            break;
          case Step::Finish:
          case Step::Mop:
            break;
          case Step::Illegal:
            return std::make_shared<IllegalInstFault>(
                "SSAMOSWAP disabled", machInst);
          case Step::Virtual:
            return std::make_shared<HVFault>(machInst);
          default:
            return access(xc, trace, false);
        }
        return NoFault;
    }

    Fault initiateAcc(ExecContext *xc, Trace::InstRecord *trace) const override
    {
        return access(xc, trace, true);
    }

    Fault completeAcc(PacketPtr pkt, ExecContext *xc,
                      Trace::InstRecord *trace) const override
    {
        if (step == Step::Store)
            return NoFault;
        if (step == Step::SwapW) {
            uint32_t data;
            getMemLE(pkt, data, trace);
            result(xc, sext<32>(data));
        } else if (step == Step::PushCheck) {
            // This must also run on SQ forwarding, not just a cache hit.
            result(xc, -RegVal(SlotBytes));
        } else {
            RegVal data;
            getMemLE(pkt, data, trace);
            result(xc, data);
        }
        return NoFault;
    }
};

class SsMacro final : public RiscvMacroInst
{
  public:
    SsMacro(ExtMachInst mi, bool push, RegId ra)
        : RiscvMacroInst(push ? "sspush" : "sspopchk", mi, No_OpClass)
    {
        const RegId p(IntRegClass, int_reg::_SspTmpIdx);
        const RegId t(IntRegClass, int_reg::_SspRaTmpIdx);
        microops.reserve(8);
        microops.emplace_back(new SsOp(mi, "ss.read", Step::Read,
                                      enums::SsCsr, {}, {p}));
        if (push) {
            microops.emplace_back(new SsOp(mi, "sspush", Step::Store,
                                           MemWriteOp, {p, ra}));
            microops.emplace_back(new SsOp(mi, "sspushchk", Step::PushCheck,
                                           MemReadOp, {p}, {t}));
        } else {
            microops.emplace_back(new SsOp(mi, "sspop", Step::PopLoad,
                                           MemReadOp, {p}, {t}));
            microops.emplace_back(new SsOp(mi, "sscheck", Step::Compare,
                                           enums::SsCheck, {t, ra}, {t}));
        }
        microops.emplace_back(new SsOp(mi, "ss.add", Step::Add,
                                       IntAluOp, {p, t}, {p}));
        microops.emplace_back(new SsOp(mi, "ss.write", Step::Write,
                                       enums::SsCsr, {p}));
        // Rename captures the write source before releasing both temporaries.
        for (auto reg : {p, t})
            microops.emplace_back(new SsOp(mi, "ss.release", Step::Release,
                                           IntAluOp, {int_reg::Zero}, {reg}));
        microops.emplace_back(new SsOp(mi, "ss.finish", Step::Finish,
                                       IntAluOp));
    }

    std::string generateDisassembly(Addr, const loader::SymbolTable *) const
        override { return mnemonic; }
};

RegId
gpr(unsigned idx)
{
    return idx ? RegId(IntRegClass, idx) : int_reg::Zero;
}

} // anonymous namespace

StaticInstPtr
decodeShadowStack(ExtMachInst mi, const ISA &isa)
{
    const uint32_t bits = mi.instBits;
    const auto swap = bits & 0xf800707f;
    if (swap == 0x4800202f || swap == 0x4800302f) {
        const auto permit = isa.shadowStackPermit();
        if (permit != ISA::SsPermit::Allowed) {
            return new SsOp(mi, "ssamoswap",
                permit == ISA::SsPermit::Virtual ? Step::Virtual : Step::Illegal,
                IntAluOp);
        }
        const bool word = swap == 0x4800202f;
        return new SsOp(mi, word ? "ssamoswap.w" : "ssamoswap.d",
                        word ? Step::SwapW : Step::SwapD, MemAtomicOp,
                        {gpr(mi.rs1), gpr(mi.rs2)}, {gpr(mi.rd)});
    }
    if (isa.shadowStackEnabled()) {
        switch (bits) {
          case 0x6081:
          case 0xce104073: return new SsMacro(mi, true, int_reg::Ra);
          case 0xce504073: return new SsMacro(mi, true, int_reg::T0);
          case 0xcdc0c073: return new SsMacro(mi, false, int_reg::Ra);
          case 0x6281:
          case 0xcdc2c073: return new SsMacro(mi, false, int_reg::T0);
        }
        if ((bits & 0xfffff07f) == 0xcdc04073 && mi.rd)
            return new SsOp(mi, "ssrdp", Step::ReadPointer,
                            enums::SsCsr, {}, {gpr(mi.rd)});
    }
    if ((bits & 0xfcff) == 0x6081)
        return new SsOp(mi, "c.mop", Step::Mop, IntAluOp);
    // Unallocated and disabled 32-bit MOPs use the existing Zimop decoder.
    return nullptr;
}

} // namespace gem5::RiscvISA
