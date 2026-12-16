/*
 * Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of
 * Sciences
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

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <unordered_map>
#include <vector>

#include "arch/generic/mmu.hh"
#include "arch/riscv/faults.hh"
#include "arch/riscv/page_size.hh"
#include "arch/riscv/pagetable.hh"
#include "arch/riscv/pagetable_walker.hh"
#include "arch/riscv/pma_checker.hh"
#include "arch/riscv/pmp.hh"
#include "arch/riscv/regs/misc.hh"
#include "arch/riscv/tlb.hh"
#include "arch/riscv/tlb_replacement_policies/lru_rp.hh"
#include "base/types.hh"
#include "cpu/thread_context.hh"
#include "mem/packet.hh"
#include "mem/page_table.hh"
#include "mem/port.hh"
#include "mem/request.hh"
#include "params/ClockDomain.hh"
#include "params/PMAChecker.hh"
#include "params/PMP.hh"
#include "params/RiscvPagetableWalker.hh"
#include "params/RiscvTLB.hh"
#include "params/System.hh"
#include "params/TlbLRURP.hh"
#include "sim/clock_domain.hh"
#include "sim/eventq.hh"
#include "sim/full_system.hh"
#include "sim/power/power_model.hh"
#include "sim/process.hh"
#include "sim/system.hh"
#include "sim/voltage_domain.hh"

namespace gem5
{

// Minimal stubs for unrelated symbols referenced by linked arch/riscv units
// when built as a standalone GTest binary.

namespace memory
{
PhysicalMemory::PhysicalMemory(
    const std::string &_name, const std::vector<AbstractMemory *> &,
    bool mmap_using_noreserve, const std::string &shared_backstore,
    bool enable_h_gcpt, bool restore_from_gcpt,
    const std::string &gcpt_restorer_file, const std::string &gcpt_file,
    bool map_to_raw_cpt, bool,
    unsigned int gcpt_restorer_size_limit, mem_util::DedupMemory *dedup_mem,
    bool enable_mem_dedup)
    : _name(_name),
      size(0),
      mmapUsingNoReserve(mmap_using_noreserve),
      sharedBackstore(shared_backstore),
      sharedBackstoreSize(0),
      pageSize(4096),
      enableHGcpt(enable_h_gcpt),
      restoreFromXiangshanCpt(restore_from_gcpt),
      gCptRestorerPath(gcpt_restorer_file),
      xsCptPath(gcpt_file),
      mapToRawCpt(map_to_raw_cpt),
      gcptRestorerSizeLimit(gcpt_restorer_size_limit),
      enableDedup(enable_mem_dedup),
      dedupMemManager(dedup_mem)
{}

PhysicalMemory::~PhysicalMemory() = default;
void PhysicalMemory::serialize(CheckpointOut &) const {}
void PhysicalMemory::unserialize(CheckpointIn &) {}
} // namespace memory

System::System(const Params &p)
    : SimObject(p),
      _systemPort("system_port"),
      multiThread(false),
      init_param(0),
      physProxy(_systemPort, 64),
      workload(nullptr),
      numCPUs(1),
      enableDifftest(false),
      enableMemDedup(false),
      physmem("test.physmem", {}, false, "", false, false, "", "", false,
              false, 0, nullptr, false),
      memoryMode(enums::timing),
      _cacheLineSize(64),
      numWorkIds(0),
      thermalModel(nullptr),
      _m5opRange(1, 0),
      xiangshanSystem(false)
{}

System::~System() = default;

RequestorID
System::getRequestorId(const SimObject *, std::string)
{
    return 0;
}

void System::initState() {}
void System::regStats() {}
Port &System::getPort(const std::string &if_name, PortID idx)
{
    return SimObject::getPort(if_name, idx);
}
bool System::schedule(PCEvent *) { return true; }
bool System::remove(PCEvent *) { return true; }
void System::serialize(CheckpointOut &) const {}
void System::unserialize(CheckpointIn &) {}
void System::Threads::quiesce(ContextID) {}
void System::Threads::quiesceTick(ContextID, Tick) {}
bool System::trapToGdb(int, ContextID) const { return false; }

BasicSignal::~BasicSignal() = default;
void PowerModel::setClockedObject(ClockedObject *) {}
bool VoltageDomain::sanitiseVoltages() { return false; }

namespace mem_util
{
DedupMemory::DedupMemory() = default;
DedupMemory::~DedupMemory() = default;
} // namespace mem_util

void ArchDBer::vaddrTrace(uint64_t, uint64_t, uint64_t, int) {}
const EmulationPageTable::Entry *EmulationPageTable::lookup(Addr)
{
    return nullptr;
}
Fault EmulationPageTable::translate(const RequestPtr &) { return NoFault; }
bool Process::fixupFault(Addr) { return false; }

namespace RiscvISA
{
void RiscvFault::invoke(ThreadContext *, const StaticInstPtr &) {}
void RiscvFault::invokeSE(ThreadContext *, const StaticInstPtr &) {}
} // namespace RiscvISA

namespace
{

using namespace RiscvISA;

class TestClockDomain : public ClockDomain
{
  public:
    TestClockDomain(const ClockDomainParams &p, Tick period)
        : ClockDomain(p, nullptr)
    {
        _clockPeriod = period;
    }
};

class MockThreadContext : public ThreadContext
{
  public:
    std::array<RegVal, NUM_MISCREGS> miscRegs{};
    BaseHTMCheckpointPtr htmCpt;
    int tid = 0;
    ContextID cid = 0;

    MockThreadContext() { reset(); }

    void reset()
    {
        miscRegs.fill(0);
        miscRegs[MISCREG_PRV] = PRV_S;
        miscRegs[MISCREG_VIRMODE] = 0;
        tid = 0;
        cid = 0;
    }

    BaseCPU *getCpuPtr() override { return nullptr; }
    int cpuId() const override { return 0; }
    uint32_t socketId() const override { return 0; }
    int threadId() const override { return tid; }
    void setThreadId(int id) override { tid = id; }
    ContextID contextId() const override { return cid; }
    void setContextId(ContextID id) override { cid = id; }
    BaseMMU *getMMUPtr() override { return nullptr; }
    CheckerCPU *getCheckerCpuPtr() override { return nullptr; }
    BaseISA *getIsaPtr() const override { return nullptr; }
    InstDecoder *getDecoderPtr() override { return nullptr; }
    System *getSystemPtr() override { return nullptr; }
    Process *getProcessPtr() override { return nullptr; }
    void setProcessPtr(Process *) override {}
    Status status() const override { return Active; }
    void setStatus(Status) override {}
    void activate() override {}
    void suspend() override {}
    void halt() override {}
    void takeOverFrom(ThreadContext *) override {}
    void scheduleInstCountEvent(Event *, Tick) override {}
    void descheduleInstCountEvent(Event *) override {}
    Tick getCurrentInstCount() override { return 0; }
    Tick readLastActivate() override { return 0; }
    Tick readLastSuspend() override { return 0; }
    void copyArchRegs(ThreadContext *) override {}
    void clearArchRegs() override {}
    const PCStateBase &pcState() const override
    {
        static std::unique_ptr<PCStateBase> dummy;
        return *dummy;
    }
    void pcState(const PCStateBase &) override {}
    void pcStateNoRecord(const PCStateBase &) override {}

    RegVal readMiscRegNoEffect(RegIndex misc_reg) const override
    {
        return miscRegs[misc_reg];
    }
    RegVal readMiscReg(RegIndex misc_reg) override
    {
        return miscRegs[misc_reg];
    }
    void setMiscRegNoEffect(RegIndex misc_reg, RegVal val) override
    {
        miscRegs[misc_reg] = val;
    }
    void setMiscReg(RegIndex misc_reg, RegVal val) override
    {
        miscRegs[misc_reg] = val;
    }

    RegId flattenRegId(const RegId &reg_id) const override { return reg_id; }
    unsigned readStCondFailures() const override { return 0; }
    void setStCondFailures(unsigned) override {}
    void getRegFlat(const RegId &, void *) const override {}
    void *getWritableRegFlat(const RegId &) override { return nullptr; }
    void setRegFlat(const RegId &, const void *) override {}
    void htmAbortTransaction(uint64_t, HtmFailureFaultCause) override {}
    BaseHTMCheckpointPtr &getHtmCheckpointPtr() override { return htmCpt; }
    void setHtmCheckpointPtr(BaseHTMCheckpointPtr cpt) override
    {
        htmCpt = std::move(cpt);
    }
    bool schedule(PCEvent *) override { return true; }
    bool remove(PCEvent *) override { return true; }
};

class TestTranslation : public BaseMMU::Translation
{
  public:
    bool isSquashed = false;
    bool delayed = false;
    int finishCount = 0;
    Fault lastFault = NoFault;
    bool lastHasPaddr = false;
    Addr lastPaddr = 0;

    void markDelayed() override { delayed = true; }
    bool squashed() const override { return isSquashed; }
    void
    finish(const Fault &fault, const RequestPtr &req, ThreadContext *,
           BaseMMU::Mode) override
    {
        finishCount++;
        lastFault = fault;
        lastHasPaddr = req && req->hasPaddr();
        if (fault == NoFault && lastHasPaddr)
            lastPaddr = req->getPaddr();
    }
};

// Controllable ResponsePort that snapshots 64-byte PTW cache lines at request
// arrival and delivers responses only when explicitly popped by the test.
class MockWalkerMemory : public ResponsePort
{
  public:
    struct PendingRead
    {
        PacketPtr pkt;
        std::array<uint8_t, 64> data;
    };

    std::unordered_map<Addr, uint64_t> pteMem;
    std::deque<PendingRead> pending;
    size_t totalReqs = 0;

    MockWalkerMemory() : ResponsePort("mock_ptw_mem") {}

    void writePte(Addr paddr, uint64_t val) { pteMem[paddr] = val; }

    bool deliverNext()
    {
        if (pending.empty())
            return false;
        PendingRead item = pending.front();
        pending.pop_front();
        item.pkt->makeResponse();
        std::memcpy(item.pkt->getPtr<uint8_t>(), item.data.data(),
                    item.pkt->getSize());
        sendTimingResp(item.pkt);
        return true;
    }

    bool deliverBack()
    {
        if (pending.empty())
            return false;
        PendingRead item = pending.back();
        pending.pop_back();
        item.pkt->makeResponse();
        std::memcpy(item.pkt->getPtr<uint8_t>(), item.data.data(),
                    item.pkt->getSize());
        sendTimingResp(item.pkt);
        return true;
    }

    size_t drainAll(size_t max_steps = 32)
    {
        size_t count = 0;
        while (!pending.empty() && count < max_steps) {
            deliverNext();
            count++;
        }
        return count;
    }

    AddrRangeList getAddrRanges() const override
    {
        return {RangeSize(0, 1ULL << 40)};
    }

    Tick recvAtomic(PacketPtr pkt) override
    {
        fillLine(pkt->getAddr(), pkt->getSize(), pkt->getPtr<uint8_t>());
        pkt->makeResponse();
        return 0;
    }

    void recvFunctional(PacketPtr pkt) override
    {
        fillLine(pkt->getAddr(), pkt->getSize(), pkt->getPtr<uint8_t>());
        pkt->makeResponse();
    }

    bool recvTimingReq(PacketPtr pkt) override
    {
        totalReqs++;
        PendingRead item;
        item.pkt = pkt;
        item.data.fill(0);
        fillLine(pkt->getAddr(), pkt->getSize(), item.data.data());
        pending.push_back(item);
        return true;
    }

    void recvRespRetry() override {}

  private:
    void fillLine(Addr base, unsigned size, uint8_t *dst) const
    {
        std::memset(dst, 0, size);
        for (unsigned off = 0; off + 8 <= size; off += 8) {
            auto it = pteMem.find(base + off);
            if (it != pteMem.end())
                std::memcpy(dst + off, &it->second, 8);
        }
    }
};

constexpr Addr kRootL2Phys = 0x80010000ULL;
constexpr Addr kL1Phys     = 0x80020000ULL;
constexpr Addr kL0PhysA    = 0x80030000ULL;
constexpr Addr kL0PhysB    = 0x80040000ULL;

constexpr Addr kTestVa     = 0x0000000040000000ULL;
constexpr Addr kNextlineVa = kTestVa + (8ULL << PageShift);
constexpr Addr kOtherVa    = 0x0000000040010000ULL;

constexpr Addr kPpnAllowed = 0x80070ULL;
constexpr Addr kPpnOld     = 0x80100ULL;
constexpr Addr kPpnNew     = 0x80200ULL;
constexpr Addr kPpnNextOld = 0x80300ULL;
constexpr Addr kPpnNextNew = 0x80400ULL;

uint64_t
makeNonLeafPte(Addr next_table_paddr)
{
    PTE pte = 0;
    pte.v = 1;
    pte.ppn = next_table_paddr >> PageShift;
    return pte;
}

uint64_t
makeLeafPte(Addr ppn, bool global = false, bool user = false)
{
    PTE pte = 0;
    pte.v = 1;
    pte.r = 1;
    pte.w = 1;
    pte.x = 1;
    pte.u = user ? 1 : 0;
    pte.g = global ? 1 : 0;
    pte.a = 1;
    pte.d = 1;
    pte.ppn = ppn;
    return pte;
}

uint64_t
makeSv39Satp(uint16_t asid, Addr root_paddr)
{
    SATP satp = 0;
    satp.mode = AddrXlateMode::SV39;
    satp.asid = asid;
    satp.ppn = root_paddr >> PageShift;
    return satp;
}

uint64_t
makeSv39Hgatp(uint16_t vmid, Addr root_paddr)
{
    HGATP hgatp = 0;
    hgatp.mode = AddrXlateMode::SV39;
    hgatp.vmid = vmid;
    hgatp.ppn = root_paddr >> PageShift;
    return hgatp;
}

class RiscvWalkerBarrierTest : public ::testing::Test
{
  protected:
    // Saved global state restored in TearDown() before destroying `eq`.
    bool prevFullSystem = false;
    EventQueue *prevEventQueue = nullptr;
    bool hadMainEq0 = false;
    EventQueue *prevMainEq0 = nullptr;

    // Params structs live as value-initialized members declared before the
    // SimObjects so every SimObject's `const Params &_params` reference stays
    // valid throughout its lifetime and all optional pointers (e.g.
    // `power_state`) are zero-initialized.
    ClockDomainParams clkParams{};
    SystemParams sysParams{};
    PMACheckerParams pmaParams{};
    PMPParams pmpParams{};
    RiscvPagetableWalkerParams walkerParams{};
    TlbLRURPParams tlbRpParams{};
    RiscvTLBParams l2Params{};
    RiscvTLBParams l1Params{};

    std::unique_ptr<EventQueue> eq;
    std::unique_ptr<TestClockDomain> clk;
    std::unique_ptr<System> sys;
    std::unique_ptr<PMAChecker> pma;
    std::unique_ptr<PMP> pmp;
    std::unique_ptr<Walker> walker;
    std::unique_ptr<TlbLRU> tlbRp;
    std::unique_ptr<TLB> l2Tlb;
    std::unique_ptr<TLB> l1Tlb;
    std::unique_ptr<MockWalkerMemory> mem;
    MockThreadContext tc;

    void SetUp() override
    {
        prevFullSystem = FullSystem;
        prevEventQueue = curEventQueue();
        hadMainEq0 = !mainEventQueue.empty();
        prevMainEq0 = hadMainEq0 ? mainEventQueue[0] : nullptr;

        FullSystem = true;
        setupWalker(/*open_nextline=*/false);
    }

    void setupWalker(bool open_nextline, bool open_forward_pre = false,
                     bool enable_ptw_level_limit = false)
    {
        resetSimObjects();

        eq = std::make_unique<EventQueue>("test_eq");
        if (mainEventQueue.empty())
            mainEventQueue.push_back(eq.get());
        else
            mainEventQueue[0] = eq.get();
        curEventQueue(eq.get());

        clkParams = ClockDomainParams{};
        clkParams.name = "test_clk";
        clkParams.eventq_index = 0;
        clk = std::make_unique<TestClockDomain>(clkParams, 1000);

        sysParams = SystemParams{};
        sysParams.name = "test_sys";
        sysParams.eventq_index = 0;
        sys = std::make_unique<System>(sysParams);

        pmaParams = PMACheckerParams{};
        pmaParams.name = "test_pma";
        pmaParams.eventq_index = 0;
        pma = std::make_unique<PMAChecker>(pmaParams);

        pmpParams = PMPParams{};
        pmpParams.name = "test_pmp";
        pmpParams.eventq_index = 0;
        pmpParams.pmp_entries = 16;
        pmp = std::make_unique<PMP>(pmpParams);

        walkerParams = RiscvPagetableWalkerParams{};
        walkerParams.name = "test_walker";
        walkerParams.eventq_index = 0;
        walkerParams.clk_domain = clk.get();
        walkerParams.system = sys.get();
        walkerParams.pma_checker = pma.get();
        walkerParams.pmp = pmp.get();
        walkerParams.enable_l1l2_replace = true;
        walkerParams.enable_ptw_level_limit = enable_ptw_level_limit;
        walkerParams.num_squash_per_cycle = 4;
        walkerParams.open_nextline = open_nextline;
        walkerParams.ptw_level0_limit = enable_ptw_level_limit ? 1 : 6;
        walkerParams.ptw_level1_limit = enable_ptw_level_limit ? 2 : 1;
        walkerParams.ptw_level2_limit = enable_ptw_level_limit ? 2 : 1;
        walkerParams.ptw_level3_limit = 1;
        walkerParams.ptw_miss_queue_size = 40;
        walkerParams.ptw_squash = false;
        walkerParams.port_port_connection_count = 1;
        walker = std::make_unique<Walker>(walkerParams);

        tlbRpParams = TlbLRURPParams{};
        tlbRpParams.name = "test_tlb_rp";
        tlbRpParams.eventq_index = 0;
        tlbRp = std::make_unique<TlbLRU>(tlbRpParams);

        l2Params = RiscvTLBParams{};
        l2Params.name = "test_l2tlb";
        l2Params.eventq_index = 0;
        l2Params.is_dtlb = false;
        l2Params.is_L1tlb = false;
        l2Params.is_stage2 = false;
        l2Params.is_the_sharedL2 = true;
        l2Params.enable_l1_direct_compression = false;
        l2Params.size = 48;
        l2Params.l2tlb_l3_size = 16;
        l2Params.l2tlb_l2_size = 16;
        l2Params.l2tlb_l1_size = 8;
        l2Params.l2tlb_l0_size = 64;
        l2Params.l2tlb_sp_size = 16;
        l2Params.replacement_policy = tlbRp.get();
        l2Params.l2_l3_replacement_policy = tlbRp.get();
        l2Params.l2_l2_replacement_policy = tlbRp.get();
        l2Params.l2_l1_replacement_policy = tlbRp.get();
        l2Params.l2_l0_replacement_policy = tlbRp.get();
        l2Params.l2_sp_replacement_policy = tlbRp.get();
        l2Params.regulation_num = 70000;
        l2Params.arch_db = nullptr;
        l2Params.walker = nullptr;
        l2Params.pma_checker = pma.get();
        l2Params.pmp = pmp.get();
        l2Params.is_open_nextline = open_nextline;
        l2Params.forward_pre_size = 32;
        l2Params.open_forward_pre = open_forward_pre;
        l2Params.open_back_pre = false;
        l2Params.initial_back_pre_precision_value = false;
        l2Params.initial_forward_pre_precision_value = open_forward_pre;
        l2Params.next_level = nullptr;
        l2Params.entry_type = TypeTLB::unified;
        l2Tlb = std::make_unique<TLB>(l2Params);

        l1Params = l2Params;
        l1Params.name = "test_l1tlb";
        l1Params.is_dtlb = true;
        l1Params.is_L1tlb = true;
        l1Params.is_stage2 = false;
        l1Params.is_the_sharedL2 = false;
        l1Params.walker = walker.get();
        l1Params.next_level = l2Tlb.get();
        l1Params.entry_type = TypeTLB::data;
        l1Tlb = std::make_unique<TLB>(l1Params);

        mem = std::make_unique<MockWalkerMemory>();
        walker->getPort("port", InvalidPortID).bind(*mem);

        tc.reset();
        tc.setMiscReg(MISCREG_SATP, makeSv39Satp(/*asid=*/1, kRootL2Phys));
    }

    void resetSimObjects()
    {
        l1Tlb.reset();
        l2Tlb.reset();
        tlbRp.reset();
        walker.reset();
        mem.reset();
        pmp.reset();
        pma.reset();
        sys.reset();
        clk.reset();
        eq.reset();
    }

    void mapSv39(Addr root_phys, Addr l1_phys, Addr l0_phys, Addr va,
                 Addr ppn, bool global = false, bool user = false)
    {
        const Addr vpn2 = (va >> 30) & 0x1ff;
        const Addr vpn1 = (va >> 21) & 0x1ff;
        const Addr vpn0 = (va >> 12) & 0x1ff;
        mem->writePte(root_phys + vpn2 * 8, makeNonLeafPte(l1_phys));
        mem->writePte(l1_phys + vpn1 * 8, makeNonLeafPte(l0_phys));
        mem->writePte(l0_phys + vpn0 * 8, makeLeafPte(ppn, global, user));
    }

    // Allow physical addresses in [0, 0x80080000) (covering page tables and
    // kPpnAllowed) while denying target PAs >= 0x80080000 (kPpnOld, kPpnNew).
    void configurePmpAllowOnlyPageTables()
    {
        constexpr Addr kAllowTop = 0x80080000ULL;
        constexpr uint8_t kPmpTorRwx = (1u << 3) | 0x7u;
        pmp->pmpUpdateAddr(0, kAllowTop >> 2);
        pmp->pmpUpdateCfg(0, kPmpTorRwx);
    }

    RequestPtr makeReq(Addr va, Addr pc = 0x1000)
    {
        return std::make_shared<Request>(va, 8, 0, 0, pc, 0);
    }

    void TearDown() override
    {
        servicePendingEvents();
        l1Tlb.reset();
        l2Tlb.reset();
        tlbRp.reset();
        walker.reset();
        mem.reset();
        pmp.reset();
        pma.reset();
        sys.reset();
        clk.reset();

        curEventQueue(prevEventQueue);
        if (hadMainEq0) {
            mainEventQueue[0] = prevMainEq0;
        } else if (!mainEventQueue.empty() && mainEventQueue[0] == eq.get()) {
            mainEventQueue.pop_back();
        }
        FullSystem = prevFullSystem;
        eq.reset();
    }

    void servicePendingEvents()
    {
        while (eq && !eq->empty()) {
            eq->setCurTick(eq->nextTick());
            eq->serviceOne();
        }
    }
};

