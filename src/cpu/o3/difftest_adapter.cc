#include <algorithm>
#include <cstdint>
#include <memory>

#include "arch/riscv/insts/fusion.hh"
#include "arch/riscv/insts/static_inst.hh"
#include "arch/riscv/interrupts.hh"
#include "arch/riscv/regs/misc.hh"
#include "arch/riscv/regs/vector.hh"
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
             "RTL DiffTest requires raw or embedded GCB full-system "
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
    inform("GEM5 RTL DiffTest: single-core RV64GCVH instruction and "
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

rtl_difftest_state
CPU::observeRtlDifftestState(ThreadID tid, Addr next_pc)
{
    using namespace RiscvISA;
    rtl_difftest_state state{};
    // getArchReg applies immediate elimination without charging RF accesses.
    static_assert(VLENB == sizeof(state.vr[0]));
    static_assert(NumVecStandardRegs == 32);
    for (unsigned i = 0; i < 32; ++i) {
        getArchReg(RegId(VecRegClass, i), state.vr[i], tid);
        state.gpr[i] = getArchReg(RegId(IntRegClass, i), tid);
        state.fpr[i] = getArchReg(RegId(FloatRegClass, i), tid);
    }
    auto read = [this, tid](int index) {
        return readMiscRegNoEffect(index, tid);
    };
    // Read the physical S and VS banks separately, including while V=1.
    state.csr.privilege_mode = read(MISCREG_PRV);
    state.csr.mstatus = read(MISCREG_STATUS);
    state.csr.sstatus = state.csr.mstatus & NEMU_SSTATUS_RMASK;
    const RegVal epcMask = (read(MISCREG_ISA) & ISA_EXT_C_MASK) ? ~1ULL : ~3ULL;
    state.csr.mepc = read(MISCREG_MEPC) & epcMask;
    state.csr.sepc = read(MISCREG_SEPC) & epcMask;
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
    auto &h = state.hcsr;
    h.virt_mode = read(MISCREG_VIRMODE);
    h.mtval2 = read(MISCREG_MTVAL2);
    h.mtinst = read(MISCREG_MTINST);
    h.hstatus = read(MISCREG_HSTATUS);
    h.hideleg = read(MISCREG_HIDELEG) & NEMU_HIDELEG_MASK & state.csr.mideleg;
    h.hedeleg = read(MISCREG_HEDELEG);
    h.hcounteren = read(MISCREG_HCOUNTEREN);
    h.htval = read(MISCREG_HTVAL);
    h.htinst = read(MISCREG_HTINST);
    h.hgatp = read(MISCREG_HGATP);
    h.vsstatus = read(MISCREG_VSSTATUS) & NEMU_SSTATUS_RMASK;
    h.vstvec = read(MISCREG_VSTVEC);
    h.vsepc = read(MISCREG_VSEPC);
    h.vscause = read(MISCREG_VSCAUSE);
    h.vstval = read(MISCREG_VSTVAL);
    h.vsatp = read(MISCREG_VSATP);
    h.vsscratch = read(MISCREG_VSSCRATCH);
    state.vstart = read(MISCREG_VSTART);
    state.vxsat = read(MISCREG_VXSAT);
    state.vxrm = read(MISCREG_VXRM);
    state.vcsr = (state.vxrm << 1) | state.vxsat;
    state.vl = read(MISCREG_VL);
    state.vtype = read(MISCREG_VTYPE);
    state.vlenb = VLENB;
    state.fcsr = ((read(MISCREG_FRM) & 7) << 5) |
                 (read(MISCREG_FFLAGS) & 31);
    return state;
}

void
DynInst::captureRtlStore()
{
    // STA and STD have both finished. Keep only the actual SQ bytes and
    // translations. A later squash discards this snapshot with the DynInst.
    rtlStore.reset();
    const auto &entry = *sqIt;
    const auto *request = entry.request();
    if (!ordinaryStore(*this) || faulted() || isSquashed() || !request ||
        !entry.size())
        return;

    // Scalar probes cover one 8-byte word. RVV probes cover a 16-byte
    // beat, which the native StoreRecorder splits into element commits.
    const unsigned beat = isVector() ? RiscvISA::VLENB : sizeof(uint64_t);
    RtlStoreWords words{};
    if (entry.size() == 64 && entry.isAllZeros() && request->_reqs.size() == 1 &&
        (request->_reqs.front()->getFlags() & Request::CACHE_BLOCK_ZERO)) {
        words[0].addr = request->_reqs.front()->getPaddr();
        words[0].mask = 0xff;
        rtlStore = std::make_unique<RtlStoreWords>(words);
        return;
    }
    if (entry.size() > beat)
        return;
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
            const Addr base = addr & ~Addr(beat - 1);
            if (!count || words[count - 1].addr != base) {
                if (count == words.size())
                    return;
                auto &word = words[count++];
                word.addr = base;
                if (isVector()) {
                    const auto bits = architecturalInst(*this).machInst;
                    // Indexed memory encodes the index width. Its data
                    // width is SEW. Other RVV stores encode data EEW.
                    const unsigned logBytes = bits.mop & 1 ?
                        bits.vtype8.vsew : (bits.width & 3);
                    word.eew = 1u << logBytes;
                    word.offset = request->_addr & (beat - 1);
                }
            }
            auto &word = words[count - 1];
            const unsigned lane = addr & (beat - 1);
            const uint8_t byte =
                entry.isAllZeros() ? 0 : entry.data()[offset + i];
            word.mask |= 1u << lane;
            auto &data = lane < 8 ? word.data : word.high_data;
            data |= uint64_t{byte} << (8 * (lane % 8));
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
    // A zero-length or fully masked vector micro-op has no translation.
    const bool access = inst->isMemRef() && (!inst->isVector() ||
        (inst->effSize && inst->readMemAccPredicate()));
    if (access && !system->isMemAddr(inst->physEffAddr)) {
        fatal_if(inst->isVector(),
                 "RTL DiffTest cannot skip vector MMIO at PC %#lx",
                 inst->getPC());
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

    // A group may write v0 and other vector registers. Its last micro-op
    // can be a VL update (fault-only-first) with no vector destination.
    if (inst->isVector()) {
        for (int i = 0; i < inst->numDestRegs(); ++i) {
            const auto &dest = inst->destRegIdx(i);
            if (dest.isVecReg() && dest.index() < RiscvISA::NumVecStandardRegs)
                pendingRtlDifftest.vecWrites |= uint32_t{1} << dest.index();
        }
        if (access && ordinaryStore(*inst)) {
            fatal_if(!inst->rtlStore,
                     "RTL DiffTest missing vector SQ store at PC %#lx",
                     inst->getPC());
            for (const auto &word : *inst->rtlStore) {
                if (word.mask)
                    pendingRtlDifftest.vecStores.push_back(word);
            }
        }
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
    event.instruction = architecturalInst(*first).machInst.instBits;
    if (fusion) {
        event.n_fused = 1;
        event.fused_instruction = architecturalInst(*last).machInst.instBits;
    } else if (rtl_difftest_counter_skippable(event.instruction)) {
        // Faulting CSR accesses use rtlDifftestTrap, never a commit skip.
        event.flags |= RTL_DIFFTEST_SKIP_COUNTER;
    }
    if (pendingRtlDifftest.mmio)
        event.flags |= RTL_DIFFTEST_SKIP_MMIO;
    else if (ordinaryStore(*inst) && !inst->isVector()) {
        fatal_if(!inst->rtlStore,
                 "RTL DiffTest missing SQ store at PC %#lx address %#lx",
                 inst->getPC(), inst->physEffAddr);
        for (size_t i = 0; i < inst->rtlStore->size(); ++i) {
            const auto &word = (*inst->rtlStore)[i];
            event.stores[i] = {word.addr, word.data, uint8_t(word.mask), 0};
        }
        event.stores[0].w_line = inst->effSize == 64;
    }
    event.vec_writes = pendingRtlDifftest.vecWrites;
    event.vec_store_count = pendingRtlDifftest.vecStores.size();
    event.vec_stores = pendingRtlDifftest.vecStores.data();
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
        event.instruction = architecturalInst(*inst).machInst.instBits;

    // A fault may follow successfully retired vector store micro-ops.
    event.vec_store_count = pendingRtlDifftest.vecStores.size();
    event.vec_stores = pendingRtlDifftest.vecStores.data();
    rtlDifftest->step(event,
        observeRtlDifftestState(tid, pcState(tid).instAddr()));
    pendingRtlDifftest = {};
}

} // namespace o3
} // namespace gem5
