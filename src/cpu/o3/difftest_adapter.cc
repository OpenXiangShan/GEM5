#include <algorithm>
#include <cstdint>
#include <memory>

#include "arch/riscv/insts/fusion.hh"
#include "arch/riscv/insts/static_inst.hh"
#include "arch/riscv/interrupts.hh"
#include "arch/riscv/regs/misc.hh"
#include "base/logging.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/reg_class.hh"
#include "cpu/rtl_difftest.hh"
#include "mem/physical.hh"
#include "params/BaseO3CPU.hh"
#include "sim/full_system.hh"
#include "sim/system.hh"

namespace gem5
{

namespace o3
{

namespace
{

const RiscvISA::RiscvStaticInst &
architecturalInst(const DynInst &inst)
{
    const auto &original = inst.macroop ? inst.macroop : inst.staticInst;
    return static_cast<const RiscvISA::RiscvStaticInst &>(*original);
}

bool
ordinaryStore(const DynInst &inst)
{
    return inst.isStore() && !inst.isStoreConditional() && !inst.isAtomic();
}

// Validate the current scalar profile and flag reads of external counters.
uint32_t scalarEncoding(const DynInst &inst, uint32_t &flags,
                        uint64_t checked_commits);

} // anonymous namespace

void
CPU::initRtlDifftest()
{
    const auto &sys = system->params();
    const auto &cpu = static_cast<const BaseO3CPUParams &>(params());
    fatal_if(!FullSystem || !sys.restore_from_gcpt ||
             !sys.gcpt_restorer_file.empty() || sys.enable_h_gcpt ||
             sys.enable_mem_dedup || cpu.enable_mem_dedup ||
             cpu.switched_out,
             "RTL DiffTest requires raw or embedded scalar GCB full-system "
             "O3 boot");

    const auto &stores = system->getPhysMem().getBackingStore();
    const memory::BackingStoreEntry *ram = nullptr;
    for (const auto &store : stores) {
        fatal_if(store.inAddrMap && store.range.start() != 0x80000000ULL,
                 "RTL DiffTest currently supports a single contiguous "
                 "RAM region starting at 0x80000000");
        if (store.range.start() == 0x80000000ULL && store.inAddrMap)
            ram = &store;
    }
    fatal_if(!ram || !ram->pmem,
             "RTL DiffTest requires RAM starting at 0x80000000");

    const auto state = observeRtlDifftestState(0, pcState(0).instAddr());
    fatal_if(state.pc != 0x80000000ULL,
             "RTL DiffTest boot must begin at 0x80000000");
    rtlDifftest->initialize(cpu.difftest_ref_so, ram->range.start(),
                           ram->range.size(), ram->pmem, state,
                           !sys.map_to_raw_cpt);
    inform("GEM5 RTL DiffTest: single-core scalar instruction and "
           "event state comparison\n");
}

void
CPU::rtlDifftestSbuffer(Addr address, const uint8_t *data,
                        const std::vector<bool> &enabled)
{
    fatal_if(enabled.size() != 64,
             "RTL DiffTest requires 64-byte Sbuffer lines");
    uint64_t mask = 0;
    for (size_t i = 0; i < enabled.size(); ++i) {
        if (enabled[i])
            mask |= uint64_t{1} << i;
    }
    rtlDifftest->sbuffer(address, data, mask);
}

uint64_t
CPU::rtlCheckedCommits() const
{
    return rtlDifftest->checkedCommits();
}

rtl_difftest_state
CPU::observeRtlDifftestState(ThreadID tid, Addr next_pc)
{
    using namespace RiscvISA;
    rtl_difftest_state state{};
    // Read committed mappings directly: the normal execution accessors count
    // register-file accesses and must not be used for passive observation.
    for (unsigned i = 0; i < 32; ++i) {
        state.gpr[i] = regFile.getReg(commitRenameMap[tid].lookup(
            RegId(IntRegClass, i)).PhyReg());
        state.fpr[i] = regFile.getReg(commitRenameMap[tid].lookup(
            RegId(FloatRegClass, i)).PhyReg());
    }
    auto read = [this, tid](int index) {
        return readMiscRegNoEffect(index, tid);
    };
    fatal_if(read(MISCREG_VIRMODE),
             "RTL DiffTest does not support virtualized execution");
    state.csr.privilege_mode = read(MISCREG_PRV);
    state.csr.mstatus = read(MISCREG_STATUS);
    state.csr.sstatus = state.csr.mstatus & NEMU_SSTATUS_RMASK;
    state.csr.mepc = read(MISCREG_MEPC);
    state.csr.sepc = read(MISCREG_SEPC);
    state.csr.mtval = read(MISCREG_MTVAL);
    state.csr.stval = read(MISCREG_STVAL);
    state.csr.mtvec = read(MISCREG_MTVEC);
    state.csr.stvec = read(MISCREG_STVEC);
    state.csr.mcause = read(MISCREG_MCAUSE);
    state.csr.scause = read(MISCREG_SCAUSE);
    state.csr.satp = read(MISCREG_SATP);
    const auto *controller = dynamic_cast<const Interrupts *>(
        getInterruptController(tid));
    fatal_if(!controller, "RTL DiffTest requires RISC-V interrupts");
    state.csr.mip = controller->readIP();
    state.csr.mie = controller->readIE();
    state.csr.mscratch = read(MISCREG_MSCRATCH);
    state.csr.sscratch = read(MISCREG_SSCRATCH);
    state.csr.mideleg = read(MISCREG_MIDELEG);
    state.csr.medeleg = read(MISCREG_MEDELEG);
    state.pc = next_pc;
    state.fcsr = ((read(MISCREG_FRM) & 7) << 5) |
                 (read(MISCREG_FFLAGS) & 31);
    return state;
}

void
DynInst::captureRtlStore()
{
    // STA and STD have both finished. Keep only the actual SQ bytes and
    // translations. A later squash discards this snapshot with the DynInst.
    const auto &entry = *sqIt;
    const auto *request = entry.request();
    if (!ordinaryStore(*this) || faulted() || isSquashed() || !request ||
        !entry.size() || entry.size() > sizeof(uint64_t))
        return;

    RtlStoreWords words{};
    size_t count = 0;
    for (const auto &part : request->_reqs) {
        // Virtual offsets select SQ bytes even across disjoint physical pages.
        const auto offset = part->getVaddr() - request->_addr;
        if (!cpu->system->isMemAddr(part->getPaddr()))
            return;
        const auto &enabled = part->getByteEnable();
        for (unsigned i = 0; i < part->getSize(); ++i) {
            if (!enabled[i])
                continue;
            const Addr addr = part->getPaddr() + i;
            const Addr base = addr & ~Addr{7};
            if (!count || words[count - 1].addr != base) {
                words[count++].addr = base;
            }
            auto &word = words[count - 1];
            const unsigned lane = addr & 7;
            const uint8_t byte =
                entry.isAllZeros() ? 0 : entry.data()[offset + i];
            word.mask |= 1u << lane;
            word.data |= uint64_t{byte} << (8 * lane);
        }
    }
    if (count)
        rtlStore = std::make_unique<RtlStoreWords>(words);
}

void
CPU::rtlDifftestCommit(ThreadID tid, const DynInstPtr &inst)
{
    const auto *fusion = inst->isFusion() ?
        static_cast<const RiscvISA::FusionInst *>(inst->staticInst.get()) :
        nullptr;
    const auto &first = fusion ? fusion->firstInst() : inst;
    const auto &last = fusion ? fusion->secondInst() : inst;

    if (inst->isStoreConditional()) {
        pendingRtlDifftest.sc = true;
        pendingRtlDifftest.scSuccess = inst->lockedWriteSuccess();
    }
    if (inst->isMemRef() && !system->isMemAddr(inst->physEffAddr)) {
        // One device access cannot represent two separate MMIO reads.
        fatal_if(fusion && first->isMemRef(),
                 "RTL DiffTest unsupported fused MMIO loads at PC %#lx",
                 inst->getPC());
        const auto op = architecturalInst(*last).opClass();
        fatal_if(!inst->strictlyOrdered() || inst->effSize > 8 ||
                 (op != MemReadOp && op != MemWriteOp),
                 "RTL DiffTest unsupported non-integer/unknown device access "
                 "at PC %#lx address %#lx", last->getPC(), inst->physEffAddr);
        pendingRtlDifftest.mmio = true;
    }

    // A macro instruction can contain release/acquire fences around an AMO.
    // Its reference must advance once, after the final micro-operation.
    if (inst->isMicroop() && !inst->isLastMicroop())
        return;

    // One commit probe covers the whole pair. The native checker advances
    // the reference for both instructions before comparing the final state.
    rtl_difftest_event event{};
    event.kind = RTL_DIFFTEST_COMMIT;
    event.cycle = curCycle();
    event.pc = first->getPC();
    event.instruction =
        scalarEncoding(*first, event.flags, rtlCheckedCommits());
    if (fusion) {
        event.n_fused = 1;
        event.fused_instruction =
            scalarEncoding(*last, event.flags, rtlCheckedCommits());
    }
    if (pendingRtlDifftest.mmio)
        event.flags |= RTL_DIFFTEST_SKIP_MMIO;
    else if (ordinaryStore(*inst)) {
        fatal_if(!inst->rtlStore,
                 "RTL DiffTest missing SQ store at PC %#lx address %#lx",
                 inst->getPC(), inst->physEffAddr);
        std::copy(inst->rtlStore->begin(), inst->rtlStore->end(), event.stores);
    }
    if (pendingRtlDifftest.sc) {
        event.flags |= RTL_DIFFTEST_SC_VALID;
        if (pendingRtlDifftest.scSuccess)
            event.flags |= RTL_DIFFTEST_SC_SUCCESS;
    }

    // Macro AMOs keep their destination on the middle micro-operation, so
    // obtain its architectural destination from the original encoding.
    if ((event.instruction & 0x7f) == 0x2f) {
        event.destination = (event.instruction >> 7) & 31;
        event.write_kind = event.destination ? RTL_DIFFTEST_WRITE_INT :
                                             RTL_DIFFTEST_WRITE_NONE;
    } else {
        for (int i = 0; i < last->numDestRegs(); ++i) {
            const auto &destination = last->destRegIdx(i);
            if (destination.isIntReg() && !destination.isZeroReg()) {
                event.write_kind = RTL_DIFFTEST_WRITE_INT;
                event.destination = destination.index();
            } else if (destination.isFloatReg()) {
                event.write_kind = RTL_DIFFTEST_WRITE_FP;
                event.destination = destination.index();
            }
        }
    }

    std::unique_ptr<PCStateBase> next(inst->pcState().clone());
    inst->staticInst->advancePC(*next);
    rtlDifftest->step(event, observeRtlDifftestState(tid, next->instAddr()));
    pendingRtlDifftest = {};
}

void
CPU::rtlDifftestTrap(ThreadID tid, Addr pc, uint64_t cause,
                     const DynInstPtr &inst)
{
    rtl_difftest_event event{};
    event.kind = inst ? RTL_DIFFTEST_EXCEPTION : RTL_DIFFTEST_INTERRUPT;
    event.cycle = curCycle();
    event.pc = pc;
    event.cause = inst ? cause : cause & ~(1ULL << 63);
    // Fetch faults carry a generic NopStaticInst without a RISC-V encoding.
    if (inst && !inst->notAnInst())
        event.instruction = uint32_t(architecturalInst(*inst).machInst);

    rtlDifftest->step(event,
        observeRtlDifftestState(tid, pcState(tid).instAddr()));
    pendingRtlDifftest = {};
}

namespace
{

uint32_t
scalarEncoding(const DynInst &inst, uint32_t &flags, uint64_t checked_commits)
{
    const auto &architectural = architecturalInst(inst);
    const auto pc = inst.pcState().instAddr();
    fatal_if(architectural.isVector() || architectural.isHInst() ||
             architectural.isFusion(),
             "RTL DiffTest unsupported vector/H/nested fusion at %#lx", pc);
    const auto instruction = uint32_t(architectural.machInst);
    const auto opcode = instruction & 0x7f;
    if ((instruction & 3) != 3) {
        const auto quadrant = instruction & 3;
        const auto function = (instruction >> 13) & 7;
        // Zcb byte/halfword memory operations and the CA arithmetic group.
        // Other slots in the same groups remain reserved.
        const auto memoryOp = (instruction >> 10) & 7;
        const bool reservedMemory = quadrant == 0 && function == 4 &&
            (memoryOp > 3 || (memoryOp == 3 && (instruction & 0x40)));
        const bool reservedUnary = (instruction & 0xfc63) == 0x9c61 &&
                                   ((instruction >> 2) & 7) > 5;
        fatal_if(reservedMemory || reservedUnary,
                 "RTL DiffTest unsupported compressed extension "
                 "instruction %#x at PC %#lx", instruction & 0xffff, pc);
    }
    if ((instruction & 3) == 3) {
        bool supported = false;
        switch (opcode) {
          case 0x17: case 0x37: case 0x6f:
            supported = true;
            break;
          case 0x03:
            supported = ((instruction >> 12) & 7) <= 6;
            break;
          case 0x0f:
            supported = ((instruction >> 12) & 7) <= 1;
            break;
          case 0x23:
            supported = ((instruction >> 12) & 7) <= 3;
            break;
          case 0x2f: {
            const auto width = (instruction >> 12) & 7;
            const auto function = instruction >> 27;
            supported = (width == 2 || width == 3) &&
                (function <= 4 || function == 8 || function == 12 ||
                 function == 16 || function == 20 || function == 24 ||
                 function == 28) &&
                (function != 2 || ((instruction >> 20) & 31) == 0);
            if (function == 5) {
                // AMOCAS.Q compares and writes pairs of integer registers.
                // RV64 requires both pair indices to be even, including x0.
                const bool evenPairs = !(instruction & ((1u << 7) | (1u << 20)));
                supported = width == 2 || width == 3 || (width == 4 && evenPairs);
            }
            break;
          }
          case 0x63: {
            const auto function = (instruction >> 12) & 7;
            supported = function <= 1 || function >= 4;
            break;
          }
          case 0x67:
            supported = ((instruction >> 12) & 7) == 0;
            break;
          case 0x07: case 0x27:
            supported = ((instruction >> 12) & 7) == 2 ||
                        ((instruction >> 12) & 7) == 3;
            break;
          case 0x13: case 0x1b: {
            const auto function = (instruction >> 12) & 7;
            const auto upper = instruction >> (opcode == 0x13 ? 26 : 25);
            const auto immediate = instruction >> 20;
            if (opcode == 0x13) {
                supported = (function != 1 && function != 5) || upper == 0 ||
                    (function == 5 && upper == 16);
                // Zbb: count bits, sign extend, byte operations, rotate.
                supported |= function == 1 &&
                    (immediate == 0x600 || immediate == 0x601 ||
                     immediate == 0x602 || immediate == 0x604 ||
                     immediate == 0x605);
                supported |= function == 5 &&
                    (upper == 0x18 || immediate == 0x287 || immediate == 0x6b8);
                // Zbs: immediate bit set, clear, invert and extract.
                supported |= function == 1 &&
                    (upper == 0x0a || upper == 0x12 || upper == 0x1a);
                supported |= function == 5 && upper == 0x12;
            } else {
                supported = function == 0 ||
                    ((function == 1 || function == 5) && upper == 0) ||
                    (function == 5 && upper == 0x20);
                // Zba slli.uw and Zbb word count/rotate instructions.
                supported |= function == 1 && (instruction >> 26) == 2;
                supported |= function == 1 && immediate >= 0x600 &&
                             immediate <= 0x602;
                supported |= function == 5 && upper == 0x30;
            }
            break;
          }
          case 0x33: case 0x3b: {
            const auto upper = instruction >> 25;
            const auto function = (instruction >> 12) & 7;
            if (opcode == 0x33) {
                supported = upper == 0 || upper == 1 ||
                    (upper == 0x20 && (function == 0 || function >= 4)) ||
                    (upper == 0x05 && function >= 4) ||
                    (upper == 0x07 && (function == 5 || function == 7));
            } else {
                supported = (upper == 0 &&
                             (function == 0 || function == 1 || function == 5)) ||
                    (upper == 1 && (function == 0 || function >= 4)) ||
                    (upper == 0x20 && (function == 0 || function == 5)) ||
                    (upper == 4 && (function == 0 ||
                        (function == 4 && ((instruction >> 20) & 31) == 0)));
            }
            // Zba scaled-add, and Zbb rotate (including word variants).
            supported |= upper == 0x10 &&
                         (function == 2 || function == 4 || function == 6);
            supported |= upper == 0x30 && (function == 1 || function == 5);
            supported |= opcode == 0x33 &&
                ((function == 1 && (upper == 0x14 || upper == 0x24 ||
                                    upper == 0x34)) ||
                 (function == 5 && upper == 0x24));
            break;
          }
          case 0x43: case 0x47: case 0x4b: case 0x4f:
            supported = ((instruction >> 25) & 3) <= 1;
            break;
          case 0x53: {
            const auto function = instruction >> 25;
            const auto mode = (instruction >> 12) & 7;
            const auto source2 = (instruction >> 20) & 31;
            const bool rounding = mode <= 4 || mode == 7;
            switch (function) {
              case 0x00: case 0x01: case 0x04: case 0x05:
              case 0x08: case 0x09: case 0x0c: case 0x0d:
                supported = rounding;
                break;
              case 0x10: case 0x11:
                supported = mode <= 2;
                break;
              case 0x14: case 0x15:
                supported = mode <= 1;
                break;
              case 0x20: case 0x21:
                // FCVT.S.D / FCVT.D.S and Zfa FROUND.S / FROUND.D.
                supported = rounding &&
                    (source2 == (function == 0x20 ? 1 : 0) || source2 == 4);
                break;
              case 0x2c: case 0x2d:
                supported = rounding && source2 == 0;
                break;
              case 0x50: case 0x51:
                supported = mode <= 2;
                break;
              case 0x60: case 0x61: case 0x68: case 0x69:
                supported = rounding && source2 <= 3;
                break;
              case 0x70: case 0x71:
                supported = source2 == 0 && mode <= 1;
                break;
              case 0x78: case 0x79:
                // FMV.W.X / FMV.D.X and Zfa FLI.S / FLI.D.
                supported = source2 <= 1 && mode == 0;
                break;
            }
            break;
          }
          case 0x73: {
            const auto csr = instruction >> 20;
            const auto funct3 = (instruction >> 12) & 7;
            supported = funct3 ? !((csr >= 0x200 && csr < 0x300) ||
                                      (csr >= 0x600 && csr < 0x700) ||
                                      (csr >= 0xe00 && csr < 0xf00) ||
                                      (csr >= 0x008 && csr <= 0x00f) ||
                                      (csr >= 0xc20 && csr <= 0xc22)) :
                (instruction == 0x00000073 || instruction == 0x00100073 ||
                 instruction == 0x10200073 || instruction == 0x30200073 ||
                 instruction == 0x10500073 ||
                 (instruction & 0xfe007fff) == 0x12000073);
            if (funct3 && ((csr >= 0xc00 && csr <= 0xc1f) ||
                          csr == 0xb00 || csr == 0xb02 ||
                          (csr >= 0xb03 && csr <= 0xb1f))) {
                const auto source = (instruction >> 15) & 31;
                fatal_if((funct3 != 2 && funct3 != 3 &&
                          funct3 != 6 && funct3 != 7) || source != 0,
                         "RTL DiffTest does not synchronize counter writes");
                flags |= RTL_DIFFTEST_SKIP_COUNTER;
            }
            break;
          }
        }
        fatal_if(!supported,
                 "RTL DiffTest unsupported instruction %#x at PC %#lx "
                 "checked_commits=%lu", instruction, pc,
                 checked_commits);
    }
    return instruction;
}

} // anonymous namespace
} // namespace o3
} // namespace gem5