TEST_F(RiscvWalkerBarrierTest, RejectsStaleLeafPteSameAsid)
{
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);

    auto req = makeReq(kTestVa);
    TestTranslation trans;
    l1Tlb->translateTiming(req, &tc, &trans, BaseMMU::Read);

    // Deliver L2 and L1 so L0 read is in flight with stale kPpnOld snapshot.
    ASSERT_EQ(mem->pending.size(), 1u);
    ASSERT_TRUE(mem->deliverNext()); // L2 -> issues L1
    ASSERT_EQ(mem->pending.size(), 1u);
    ASSERT_TRUE(mem->deliverNext()); // L1 -> issues L0
    ASSERT_EQ(mem->pending.size(), 1u);

    // Update page table to kPpnNew and issue same-ASID sfence.vma.
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnNew);
    l1Tlb->demapPage(kTestVa, /*asid=*/1);

    // Deliver stale L0 response: must be rejected and retried, never refilling
    // stale kPpnOld into L1 or L2.
    ASSERT_TRUE(mem->deliverNext());
    EXPECT_EQ(trans.finishCount, 0);
    EXPECT_EQ(l1Tlb->lookup(kTestVa, 1, BaseMMU::Read, true, false, direct),
              nullptr);
    EXPECT_EQ(l2Tlb->lookupL2TLB(kTestVa, 1, BaseMMU::Read, true, L_L2L0,
                                 false, direct),
              nullptr);

    // Drain the retried walk and verify it resolves to kPpnNew.
    ASSERT_GT(mem->pending.size(), 0u);
    mem->drainAll();
    EXPECT_EQ(trans.finishCount, 1);
    EXPECT_EQ(trans.lastFault, NoFault);
    EXPECT_EQ(trans.lastPaddr, kPpnNew << PageShift);
}

TEST_F(RiscvWalkerBarrierTest, RejectsStaleIntermediatePteSameAsid)
{
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);

    auto req = makeReq(kTestVa);
    TestTranslation trans;
    l1Tlb->translateTiming(req, &tc, &trans, BaseMMU::Read);

    ASSERT_EQ(mem->pending.size(), 1u);
    ASSERT_TRUE(mem->deliverNext()); // L2 -> issues L1 (holds L0PhysA)
    ASSERT_EQ(mem->pending.size(), 1u);

    // Switch L1 entry to point to kL0PhysB -> kPpnNew, then sfence.vma.
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysB, kTestVa, kPpnNew);
    l1Tlb->demapPage(kTestVa, /*asid=*/1);

    // Deliver stale L1 response: intermediate L1 PTE pointing to kL0PhysA must
    // NOT be written to L2 TLB.
    ASSERT_TRUE(mem->deliverNext());
    EXPECT_EQ(trans.finishCount, 0);
    auto *l2l1 = l2Tlb->lookupL2TLB(kTestVa, 1, BaseMMU::Read, true, L_L2L1,
                                    false, direct);
    if (l2l1) {
        EXPECT_NE(l2l1->pte.ppn, kL0PhysA >> PageShift);
    }

    mem->drainAll();
    EXPECT_EQ(trans.finishCount, 1);
    EXPECT_EQ(trans.lastFault, NoFault);
    EXPECT_EQ(trans.lastPaddr, kPpnNew << PageShift);
}

TEST_F(RiscvWalkerBarrierTest, DifferentAsidBarrierConservativelyRetries)
{
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);

    auto req = makeReq(kTestVa);
    TestTranslation trans;
    l1Tlb->translateTiming(req, &tc, &trans, BaseMMU::Read);

    ASSERT_TRUE(mem->deliverNext()); // L2
    ASSERT_TRUE(mem->deliverNext()); // L1 -> L0 in flight

    const uint64_t gen_before = l2Tlb->getTranslationGen();
    // sfence.vma for a different ASID (2 != 1) still advances shared gen.
    l1Tlb->demapPage(kTestVa, /*asid=*/2);
    EXPECT_GT(l2Tlb->getTranslationGen(), gen_before);

    // Stale L0 response is rejected and live requestor retries cleanly.
    ASSERT_TRUE(mem->deliverNext());
    EXPECT_EQ(trans.finishCount, 0);
    EXPECT_EQ(l1Tlb->lookup(kTestVa, 1, BaseMMU::Read, true, false, direct),
              nullptr);

    mem->drainAll();
    EXPECT_EQ(trans.finishCount, 1);
    EXPECT_EQ(trans.lastFault, NoFault);
    EXPECT_EQ(trans.lastPaddr, kPpnOld << PageShift);
}

TEST_F(RiscvWalkerBarrierTest, RejectsStaleGlobalMappingAcrossSfence)
{
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld, /*global=*/true);

    auto req = makeReq(kTestVa);
    TestTranslation trans;
    l1Tlb->translateTiming(req, &tc, &trans, BaseMMU::Read);

    ASSERT_TRUE(mem->deliverNext()); // L2
    ASSERT_TRUE(mem->deliverNext()); // L1 -> L0 (global=true, kPpnOld)

    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnNew, /*global=*/true);
    l1Tlb->demapPage(0, 0); // Global sfence.vma x0, x0

    ASSERT_TRUE(mem->deliverNext());
    EXPECT_EQ(trans.finishCount, 0);
    EXPECT_EQ(l1Tlb->lookup(kTestVa, 1, BaseMMU::Read, true, false, direct),
              nullptr);

    mem->drainAll();
    EXPECT_EQ(trans.finishCount, 1);
    EXPECT_EQ(trans.lastFault, NoFault);
    EXPECT_EQ(trans.lastPaddr, kPpnNew << PageShift);
}

TEST_F(RiscvWalkerBarrierTest, RejectsCoalescingAcrossTranslationBarrier)
{
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);

    auto req1 = makeReq(kTestVa, 0x1000);
    TestTranslation trans1;
    l1Tlb->translateTiming(req1, &tc, &trans1, BaseMMU::Read);

    ASSERT_TRUE(mem->deliverNext()); // L2
    ASSERT_TRUE(mem->deliverNext()); // L1 -> L0 for walk1 is in flight
    ASSERT_EQ(mem->pending.size(), 1u);

    // Update mapping and advance generation barrier.
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnNew);
    l1Tlb->demapPage(0, 0);

    // Second request for the same VA after the barrier must NOT coalesce into
    // walk1; it must launch a fresh walk.
    const size_t reqs_before = mem->totalReqs;
    auto req2 = makeReq(kTestVa, 0x1004);
    TestTranslation trans2;
    l1Tlb->translateTiming(req2, &tc, &trans2, BaseMMU::Read);
    EXPECT_GT(mem->totalReqs, reqs_before);

    // Deliver stale response for walk1, then drain all remaining responses and
    // any delayed L2 hits.
    mem->drainAll();
    servicePendingEvents();
    mem->drainAll();
    servicePendingEvents();

    EXPECT_EQ(trans1.finishCount, 1);
    EXPECT_EQ(trans1.lastFault, NoFault);
    EXPECT_EQ(trans1.lastPaddr, kPpnNew << PageShift);

    EXPECT_EQ(trans2.finishCount, 1);
    EXPECT_EQ(trans2.lastFault, NoFault);
    EXPECT_EQ(trans2.lastPaddr, kPpnNew << PageShift);
}

TEST_F(RiscvWalkerBarrierTest, RejectsStaleDelayedL2HitCallbackAndNullCallback)
{
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);

    // Construct a resident L2 entry snapshot for kPpnOld under current gen.
    TlbEntry old_entry;
    old_entry.vaddr = kTestVa;
    old_entry.paddr = kPpnOld;
    old_entry.logBytes = PageShift;
    old_entry.level = 0;
    old_entry.asid = 1;
    old_entry.pte = makeLeafPte(kPpnOld);
    old_entry.translateMode = direct;

    auto req_live = makeReq(kTestVa, 0x2000);
    auto req_squashed = makeReq(kTestVa, 0x2004);
    auto req_null = makeReq(kTestVa, 0x2008);

    TestTranslation trans_live;
    TestTranslation trans_squashed;
    trans_squashed.isSquashed = true;

    const auto ctx = l1Tlb->captureTranslationContext(&tc, req_live,
                                                      BaseMMU::Read);
    walker->doL2TLBHitSchedule(*l1Tlb, req_live, &tc, &trans_live,
                               BaseMMU::Read, kPpnOld << PageShift, old_entry,
                               direct, ctx, 1);
    walker->doL2TLBHitSchedule(*l1Tlb, req_squashed, &tc, &trans_squashed,
                               BaseMMU::Read, kPpnOld << PageShift, old_entry,
                               direct, ctx, 1);
    walker->doL2TLBHitSchedule(*l1Tlb, req_null, &tc, nullptr, BaseMMU::Read,
                               kPpnOld << PageShift, old_entry, direct, ctx,
                               1);

    // Remap and invalidate before the delayed L2 hit event fires.
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnNew);
    l1Tlb->demapPage(kTestVa, /*asid=*/1);

    // Fire doL2TLBHitEvent:
    // - null-callback hit must NOT refill L1 with stale kPpnOld;
    // - squashed hit must finish cleanly without starting a retry walk;
    // - live hit must retry and walk the new mapping.
    servicePendingEvents();

    EXPECT_EQ(l1Tlb->lookup(kTestVa, 1, BaseMMU::Read, true, false, direct),
              nullptr);
    EXPECT_EQ(trans_squashed.finishCount, 1);
    EXPECT_EQ(trans_squashed.lastFault, NoFault);
    EXPECT_EQ(trans_live.finishCount, 0);
    ASSERT_GT(mem->pending.size(), 0u);

    mem->drainAll();
    EXPECT_EQ(trans_live.finishCount, 1);
    EXPECT_EQ(trans_live.lastFault, NoFault);
    EXPECT_EQ(trans_live.lastPaddr, kPpnNew << PageShift);
}

TEST_F(RiscvWalkerBarrierTest, BlocksStaleNextlinePrefetchAfterBarrier)
{
    setupWalker(/*open_nextline=*/true);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kNextlineVa, kPpnNextOld);

    auto req = makeReq(kTestVa, 0x3000);
    TestTranslation trans;
    l1Tlb->translateTiming(req, &tc, &trans, BaseMMU::Read);

    // Deliver L2, L1, and L0: demand translation finishes and walker issues
    // next-line prefetch read for kNextlineVa's PTE line.
    ASSERT_TRUE(mem->deliverNext()); // L2
    ASSERT_TRUE(mem->deliverNext()); // L1
    ASSERT_TRUE(mem->deliverNext()); // L0 -> finishes trans, issues nextline

    EXPECT_EQ(trans.finishCount, 1);
    EXPECT_EQ(trans.lastFault, NoFault);
    EXPECT_EQ(trans.lastPaddr, kPpnOld << PageShift);
    ASSERT_EQ(mem->pending.size(), 1u);

    // Remap nextline page and execute sfence.vma before nextline response.
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kNextlineVa, kPpnNextNew);
    l1Tlb->demapPage(0, 0);

    // Deliver stale nextline response: must be dropped without inserting into
    // L2 TLB and without touching the already-finished demand callback.
    ASSERT_TRUE(mem->deliverNext());
    EXPECT_EQ(trans.finishCount, 1);
    EXPECT_EQ(l2Tlb->lookupL2TLB(kNextlineVa, 1, BaseMMU::Read, true, L_L2L0,
                                 false, direct),
              nullptr);
}

TEST_F(RiscvWalkerBarrierTest, RejectsCoalescingIntoNextlineOnlyState)
{
    setupWalker(/*open_nextline=*/true);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kNextlineVa, kPpnNextOld);

    auto req = makeReq(kTestVa, 0x3100);
    TestTranslation trans;
    l1Tlb->translateTiming(req, &tc, &trans, BaseMMU::Read);

    ASSERT_TRUE(mem->deliverNext()); // L2
    ASSERT_TRUE(mem->deliverNext()); // L1
    ASSERT_TRUE(mem->deliverNext()); // L0 -> finishes trans, issues nextline
    ASSERT_EQ(mem->pending.size(), 1u);

    // While nextline is in flight, a fresh request for kTestVa must NOT
    // coalesce into the nextline-only WalkerState.
    auto req_probe = makeReq(kTestVa, 0x3104);
    TestTranslation trans_probe;
    auto [coalesced, coal_fault] = walker->tryCoalesce(
        *l1Tlb, &tc, &trans_probe, req_probe, BaseMMU::Read, false, 1, false,
        false);
    EXPECT_FALSE(coalesced);
    EXPECT_EQ(coal_fault, NoFault);

    mem->drainAll();
}

TEST_F(RiscvWalkerBarrierTest,
       DropsStaleHardwarePrefetchWithoutTouchingInheritedCallback)
{
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);

    auto req = makeReq(kTestVa, 0x4000);
    req->setForwardPreVaddr(kTestVa);
    TestTranslation inherited_trans;

    // Mimic a direct walker->start call passing a non-null callback into a
    // hardware forward-prefetch walk.
    Fault fault = walker->start(*l1Tlb, 0, &tc, &inherited_trans, req,
                                BaseMMU::Read, /*from_forward_pre_req=*/true,
                                /*from_back_pre_req=*/false, 2, false, 1);
    EXPECT_EQ(fault, NoFault);
    ASSERT_EQ(mem->pending.size(), 1u);

    // Invalidate while prefetch walk is in flight and deliver stale response.
    l1Tlb->demapPage(0, 0);
    ASSERT_TRUE(mem->deliverNext());

    // Inherited callback must never be finished or retried, and no stale PTE
    // may be inserted.
    EXPECT_EQ(inherited_trans.finishCount, 0);
    EXPECT_EQ(mem->pending.size(), 0u);
    EXPECT_EQ(l1Tlb->lookup(kTestVa, 1, BaseMMU::Read, true, false, direct),
              nullptr);
    EXPECT_EQ(l2Tlb->lookupL2TLB(kTestVa, 1, BaseMMU::Read, true, L_L2L0,
                                 false, direct),
              nullptr);
}

TEST_F(RiscvWalkerBarrierTest, RejectsStaleWalkAcrossSatpSwitch)
{
    constexpr Addr kRootL2PhysB = 0x80050000ULL;
    constexpr Addr kL1PhysB     = 0x80060000ULL;

    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);
    mapSv39(kRootL2PhysB, kL1PhysB, kL0PhysB, kTestVa, kPpnNew);

    auto req = makeReq(kTestVa, 0x5000);
    TestTranslation trans;
    l1Tlb->translateTiming(req, &tc, &trans, BaseMMU::Read);

    ASSERT_TRUE(mem->deliverNext()); // L2 under root A
    ASSERT_TRUE(mem->deliverNext()); // L1 under root A -> L0 in flight

    // MockThreadContext has no ISA object attached, so we invoke the exact
    // two effects performed by ISA::setMiscReg(MISCREG_SATP) in
    // src/arch/riscv/isa.cc (flushTLBs() -> TLB::flushAll() + SATP update).
    l1Tlb->flushAll();
    l2Tlb->flushAll();
    tc.setMiscReg(MISCREG_SATP, makeSv39Satp(/*asid=*/3, kRootL2PhysB));

    // Deliver stale L0 response from root A: must be rejected and retried
    // under root B / ASID 3.
    ASSERT_TRUE(mem->deliverNext());
    EXPECT_EQ(trans.finishCount, 0);
    EXPECT_EQ(l1Tlb->lookup(kTestVa, 1, BaseMMU::Read, true, false, direct),
              nullptr);

    mem->drainAll();
    EXPECT_EQ(trans.finishCount, 1);
    EXPECT_EQ(trans.lastFault, NoFault);
    EXPECT_EQ(trans.lastPaddr, kPpnNew << PageShift);
}

TEST_F(RiscvWalkerBarrierTest,
       RetriesStaleSingleStageWalkWhenHsSwitchesSatpToBareWithPagedGuest)
{
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);

    // Keep guest VSATP/HGATP in Sv39 paging mode while executing in HS mode
    // (V=0, PRV_S).
    tc.setMiscReg(MISCREG_VIRMODE, 0);
    tc.setMiscReg(MISCREG_PRV, PRV_S);
    tc.setMiscReg(MISCREG_VSATP, makeSv39Satp(/*asid=*/5, kRootL2Phys));
    tc.setMiscReg(MISCREG_HGATP, makeSv39Hgatp(/*vmid=*/2, kRootL2Phys));

    auto req = makeReq(kTestVa, 0x6000);
    TestTranslation trans;
    l1Tlb->translateTiming(req, &tc, &trans, BaseMMU::Read);

    ASSERT_TRUE(mem->deliverNext()); // L2
    ASSERT_TRUE(mem->deliverNext()); // L1 -> L0 in flight

    // HS switches SATP back to Bare while guest VSATP/HGATP stay Sv39.
    l1Tlb->flushAll();
    l2Tlb->flushAll();
    tc.setMiscReg(MISCREG_SATP, 0);

    // Deliver stale L0 response: retry must NOT misroute into
    // doTwoStageTranslate() with virt == 0 (which leaves req without paddr
    // and crashes on getPaddr()); instead it must pass through to PA == VA.
    ASSERT_TRUE(mem->deliverNext());
    EXPECT_EQ(trans.finishCount, 1);
    EXPECT_EQ(trans.lastFault, NoFault);
    EXPECT_TRUE(req->hasPaddr());
    EXPECT_EQ(req->getPaddr(), kTestVa);
    EXPECT_EQ(trans.lastPaddr, kTestVa);
}

TEST_F(RiscvWalkerBarrierTest,
       HandlesFinalPmpDenyForDemandAndCoalescedRequestsWithoutLeak)
{
    setupWalker(/*open_nextline=*/false, /*open_forward_pre=*/false,
                /*enable_ptw_level_limit=*/true);
    configurePmpAllowOnlyPageTables();
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kOtherVa, kPpnAllowed);

    auto req1 = makeReq(kTestVa, 0x7000);
    auto req2 = makeReq(kTestVa + 8, 0x7004);
    TestTranslation trans1;
    TestTranslation trans2;

    l1Tlb->translateTiming(req1, &tc, &trans1, BaseMMU::Read);
    const size_t reqs_after_first = mem->totalReqs;
    l1Tlb->translateTiming(req2, &tc, &trans2, BaseMMU::Read);
    // req2 coalesced into req1's walk rather than queuing in ptwMissQueue.
    EXPECT_EQ(mem->totalReqs, reqs_after_first);
    EXPECT_FALSE(walker->hasPendingPtwMiss());

    mem->drainAll();

    // Both requestors must receive exactly one PMP fault callback, neither L1
    // nor L2 may cache the rejected entry, and the WalkerState + PTW level
    // slot must be released cleanly.
    EXPECT_EQ(trans1.finishCount, 1);
    EXPECT_NE(trans1.lastFault, NoFault);
    EXPECT_EQ(trans2.finishCount, 1);
    EXPECT_NE(trans2.lastFault, NoFault);
    EXPECT_EQ(l1Tlb->lookup(kTestVa, 1, BaseMMU::Read, true, false, direct),
              nullptr);
    EXPECT_EQ(l2Tlb->lookupL2TLB(kTestVa, 1, BaseMMU::Read, true, L_L2L0,
                                 false, direct),
              nullptr);
    EXPECT_TRUE(walker->canStartPtwLevel(0, false, false, false));

    // Verify a follow-up walk on an allowed page completes cleanly.
    auto req_ok = makeReq(kOtherVa, 0x7008);
    TestTranslation trans_ok;
    l1Tlb->translateTiming(req_ok, &tc, &trans_ok, BaseMMU::Read);
    mem->drainAll();
    EXPECT_EQ(trans_ok.finishCount, 1);
    EXPECT_EQ(trans_ok.lastFault, NoFault);
    EXPECT_EQ(trans_ok.lastPaddr, kPpnAllowed << PageShift);
}

TEST_F(RiscvWalkerBarrierTest,
       HandlesFinalPmpDenyForHardwarePrefetchWithCoalescedDemand)
{
    setupWalker(/*open_nextline=*/false, /*open_forward_pre=*/false,
                /*enable_ptw_level_limit=*/true);
    configurePmpAllowOnlyPageTables();
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);

    auto pre_req = makeReq(kTestVa, 0x7100);
    pre_req->setForwardPreVaddr(kTestVa);
    TestTranslation pre_trans;
    Fault fault = walker->start(*l1Tlb, 0, &tc, &pre_trans, pre_req,
                                BaseMMU::Read, /*from_forward_pre_req=*/true,
                                /*from_back_pre_req=*/false, 2, false, 1);
    ASSERT_EQ(fault, NoFault);
    ASSERT_EQ(mem->pending.size(), 1u);

    // Coalesce a real demand request onto the in-flight hardware prefetch.
    const size_t reqs_before = mem->totalReqs;
    auto demand_req = makeReq(kTestVa + 8, 0x7104);
    TestTranslation demand_trans;
    l1Tlb->translateTiming(demand_req, &tc, &demand_trans, BaseMMU::Read);
    EXPECT_EQ(mem->totalReqs, reqs_before);

    mem->drainAll();

    // Real coalesced demand must receive its PMP fault callback; prefetch
    // callback remains untouched and WalkerState retires cleanly.
    EXPECT_EQ(pre_trans.finishCount, 0);
    EXPECT_EQ(demand_trans.finishCount, 1);
    EXPECT_NE(demand_trans.lastFault, NoFault);
    EXPECT_EQ(l1Tlb->lookup(kTestVa, 1, BaseMMU::Read, true, false, direct),
              nullptr);
    EXPECT_EQ(l2Tlb->lookupL2TLB(kTestVa, 1, BaseMMU::Read, true, L_L2L0,
                                 false, direct),
              nullptr);
    EXPECT_TRUE(walker->canStartPtwLevel(0, false, false, false));
}

TEST_F(RiscvWalkerBarrierTest,
       HandlesFinalPmpDenyWithNextlineEnabledWithoutAssertOrInsert)
{
    setupWalker(/*open_nextline=*/true, /*open_forward_pre=*/false,
                /*enable_ptw_level_limit=*/true);
    configurePmpAllowOnlyPageTables();
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kNextlineVa, kPpnAllowed);

    auto req = makeReq(kTestVa, 0x7200);
    TestTranslation trans;
    l1Tlb->translateTiming(req, &tc, &trans, BaseMMU::Read);

    mem->drainAll();

    // Must not hit assert(mainFault == NoFault), must deliver PMP fault, must
    // not insert the denied entry, and must retire the WalkerState cleanly.
    EXPECT_EQ(trans.finishCount, 1);
    EXPECT_NE(trans.lastFault, NoFault);
    EXPECT_EQ(l1Tlb->lookup(kTestVa, 1, BaseMMU::Read, true, false, direct),
              nullptr);
    EXPECT_EQ(l2Tlb->lookupL2TLB(kTestVa, 1, BaseMMU::Read, true, L_L2L0,
                                 false, direct),
              nullptr);
    EXPECT_TRUE(walker->canStartPtwLevel(0, false, false, false));
}

TEST_F(RiscvWalkerBarrierTest,
       DelayedL2HitWithForwardPrefetchRetriesAcrossBarrierIntoNextline)
{
    setupWalker(/*open_nextline=*/true, /*open_forward_pre=*/true);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kNextlineVa, kPpnNextOld);

    // Pre-populate the full 8-PTE L2 L0 line for kTestVa (so the demand misses
    // L1 and takes the delayed L2 hit path) and the full 8-PTE L2 L1 line
    // covering kNextlineVa (so doTranslate invokes sendPreHitOnHitRequest for
    // the forward prefetch block).
    for (unsigned i = 0; i < l2tlbLineSize; i++) {
        TlbEntry l2_l0_entry;
        l2_l0_entry.vaddr = kTestVa + (static_cast<Addr>(i) << PageShift);
        l2_l0_entry.paddr = kPpnOld + i;
        l2_l0_entry.logBytes = PageShift;
        l2_l0_entry.level = 0;
        l2_l0_entry.asid = 1;
        l2_l0_entry.pte = makeLeafPte(kPpnOld + i);
        l2_l0_entry.translateMode = direct;
        l1Tlb->L2TLBInsert(l2_l0_entry.vaddr, l2_l0_entry, 0, L_L2L0, i,
                           false, direct);
    }

    const Addr l1_block_base =
        kNextlineVa & ~mask(PageShift + LEVEL_BITS + L2TLB_BLK_OFFSET);
    for (unsigned i = 0; i < l2tlbLineSize; i++) {
        TlbEntry l2_l1_entry;
        l2_l1_entry.vaddr =
            l1_block_base + (static_cast<Addr>(i) << (PageShift + LEVEL_BITS));
        l2_l1_entry.paddr = kL0PhysA >> PageShift;
        l2_l1_entry.logBytes = PageShift + LEVEL_BITS;
        l2_l1_entry.level = 1;
        l2_l1_entry.asid = 1;
        l2_l1_entry.pte = makeNonLeafPte(kL0PhysA);
        l2_l1_entry.translateMode = direct;
        l1Tlb->L2TLBInsert(l2_l1_entry.vaddr, l2_l1_entry, 1, L_L2L1, i,
                           false, direct);
    }

    auto req = makeReq(kTestVa, 0x8000);
    TestTranslation trans;
    l1Tlb->translateTiming(req, &tc, &trans, BaseMMU::Read);

    // Confirm sendPreHitOnHitRequest actually fired for the forward block
    // without polluting the demand Request's forward prefetch flag.
    EXPECT_NE(l2Tlb->lookupForwardPre(kNextlineVa, 1, /*hidden=*/true),
              nullptr);
    EXPECT_FALSE(req->get_forward_pre_tlb());

    // Remap and invalidate before the delayed L2 hit fires.
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnNew);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kNextlineVa, kPpnNextNew);
    l1Tlb->demapPage(0, 0);

    // Fire dol2TLBHit -> retries req -> fresh single-stage walk triggers
    // nextline -> must NOT panic on r.fromForwardPreReq !=
    // r.req->get_forward_pre_tlb().
    servicePendingEvents();
    mem->drainAll();
    servicePendingEvents();
    mem->drainAll();

    EXPECT_EQ(trans.finishCount, 1);
    EXPECT_EQ(trans.lastFault, NoFault);
    EXPECT_EQ(trans.lastPaddr, kPpnNew << PageShift);
}

TEST_F(RiscvWalkerBarrierTest,
       RevalidatesEachCoalescedSingleStageRequestorContextBeforeDelivery)
{
    // Map a User page (U=1) so S-mode access depends on STATUS.sum.
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld,
            /*global=*/false, /*user=*/true);

    STATUS sum_on = 0;
    sum_on.sum = 1;
    tc.setMiscReg(MISCREG_STATUS, sum_on);

    MockThreadContext tc2;
    tc2.setThreadId(1);
    tc2.setContextId(1);
    tc2.setMiscReg(MISCREG_SATP, makeSv39Satp(/*asid=*/1, kRootL2Phys));
    tc2.setMiscReg(MISCREG_STATUS, sum_on);

    auto req1 = makeReq(kTestVa, 0x9000);
    auto req2 = makeReq(kTestVa + 8, 0x9004);
    TestTranslation trans1;
    TestTranslation trans2;

    l1Tlb->translateTiming(req1, &tc, &trans1, BaseMMU::Read);
    const size_t reqs_after_first = mem->totalReqs;
    l1Tlb->translateTiming(req2, &tc2, &trans2, BaseMMU::Read);
    EXPECT_EQ(mem->totalReqs, reqs_after_first);

    ASSERT_TRUE(mem->deliverNext()); // L2
    ASSERT_TRUE(mem->deliverNext()); // L1 -> L0 in flight

    // Only tc2 clears STATUS.sum (no sfence.vma); tc retains SUM=1.
    STATUS sum_off = 0;
    sum_off.sum = 0;
    tc2.setMiscReg(MISCREG_STATUS, sum_off);

    ASSERT_TRUE(mem->deliverNext()); // L0 finishes walk
    mem->drainAll();
    servicePendingEvents();

    // tc (SUM=1) succeeds with kPpnOld, while tc2 (SUM=0) must be re-validated
    // and fault on the U=1 page instead of receiving a stale NoFault.
    EXPECT_EQ(trans1.finishCount, 1);
    EXPECT_EQ(trans1.lastFault, NoFault);
    EXPECT_EQ(trans1.lastPaddr, kPpnOld << PageShift);

    EXPECT_EQ(trans2.finishCount, 1);
    EXPECT_NE(trans2.lastFault, NoFault);
}

TEST_F(RiscvWalkerBarrierTest,
       RevalidatesEachCoalescedSingleStageRequestorContextWithNextline)
{
    setupWalker(/*open_nextline=*/true);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld,
            /*global=*/false, /*user=*/true);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kNextlineVa, kPpnNextOld,
            /*global=*/false, /*user=*/true);

    STATUS sum_on = 0;
    sum_on.sum = 1;
    tc.setMiscReg(MISCREG_STATUS, sum_on);

    MockThreadContext tc2;
    tc2.setThreadId(1);
    tc2.setContextId(1);
    tc2.setMiscReg(MISCREG_SATP, makeSv39Satp(/*asid=*/1, kRootL2Phys));
    tc2.setMiscReg(MISCREG_STATUS, sum_on);

    auto req1 = makeReq(kTestVa, 0x9100);
    auto req2 = makeReq(kTestVa + 8, 0x9104);
    TestTranslation trans1;
    TestTranslation trans2;

    l1Tlb->translateTiming(req1, &tc, &trans1, BaseMMU::Read);
    const size_t reqs_after_first = mem->totalReqs;
    l1Tlb->translateTiming(req2, &tc2, &trans2, BaseMMU::Read);
    EXPECT_EQ(mem->totalReqs, reqs_after_first);

    ASSERT_TRUE(mem->deliverNext()); // L2
    ASSERT_TRUE(mem->deliverNext()); // L1 -> L0 in flight

    // Only tc2 clears STATUS.sum while nextline path will trigger on L0.
    STATUS sum_off = 0;
    sum_off.sum = 0;
    tc2.setMiscReg(MISCREG_STATUS, sum_off);

    ASSERT_TRUE(mem->deliverNext()); // L0 finishes demands, launches nextline
    ASSERT_EQ(mem->pending.size(), 1u);

    EXPECT_EQ(trans1.finishCount, 1);
    EXPECT_EQ(trans1.lastFault, NoFault);
    EXPECT_EQ(trans1.lastPaddr, kPpnOld << PageShift);

    EXPECT_EQ(trans2.finishCount, 1);
    EXPECT_NE(trans2.lastFault, NoFault);

    // Drain the in-flight nextline read cleanly.
    mem->drainAll();
    EXPECT_EQ(trans1.finishCount, 1);
    EXPECT_EQ(trans2.finishCount, 1);
}

TEST_F(RiscvWalkerBarrierTest,
       RejectsL0ReadCoalescingAcrossTranslationBarrier)
{
    constexpr Addr kSameL0LineVa = kTestVa + (1ULL << PageShift);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kSameL0LineVa, kPpnNextOld);

    auto req1 = makeReq(kTestVa, 0xa000);
    TestTranslation trans1;
    l1Tlb->translateTiming(req1, &tc, &trans1, BaseMMU::Read);

    ASSERT_TRUE(mem->deliverNext()); // Walk 1 L2
    ASSERT_TRUE(mem->deliverNext()); // Walk 1 L1 -> Walk 1 L0 in flight
    ASSERT_EQ(mem->pending.size(), 1u);

    // Remap both entries in the same 64B L0 cache line and execute sfence.vma.
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnNew);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kSameL0LineVa, kPpnNextNew);
    l1Tlb->demapPage(0, 0);

    // Post-barrier walk for a neighbor VA in the same 64B L0 cache line must
    // NOT coalesce onto Walk 1's pre-barrier L0 read in l0ReadGroups.
    auto req2 = makeReq(kSameL0LineVa, 0xa004);
    TestTranslation trans2;
    l1Tlb->translateTiming(req2, &tc, &trans2, BaseMMU::Read);
    ASSERT_EQ(mem->pending.size(), 2u); // [Walk 1 L0, Walk 2 L2]

    ASSERT_TRUE(mem->deliverBack()); // Walk 2 L2 -> pushes Walk 2 L1
    ASSERT_TRUE(mem->deliverBack()); // Walk 2 L1 -> must issue fresh Walk 2 L0
    EXPECT_EQ(mem->pending.size(), 2u);

    // Deliver Walk 1's stale pre-barrier L0 response first, then drain all.
    ASSERT_TRUE(mem->deliverNext());
    mem->drainAll();
    servicePendingEvents();
    mem->drainAll();

    EXPECT_EQ(trans1.finishCount, 1);
    EXPECT_EQ(trans1.lastFault, NoFault);
    EXPECT_EQ(trans1.lastPaddr, kPpnNew << PageShift);

    EXPECT_EQ(trans2.finishCount, 1);
    EXPECT_EQ(trans2.lastFault, NoFault);
    EXPECT_EQ(trans2.lastPaddr, kPpnNextNew << PageShift);
}

TEST_F(RiscvWalkerBarrierTest,
       RejectsCoalescedL0ReadGroupAcrossTranslationBarrier)
{
    constexpr Addr kSameL0LineVa = kTestVa + (1ULL << PageShift);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kSameL0LineVa, kPpnNextOld);

    auto req1 = makeReq(kTestVa, 0xa100);
    TestTranslation trans1;
    l1Tlb->translateTiming(req1, &tc, &trans1, BaseMMU::Read);

    ASSERT_TRUE(mem->deliverNext()); // Walk 1 L2
    ASSERT_TRUE(mem->deliverNext()); // Walk 1 L1 -> Walk 1 L0 in flight
    ASSERT_EQ(mem->pending.size(), 1u);

    // Before any barrier, Walk 2 in the same generation hits Walk 1's cached
    // L1 entry in L2 TLB, enters L0 directly, and coalesces onto Walk 1's
    // in-flight 64B L0 read in l0ReadGroups without issuing a new memory read.
    const size_t reqs_before_second = mem->totalReqs;
    auto req2 = makeReq(kSameL0LineVa, 0xa104);
    TestTranslation trans2;
    l1Tlb->translateTiming(req2, &tc, &trans2, BaseMMU::Read);
    EXPECT_EQ(mem->totalReqs, reqs_before_second);
    EXPECT_EQ(mem->pending.size(), 1u);

    // Now remap both PTEs and execute sfence.vma while the coalesced L0 group
    // is still in flight.
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnNew);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kSameL0LineVa, kPpnNextNew);
    l1Tlb->demapPage(0, 0);

    // Both leader and waiter must reject the stale response and retry cleanly.
    mem->drainAll();
    servicePendingEvents();
    mem->drainAll();

    EXPECT_EQ(trans1.finishCount, 1);
    EXPECT_EQ(trans1.lastFault, NoFault);
    EXPECT_EQ(trans1.lastPaddr, kPpnNew << PageShift);

    EXPECT_EQ(trans2.finishCount, 1);
    EXPECT_EQ(trans2.lastFault, NoFault);
    EXPECT_EQ(trans2.lastPaddr, kPpnNextNew << PageShift);
}

TEST_F(RiscvWalkerBarrierTest,
       RechecksPmpWhenFinalL1TranslatePaddrDiffersFromPrecheck)
{
    constexpr Addr kVaA = kTestVa;
    constexpr Addr kVaB = kTestVa + 0x100000ULL;
    constexpr Addr kVaBNextline = kVaB + (8ULL << PageShift);
    // 1 GiB-aligned leaf PPN (base PA 0x80000000): kVaA maps to 0x80000000
    // (allowed by PMP < 0x80080000), while kVaB maps to 0x80100000 (denied).
    constexpr Addr kPpn1G = 0x80000ULL;

    for (bool open_nextline : {false, true}) {
        SCOPED_TRACE(open_nextline ? "open_nextline=true"
                                   : "open_nextline=false");
        setupWalker(open_nextline);
        configurePmpAllowOnlyPageTables();

        // Initially map kVaB (and its nextline neighbor) as 4 KiB pages to
        // kPpnAllowed (0x80070000 < 0x80080000, allowed by PMP).
        mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kVaB, kPpnAllowed);
        mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kVaBNextline, kPpnAllowed);

        // Launch Walk B so its L2 read snapshots the non-leaf L2 PTE.
        auto req_b = makeReq(kVaB, 0xb000);
        TestTranslation trans_b;
        l1Tlb->translateTiming(req_b, &tc, &trans_b, BaseMMU::Read);
        ASSERT_EQ(mem->pending.size(), 1u);

        // Overwrite the root L2 PTE with a 1 GiB superpage (no barrier) and
        // launch Walk A on a different 4 KiB page inside the same 1 GiB range.
        const Addr vpn2 = (kVaA >> 30) & 0x1ff;
        mem->writePte(kRootL2Phys + vpn2 * 8, makeLeafPte(kPpn1G));

        auto req_a = makeReq(kVaA, 0xb004);
        TestTranslation trans_a;
        l1Tlb->translateTiming(req_a, &tc, &trans_a, BaseMMU::Read);
        ASSERT_EQ(mem->pending.size(), 2u); // [Walk B L2, Walk A L2]

        // Complete Walk A first: inserts the 1 GiB superpage into L1 TLB.
        ASSERT_TRUE(mem->deliverBack());
        EXPECT_EQ(trans_a.finishCount, 1);
        EXPECT_EQ(trans_a.lastFault, NoFault);
        EXPECT_EQ(trans_a.lastPaddr, kPpn1G << PageShift);

        // Complete Walk B: stepWalk() pre-checks 0x80070000 (allowed), then
        // source->insert() hits Walk A's 1 GiB L1 entry without updating
        // paddr, so translateWithTLB() delivers 0x80100000 (PMP-denied).
        // recvPacket() must NOT reuse the cached NoFault for 0x80070000.
        ASSERT_TRUE(mem->deliverNext()); // Walk B L2
        ASSERT_TRUE(mem->deliverNext()); // Walk B L1
        ASSERT_TRUE(mem->deliverNext()); // Walk B L0 (launches nextline if on)
        if (open_nextline) {
            ASSERT_EQ(mem->pending.size(), 1u);
        } else {
            EXPECT_EQ(mem->pending.size(), 0u);
        }
        EXPECT_EQ(trans_b.finishCount, 1);
        EXPECT_EQ(req_b->getPaddr(), (kPpn1G << PageShift) + 0x100000ULL);
        EXPECT_NE(trans_b.lastFault, NoFault);

        mem->drainAll();
        EXPECT_EQ(trans_b.finishCount, 1);
    }
}

TEST_F(RiscvWalkerBarrierTest,
       DoesNotLeakPrecheckPmaFlagsWhenFinalL1TranslatePaddrDiffers)
{
    constexpr Addr kVaA = kTestVa;
    constexpr Addr kVaB = kTestVa + 0x100000ULL;
    constexpr Addr kVaBNextline = kVaB + (8ULL << PageShift);
    // 1 GiB-aligned leaf PPN (base PA 0x80000000): kVaB resolves via the
    // resident 1 GiB superpage to 0x80100000 (cacheable), whereas Walk B's
    // pre-refill snapshot maps kVaB to kPpnAllowed (0x80070000, uncacheable).
    constexpr Addr kPpn1G = 0x80000ULL;
    constexpr Addr kL1PhysB = kL1Phys + PageBytes;
    constexpr Addr kUncacheableVa = kTestVa + (1ULL << 30);
    constexpr Addr kUncacheableNextlineVa =
        kUncacheableVa + (8ULL << PageShift);

    for (bool open_nextline : {false, true}) {
        SCOPED_TRACE(open_nextline ? "open_nextline=true"
                                   : "open_nextline=false");
        setupWalker(open_nextline);
        // Allow [0, 0x80400000) in PMP so pmpCheck exercises real PMP rule
        // matching (not numRules == 0 fast path) and permits all test PAs.
        constexpr Addr kPmpAllowTop = 0x80400000ULL;
        constexpr uint8_t kPmpTorRwx = (1u << 3) | 0x7u;
        pmp->pmpUpdateAddr(0, kPmpAllowTop >> 2);
        pmp->pmpUpdateCfg(0, kPmpTorRwx);

        // Mark only kPpnAllowed (0x80070000..0x80071000) as uncacheable.
        pma->uncacheable = {RangeSize(kPpnAllowed << PageShift, PageBytes)};

        // Map kVaB (and its nextline neighbor) as 4 KiB pages to uncacheable
        // kPpnAllowed.
        mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kVaB, kPpnAllowed);
        mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kVaBNextline, kPpnAllowed);

        // Launch Walk B so its L2 read snapshots the non-leaf L2 PTE.
        auto req_b = makeReq(kVaB, 0xd000);
        TestTranslation trans_b;
        l1Tlb->translateTiming(req_b, &tc, &trans_b, BaseMMU::Read);
        ASSERT_EQ(mem->pending.size(), 1u);

        // Overwrite the root L2 PTE with a 1 GiB superpage (no barrier) and
        // launch Walk A on a different 4 KiB page inside the same 1 GiB range.
        const Addr vpn2 = (kVaA >> 30) & 0x1ff;
        mem->writePte(kRootL2Phys + vpn2 * 8, makeLeafPte(kPpn1G));

        auto req_a = makeReq(kVaA, 0xd004);
        TestTranslation trans_a;
        l1Tlb->translateTiming(req_a, &tc, &trans_a, BaseMMU::Read);
        ASSERT_EQ(mem->pending.size(), 2u); // [Walk B L2, Walk A L2]

        // Complete Walk A first: inserts the 1 GiB superpage into L1 TLB.
        ASSERT_TRUE(mem->deliverBack());
        EXPECT_EQ(trans_a.finishCount, 1);
        EXPECT_EQ(trans_a.lastFault, NoFault);
        EXPECT_EQ(trans_a.lastPaddr, kPpn1G << PageShift);
        EXPECT_FALSE(req_a->isUncacheable());
        EXPECT_FALSE(req_a->isStrictlyOrdered());

        // Complete Walk B: stepWalk() pre-checks uncacheable 0x80070000, then
        // L1 lookup via translateWithTLB() delivers cacheable 0x80100000.
        // req_b must not carry stale UNCACHEABLE/STRICT_ORDER flags.
        ASSERT_TRUE(mem->deliverNext()); // Walk B L2
        ASSERT_TRUE(mem->deliverNext()); // Walk B L1
        ASSERT_TRUE(mem->deliverNext()); // Walk B L0 (launches nextline if on)
        if (open_nextline) {
            ASSERT_EQ(mem->pending.size(), 1u);
        } else {
            EXPECT_EQ(mem->pending.size(), 0u);
        }
        EXPECT_EQ(trans_b.finishCount, 1);
        EXPECT_EQ(trans_b.lastFault, NoFault);
        EXPECT_EQ(req_b->getPaddr(), (kPpn1G << PageShift) + 0x100000ULL);
        EXPECT_EQ(trans_b.lastPaddr, (kPpn1G << PageShift) + 0x100000ULL);
        EXPECT_FALSE(req_b->isUncacheable());
        EXPECT_FALSE(req_b->isStrictlyOrdered());

        mem->drainAll();
        EXPECT_EQ(trans_b.finishCount, 1);

        // Also verify a walk whose pre-refill PA matches its final uncacheable
        // PA (canReusePmp) still receives PMA UNCACHEABLE/STRICT_ORDER
        // flags on completion.
        mapSv39(kRootL2Phys, kL1PhysB, kL0PhysB, kUncacheableVa, kPpnAllowed);
        mapSv39(kRootL2Phys, kL1PhysB, kL0PhysB, kUncacheableNextlineVa,
                kPpnNew);
        auto req_u = makeReq(kUncacheableVa, 0xd008);
        TestTranslation trans_u;
        l1Tlb->translateTiming(req_u, &tc, &trans_u, BaseMMU::Read);
        ASSERT_TRUE(mem->deliverNext()); // Walk U L2
        ASSERT_TRUE(mem->deliverNext()); // Walk U L1
        ASSERT_TRUE(mem->deliverNext()); // Walk U L0 (launches nextline if on)
        if (open_nextline) {
            ASSERT_EQ(mem->pending.size(), 1u);
        } else {
            EXPECT_EQ(mem->pending.size(), 0u);
        }
        EXPECT_EQ(trans_u.finishCount, 1);
        EXPECT_EQ(trans_u.lastFault, NoFault);
        EXPECT_EQ(req_u->getPaddr(), kPpnAllowed << PageShift);
        EXPECT_TRUE(req_u->isUncacheable());
        EXPECT_TRUE(req_u->isStrictlyOrdered());

        mem->drainAll();
        EXPECT_EQ(trans_u.finishCount, 1);
    }
}

TEST_F(RiscvWalkerBarrierTest,
       SplitL1DtlbsSharingWalkerRetryStaleL0CoalescedWalksOnOwnSource)
{
    constexpr Addr kSameL0LineVa = kTestVa + (1ULL << PageShift);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnOld);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kSameL0LineVa, kPpnNextOld);

    // Instantiate a second L1 DTLB (store TLB) sharing the same Walker and L2
    // TLB as l1Tlb (load TLB), matching split L1 DTLB topology (#1427).
    RiscvTLBParams stbParams = l1Params;
    stbParams.name = "test_stb_l1tlb";
    auto stbTlb = std::make_unique<TLB>(stbParams);

    // Walk 1 from load L1 (Read) reaches L0 and registers an l0ReadGroups
    // leader while caching the L1 entry in the shared L2 TLB.
    auto req_load = makeReq(kTestVa, 0xc000);
    TestTranslation trans_load;
    l1Tlb->translateTiming(req_load, &tc, &trans_load, BaseMMU::Read);
    ASSERT_TRUE(mem->deliverNext()); // Walk 1 L2
    ASSERT_TRUE(mem->deliverNext()); // Walk 1 L1 -> L0 in flight
    ASSERT_EQ(mem->pending.size(), 1u);

    // Walk 2 from store L1 (Write) hits the shared L2 L1 entry and coalesces
    // onto Walk 1's in-flight 64B L0 read in l0ReadGroups without issuing a
    // new memory request.
    const size_t reqs_before_store = mem->totalReqs;
    auto req_store = makeReq(kSameL0LineVa, 0xc004);
    TestTranslation trans_store;
    stbTlb->translateTiming(req_store, &tc, &trans_store, BaseMMU::Write);
    EXPECT_EQ(mem->totalReqs, reqs_before_store);
    EXPECT_EQ(mem->pending.size(), 1u);

    // Remap both PTEs and perform the split-DTLB invalidation sequence
    // (forEachL1 demapLocal + sharedL2 demapPageL2) while L0 is in flight.
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kTestVa, kPpnNew);
    mapSv39(kRootL2Phys, kL1Phys, kL0PhysA, kSameL0LineVa, kPpnNextNew);
    l1Tlb->demapLocal(0, 0);
    stbTlb->demapLocal(0, 0);
    l2Tlb->demapPageL2(0, 0);

    // Both coalesced walks must reject the stale L0 read, retry on their own
    // originating L1 TLB, finish with post-barrier PAs, and refill only their
    // own source L1 TLB.
    mem->drainAll();
    servicePendingEvents();
    mem->drainAll();

    EXPECT_EQ(trans_load.finishCount, 1);
    EXPECT_EQ(trans_load.lastFault, NoFault);
    EXPECT_EQ(trans_load.lastPaddr, kPpnNew << PageShift);

    EXPECT_EQ(trans_store.finishCount, 1);
    EXPECT_EQ(trans_store.lastFault, NoFault);
    EXPECT_EQ(trans_store.lastPaddr, kPpnNextNew << PageShift);

    auto *load_entry = l1Tlb->lookup(
        kTestVa, 1, BaseMMU::Read, true, false, direct);
    ASSERT_NE(load_entry, nullptr);
    EXPECT_EQ(load_entry->paddr, kPpnNew);
    EXPECT_EQ(l1Tlb->lookup(
                  kSameL0LineVa, 1, BaseMMU::Read, true, false, direct),
              nullptr);

    auto *store_entry = stbTlb->lookup(
        kSameL0LineVa, 1, BaseMMU::Write, true, false, direct);
    ASSERT_NE(store_entry, nullptr);
    EXPECT_EQ(store_entry->paddr, kPpnNextNew);
    EXPECT_EQ(stbTlb->lookup(
                  kTestVa, 1, BaseMMU::Write, true, false, direct),
              nullptr);
}

} // namespace
} // namespace gem5
