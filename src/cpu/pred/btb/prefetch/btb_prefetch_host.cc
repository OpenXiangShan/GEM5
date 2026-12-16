/*
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "cpu/pred/btb/prefetch/btb_prefetch_host.hh"

#include <algorithm>

#include "arch/generic/mmu.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/pred/btb/decoupled_bpred.hh"
#include "mem/cache/base.hh"
#include "mem/cache/prefetch/fdip.hh"
#include "sim/system.hh"

namespace gem5::branch_prediction::btb_pred
{

BtbPrefetchHost::BtbPrefetchHost(DecoupledBPUWithBTB &bpu,
                                 BaseBtbPrefetcher &algorithm)
    : plugin(algorithm), bpu(bpu)
{
    lastDemandMbtbCycle.fill(MaxTick);
    ftqControlEntry.fill(true);
    for (auto &ring : ftqProvenance) {
        ring.resize(bpu.ftqEntries);
    }
}

void
BtbPrefetchHost::init(unsigned width)
{
    plugin.setHost(this);
    plugin.setPredictWidth(width);
    plugin.refreshStorageStats();
    if (bpu.mbtb->isEnabled()) {
        bpu.mbtb->setSuppressSideBufferAlloc(plugin.shouldSuppressMbtbAlloc());
        bpu.mbtb->setSideS3LookupHook(
            [this](ThreadID tid, Addr pc, uint8_t hash,
                   std::vector<BTBEntry> &entries) {
                noteMbtbAccess(tid);
                plugin.onS3Lookup(tid, pc, hash, entries);
            });
    }
    if (bpu.ubtb->isEnabled()) {
        bpu.ubtb->setSideS1LookupHook(
            [this](ThreadID tid, Addr pc, uint8_t hash, bool hit,
                   std::vector<BTBEntry> &entries, bool &supplied) {
                nativeS1Hit[tid] = hit;
                plugin.onS1Lookup(tid, pc, hash, hit, entries, supplied);
            });
    }

    auto *spatial = dynamic_cast<BaseSpatialBtbPrefetcher *>(&plugin);
    if (spatial && bpu.cpu && bpu.cpu->isTraceMode()) {
        using Mode = BtbPredecoder::TracePredecodeMode;
        const auto &params =
            static_cast<const BaseO3CPUParams &>(bpu.cpu->params());
        const auto &mode = spatial->traceMode();
        predecoder.configureTraceMode(true, mode == "online_seen" ?
                                           Mode::OnlineSeen :
                                           Mode::StaticPreScan);
        if (mode == "static_prescan") {
            predecoder.prescanTraceFile(
                params.traceFormat, params.traceFile, params.traceAddrBase,
                params.traceAddrSize, params.traceAddrMapMode,
                params.traceAddrPageAlign, spatial->tracePrescanLimit());
        }
    }
}

void
BtbPrefetchHost::bind(o3::CPU *cpu)
{
    assert(cpu);
    activeCpu = cpu;
    plugin.onCpuSwitchedOut(false);
    bpu.setCpu(cpu);
    auto &port = cpu->getInstPort();
    l1i = port.isConnected() ? BaseCache::fromCpuSidePort(port.getPeer()) :
                               nullptr;
    if (!l1i && cpu->fdipPrefetcher) {
        l1i = dynamic_cast<BaseCache *>(cpu->fdipPrefetcher->cacheAccessor());
    }
    const bool attachFdip =
        (needsFdipLineEvents() || plugin.needsActiveInstPrefetch()) &&
        cpu->fdipPrefetcher;
    if (needsDemandLineEvents() || needsDemandTagObservation() ||
        plugin.needsActiveInstPrefetch() || attachFdip) {
        fatal_if(cpu->cacheLineSize() != BtbPredecoder::kLineSize,
                 "BTB instruction prefetch requires 64-byte cache lines");
    }
    if (l1i && (needsDemandTagObservation() || attachFdip)) {
        l1i->setL1IBtbObserver(this);
    }
    if (attachFdip) {
        if (cpu->mmu) {
            cpu->fdipPrefetcher->addTLB(cpu->mmu->itb, cpu->mmu->functional);
        }
        cpu->fdipPrefetcher->setLineObserver(this);
    }
}

void
BtbPrefetchHost::switchOut()
{
    if (!activeCpu) {
        return;
    }
    if (activeCpu->fdipPrefetcher) {
        activeCpu->fdipPrefetcher->setLineObserver(nullptr);
    }
    if (l1i) {
        l1i->setL1IBtbObserver(nullptr);
    }
    activeCpu = nullptr;
    l1i = nullptr;
    deferredLineWaiters.clear();
    for (auto &ring : ftqProvenance) {
        std::fill(ring.begin(), ring.end(), std::nullopt);
    }
    ftqControlEntry.fill(true);
    plugin.onCpuSwitchedOut(true);
}

void
BtbPrefetchHost::tick(ThreadID tid)
{
    plugin.tick(tid);
}

void
BtbPrefetchHost::noteMbtbAccess(ThreadID tid)
{
    if (bpu.cpu) {
        lastDemandMbtbCycle[tid] = static_cast<Tick>(bpu.cpu->curCycle());
    }
}

BtbHostInterface::MbtbPortState
BtbPrefetchHost::mbtbPortState() const
{
    const auto source = bpu.mbtb->isEnabled() ?
        bpu.mbtb->getComponentIdx() : -1;
    if (!bpu.cpu) {
        return {false, source};
    }
    const Tick cycle = static_cast<Tick>(bpu.cpu->curCycle());
    const bool busy = std::find(lastDemandMbtbCycle.begin(),
        lastDemandMbtbCycle.end(), cycle) != lastDemandMbtbCycle.end();
    return {busy, source};
}

BtbHostInterface::CodeIdentity
BtbPrefetchHost::codeIdentity(ThreadID tid) const
{
    return {bpu.getThreadFullAsid(tid), codeSyncEpoch[tid]};
}

bool
BtbPrefetchHost::current(ThreadID tid, uint16_t asid, uint32_t epoch) const
{
    return activeCpu && epoch == codeSyncEpoch[tid] &&
           asid == getThreadFullAsid(tid);
}

void
BtbPrefetchHost::codeSync(ThreadID tid)
{
    const auto epoch = ++codeSyncEpoch[tid];
    if (activeCpu && activeCpu->fdipPrefetcher) {
        activeCpu->fdipPrefetcher->squashThread(tid);
    }
    predecoder.clearRvcPhaseTable();
    plugin.onCodeSyncBarrier(tid, getThreadFullAsid(tid), epoch);
}

void
BtbPrefetchHost::predictionFinalized(ThreadID tid,
                                    const FullBTBPrediction &pred)
{
    plugin.onS3PredictionFinalized(
        tid, pred.bbStart, pred.asidHash, pred, nativeS1Hit[tid],
        ftqControlEntry[tid]);
}

void
BtbPrefetchHost::enqueue(ThreadID tid, FetchTargetId id,
                         const FetchTarget &target,
                         const FullBTBPrediction &pred)
{
    panic_if(nextPathSeq == UINT64_MAX,
             "BTB prefetch path sequence exhausted");
    Provenance provenance;
    auto &ctx = provenance.context;
    ctx.tid = tid;
    ctx.ftqId = id;
    ctx.pathSeq = ++nextPathSeq;
    ctx.startPC = target.startPC;
    ctx.predEndPC = target.predEndPC;
    ctx.branchPC = target.predBranchInfo.pc;
    ctx.branchSize = target.predBranchInfo.size;
    ctx.predTaken = target.predTaken;
    ctx.entryIsControlTarget = ftqControlEntry[tid];
    ctx.asidHash = target.asidHash;
    ctx.fullAsid = getThreadFullAsid(tid);
    ctx.codeEpoch = codeSyncEpoch[tid];
    for (const auto &entry : pred.btbEntries) {
        if (!entry.valid) {
            continue;
        }
        BranchOutcome source;
        source.branch = entry.branch;
        source.fullAsid = ctx.fullAsid;
        const auto tage = pred.tageInfoForMgscs.find(entry.branch.pc);
        source.tageTakenBias = tage != pred.tageInfoForMgscs.end() &&
            (tage->second.tage_main_taken || tage->second.tage_pred_taken);
        source.nativeMbtbHit = bpu.mbtb->isEnabled() &&
                              bpu.mbtb->hadNativeHit(target, entry.branch.pc);
        source.nativeUbtbHit = bpu.ubtb->isEnabled() &&
                              bpu.ubtb->hadNativeHit(target, entry.branch.pc);
        source.sideBufferSelected = entry.fromPrefetchSideBuffer;
        provenance.branches.push_back(source);
    }
    const auto asid = ctx.fullAsid;
    auto &ring = ftqProvenance[tid];
    ring[id % ring.size()] = std::move(provenance);
    ftqControlEntry[tid] = target.predTaken;
    plugin.onFtqEnqueue(tid, id, target.startPC, asid, pred,
                        nativeS1Hit[tid],
                        pred.getTakenEntry().fromPrefetchSideBuffer);
}

std::optional<FdipTargetContext>
BtbPrefetchHost::context(ThreadID tid, FetchTargetId id) const
{
    const auto &ring = ftqProvenance[tid];
    const auto &slot = ring[id % ring.size()];
    if (!slot || slot->context.ftqId != id) {
        return std::nullopt;
    }
    auto ctx = slot->context;
    if (bpu.ftq.hasTarget(id, tid)) {
        const auto &target = bpu.ftq.get(id, tid);
        ctx.predTaken = target.predTaken;
        ctx.branchPC = target.predBranchInfo.pc;
        ctx.branchSize = target.predBranchInfo.size;
    }
    return ctx;
}

void
BtbPrefetchHost::onCommitBlock(const CommittedFetchBlock &block,
                               const FetchTarget &target)
{
    predecoder.recordCommittedBranches(block.branches);
    auto &ring = ftqProvenance[block.tid];
    auto &slot = ring[block.ftqId % ring.size()];
    if (!slot || slot->context.ftqId != block.ftqId) {
        return;
    }
    auto branches = block.branches;
    auto provenance = std::move(*slot);
    slot.reset();
    for (auto &outcome : branches) {
        outcome.fullAsid = provenance.context.fullAsid;
        const auto it = std::find_if(provenance.branches.begin(),
            provenance.branches.end(), [&](const BranchOutcome &entry) {
                return entry.branch.pc == outcome.branch.pc;
            });
        if (it != provenance.branches.end()) {
            outcome.tageTakenBias = it->tageTakenBias;
            outcome.nativeMbtbHit = it->nativeMbtbHit;
            outcome.nativeUbtbHit = it->nativeUbtbHit;
            outcome.sideBufferSelected = it->sideBufferSelected;
        } else {
            outcome.nativeMbtbHit = bpu.mbtb->isEnabled() &&
                bpu.mbtb->hadNativeHit(target, outcome.branch.pc);
            outcome.nativeUbtbHit = bpu.ubtb->isEnabled() &&
                bpu.ubtb->hadNativeHit(target, outcome.branch.pc);
        }
    }
    plugin.onCommitBlock(block.tid, block.ftqId, target.startPC,
                         target.asidHash, branches);
}

void
BtbPrefetchHost::squash(ThreadID tid, FetchTargetId id, Addr redirect)
{
    const bool keep = bpu.ftq.hasTarget(id, tid);
    for (auto &slot : ftqProvenance[tid]) {
        if (slot && (!keep || slot->context.ftqId > id)) {
            slot.reset();
        }
    }
    ftqControlEntry[tid] = true;
    deferredLineWaiters.erase(std::remove_if(
        deferredLineWaiters.begin(), deferredLineWaiters.end(),
        [tid, id, keep](const auto &line) {
            return line.tid == tid && !line.requestId &&
                (!keep || line.ftqId > id);
        }),
        deferredLineWaiters.end());
    plugin.onSquash(tid, id, redirect);
}

void
BtbPrefetchHost::invalidate(
    ThreadID tid, uint8_t hash, Addr pc, bool storage)
{
    dispatchFalseBranchInvalidation(
        plugin, predecoder, tid, hash, pc, storage,
        [this](ThreadID tid, uint8_t hash, Addr pc) {
            invalidateStorage(tid, hash, pc);
        });
}

void
BtbPrefetchHost::invalidateStorage(ThreadID tid, uint8_t hash, Addr pc)
{
    if (bpu.mbtb->isEnabled()) {
        bpu.mbtb->invalidateEntryByPC(pc, tid, hash);
    }
    if (bpu.ubtb->isEnabled()) {
        bpu.ubtb->invalidateEntryByPC(pc, tid, hash);
    }
    if (bpu.abtb->isEnabled()) {
        bpu.abtb->invalidateEntryByPC(pc, tid, hash);
    }
}

void
BtbPrefetchHost::demandInst(ThreadID tid, Addr pc, const BranchInfo &branch)
{
    plugin.onDemandInstructionFetched(tid, pc, branch);
}

bool
BtbPrefetchHost::translate(ThreadID tid, Addr vaddr, Addr &paddr,
                            bool &secure) const
{
    if (!activeCpu || !activeCpu->mmu) {
        return false;
    }
    auto *tc = activeCpu->getContext(tid);
    auto req = std::make_shared<Request>(
        vaddr, 2, Request::INST_FETCH, activeCpu->instRequestorId(),
        vaddr, tc->contextId());
    if (activeCpu->mmu->translateFunctional(req, tc, BaseMMU::Execute) !=
        NoFault || !req->hasPaddr()) {
        return false;
    }
    paddr = req->getPaddr();
    secure = req->isSecure();
    return true;
}

const uint8_t *
BtbPrefetchHost::residentBytes(Addr paddr, bool secure) const
{
    return l1i ? l1i->findBlock(paddr, secure) : nullptr;
}

BtbPredecodeResult
BtbPrefetchHost::predecode(const BtbPredecodeRequest &req)
{
    const auto &line = req.line;
    if (!current(line.tid, line.fullAsid, line.codeEpoch)) {
        return {};
    }
    if (predecoder.isTraceMode()) {
        return predecoder.decodeLine(req, false, nullptr, false, 0);
    }
    const auto *bytes = residentBytes(line.linePaddr, line.isSecure);
    if (!bytes) {
        return {};
    }
    uint8_t data[64];
    std::copy_n(bytes, sizeof(data), data);
    const uint8_t *tail = nullptr;
    if (line.nextLineResidentInL1I && line.lineVaddr <= MaxAddr - 64) {
        Addr next = 0;
        bool secure = false;
        if (translate(line.tid, line.lineVaddr + 64, next, secure) &&
            secure == line.isSecure) {
            tail = residentBytes(next, secure);
        }
    }
    const uint16_t extra = tail ? uint16_t(tail[0]) |
                                      (uint16_t(tail[1]) << 8) : 0;
    return predecoder.decodeLine(
        req, plugin.usesRvcPredecodeSync(), data, tail != nullptr, extra);
}

bool
BtbPrefetchHost::isLineInL1I(Addr paddr, bool secure) const
{
    return residentBytes(paddr, secure) != nullptr;
}

bool
BtbPrefetchHost::translateAndCheckL1I(ThreadID tid, Addr vaddr, Addr &paddr,
                                     bool &resident) const
{
    bool secure = false;
    const bool translated = translate(tid, vaddr, paddr, secure);
    resident = translated && residentBytes(paddr, secure);
    return translated;
}

bool
BtbPrefetchHost::insertMbtbEntry(ThreadID tid, uint8_t hash,
                                const BTBEntry &entry, bool lowPriority)
{
    if (!bpu.mbtb->isEnabled() || !entry.valid || !entry.branch.size) {
        return false;
    }
    bpu.mbtb->insertPrefetchEntry(entry, hash, lowPriority, tid);
    return true;
}

void
BtbPrefetchHost::insertUbtbEntry(ThreadID tid, uint8_t hash, Addr start,
                                const BTBEntry &entry)
{
    if (bpu.ubtb->isEnabled()) {
        bpu.ubtb->promotePrefetchedEntry(entry, start, tid, hash);
    }
}

std::vector<BTBEntry>
BtbPrefetchHost::lookupMbtbNoSideEffect(ThreadID tid, uint8_t hash, Addr start)
{
    return bpu.mbtb->isEnabled() ?
        bpu.mbtb->lookupEntriesNoSideEffect(start, tid, hash) :
        std::vector<BTBEntry>{};
}

std::optional<BTBEntry>
BtbPrefetchHost::lookupUbtbNoSideEffect(ThreadID tid, uint8_t hash, Addr start)
{
    if (!bpu.ubtb->isEnabled()) {
        return std::nullopt;
    }
    return bpu.ubtb->lookupNoSideEffect(start, tid, hash);
}

bool
BtbPrefetchHost::queryTageDirection(ThreadID tid, uint8_t hash, Addr start,
                                   const BTBEntry &entry, bool &taken)
{
    if (!bpu.tage->isEnabled() || !entry.valid || !entry.branch.isCond) {
        return false;
    }
    std::vector<BranchPrediction> entries{BranchPrediction(entry)};
    bpu.tage->lookupNoSideEffect(start, entries, tid, hash);
    taken = entries.front().taken;
    return true;
}

bool
BtbPrefetchHost::lookupBranchTargetForDis(ThreadID tid, uint8_t hash, Addr pc,
                                         const BranchInfo &branch,
                                         Addr &target)
{
    target = 0;
    if (branch.isReturn && bpu.ras->isEnabled()) {
        target = bpu.ras->peekTarget(tid);
    } else if (branch.isDirect) {
        target = branch.target;
    } else if (branch.isIndirect) {
        const Addr start = pc & ~Addr(31);
        for (const auto &entry : lookupMbtbNoSideEffect(tid, hash, start)) {
            if (entry.valid && entry.branch.pc == pc && entry.branch.target) {
                target = entry.branch.target;
                return true;
            }
        }
        const auto entry = lookupUbtbNoSideEffect(tid, hash, start);
        if (entry && entry->valid && entry->branch.pc == pc) {
            target = entry->branch.target;
        }
    }
    return target != 0;
}

bool
BtbPrefetchHost::tryEarlyFtqRescue(ThreadID tid, FetchTargetId id,
                                  const BTBEntry &entry)
{
    return bpu.tryEarlyFtqRescue(tid, id, entry);
}

uint64_t
BtbPrefetchHost::issueInstPrefetch(const InstPrefetchRequest &req)
{
    if (!activeCpu || activeCpu->switchedOut() ||
        !activeCpu->fdipPrefetcher || req.tid < 0 ||
        static_cast<unsigned>(req.tid) >= bpu.numThreads) {
        return 0;
    }
    prefetch::ExternalInstPrefetchReq external;
    external.tid = req.tid;
    external.contextId = activeCpu->getContext(req.tid)->contextId();
    external.vaddr = req.lineVaddr;
    external.pc = req.triggerPC;
    external.ftqId = req.ftqId;
    external.fullAsid = getThreadFullAsid(req.tid);
    external.codeEpoch = codeSyncEpoch[req.tid];
    external.algoTag = req.algoTag;
    external.depth = req.depth;
    external.highPriorityProbe = req.highPriorityProbe;
    external.entryIsControlTarget = req.entryIsControlTarget;
    // Blocking probes can consume a resident line immediately. Only
    // misses need an external FDIP waiter and timing translation.
    // ID 1 is reserved for inline hits; queued FDIP external IDs start at 2.
    static constexpr uint64_t kInlineResidentRequestId = 1;
    Addr paddr = 0;
    bool secure = false;
    if (req.highPriorityProbe &&
        translate(req.tid, req.lineVaddr, paddr, secure) &&
        residentBytes(paddr, secure)) {
        onReady(0, external, paddr, secure, true);
        return kInlineResidentRequestId;
    }
    const auto id = activeCpu->fdipPrefetcher->submitExternalInstPrefetch(
        external);
    if (id) {
        addLineWaiter({
            req.tid, req.lineVaddr, 0, false, external.fullAsid,
            external.codeEpoch, req.ftqId, id, req.algoTag});
    }
    return id;
}

void
BtbPrefetchHost::publish(BtbLineAvailableEvent &ev)
{
    if (!current(ev.tid, ev.fullAsid, ev.codeEpoch)) {
        return;
    }
    if (ev.lineVaddr <= MaxAddr - 64) {
        Addr paddr = 0;
        bool secure = false;
        ev.nextLineResidentInL1I =
            translate(ev.tid, ev.lineVaddr + 64, paddr, secure) &&
            secure == ev.isSecure && residentBytes(paddr, secure);
    }
    plugin.onLineAvailable(ev);
}

static BtbLineAvailableEvent
lineEvent(const FdipTargetContext &ctx, Addr paddr, bool secure)
{
    BtbLineAvailableEvent ev;
    ev.tid = ctx.tid;
    ev.fullAsid = ctx.fullAsid;
    ev.asidHash = ctx.asidHash;
    ev.codeEpoch = ctx.codeEpoch;
    ev.ftqId = ctx.ftqId;
    ev.hasFtqContext = true;
    ev.lineVaddr = ctx.lineVaddr;
    ev.linePaddr = paddr;
    ev.isSecure = secure;
    ev.entryStartPC = ctx.startPC;
    ev.predEndPC = ctx.predEndPC;
    ev.entryIsControlTarget = ctx.entryIsControlTarget;
    ev.entryInThisLine = (ctx.startPC & ~Addr(63)) == ev.lineVaddr;
    ev.predTaken = ctx.predTaken;
    ev.predBranchPC = ctx.branchPC;
    ev.predBranchSize = ctx.branchSize;
    ev.actualExitEndPC = ctx.predTaken ? ctx.branchPC + ctx.branchSize :
                                        ctx.predEndPC;
    ev.exitInThisLine = ev.predTaken &&
                       ev.actualExitEndPC > ev.lineVaddr &&
                       ev.actualExitEndPC - ev.lineVaddr <= 64;
    return ev;
}

void
BtbPrefetchHost::onFdipLine(const FdipTargetContext &ctx, Addr paddr,
                           bool secure, bool hit)
{
    if (!needsFdipLineEvents()) {
        return;
    }
    const auto live = context(ctx.tid, ctx.ftqId);
    if (live && live->pathSeq != ctx.pathSeq) {
        return;
    }
    auto latest = live.value_or(ctx);
    if (!live && bpu.ftq.hasTarget(ctx.ftqId, ctx.tid)) {
        const auto &target = bpu.ftq.get(ctx.ftqId, ctx.tid);
        latest.predTaken = target.predTaken;
        latest.branchPC = target.predBranchInfo.pc;
        latest.branchSize = target.predBranchInfo.size;
    }
    latest.lineVaddr = ctx.lineVaddr;
    auto ev = lineEvent(latest, paddr, secure);
    ev.isFdip = true;
    ev.l1iHitAtProbe = hit;
    publish(ev);
}

void
BtbPrefetchHost::demandLine(const FdipTargetContext &ctx, Addr vaddr,
                           Addr paddr, bool secure)
{
    if (!current(ctx.tid, ctx.fullAsid, ctx.codeEpoch) ||
        !residentBytes(paddr, secure)) {
        cancelDemandLine(ctx, vaddr);
        return;
    }
    auto copy = ctx;
    copy.lineVaddr = vaddr;
    auto ev = lineEvent(copy, paddr, secure);
    ev.isDemand = true;
    publish(ev);
}

void
BtbPrefetchHost::cancelDemandLine(const FdipTargetContext &ctx, Addr vaddr)
{
    plugin.onDemandLineCanceled(ctx.tid, ctx.fullAsid, ctx.codeEpoch,
                                vaddr & ~Addr(63));
}

void
BtbPrefetchHost::onReady(uint64_t id,
                         const prefetch::ExternalInstPrefetchReq &req,
                         Addr paddr, bool secure, bool hit)
{
    if (id) {
        eraseExternalWaiter(id);
    }
    if (!current(req.tid, req.fullAsid, req.codeEpoch)) {
        onCanceled(id, req);
        return;
    }
    BtbLineAvailableEvent ev;
    if (auto ctx = context(req.tid, req.ftqId)) {
        ctx->lineVaddr = req.vaddr;
        ev = lineEvent(*ctx, paddr, secure);
    } else {
        ev.entryIsControlTarget = req.entryIsControlTarget;
    }
    ev.tid = req.tid;
    ev.fullAsid = req.fullAsid;
    ev.asidHash = foldAsidHash16To4(req.fullAsid);
    ev.codeEpoch = req.codeEpoch;
    ev.lineVaddr = req.vaddr;
    ev.linePaddr = paddr;
    ev.isSecure = secure;
    ev.isAlgoPrefetch = true;
    ev.algoTag = req.algoTag;
    ev.chainDepth = req.depth;
    ev.requestId = id;
    ev.l1iHitAtProbe = hit;
    publish(ev);
    if (activeCpu) {
        activeCpu->wakeFetchForBtbPrefetch();
    }
}

void
BtbPrefetchHost::cancelInstPrefetch(uint64_t id)
{
    // ID 0 means rejected and ID 1 is reserved for inline resident hits.
    if (id > 1 && activeCpu && activeCpu->fdipPrefetcher) {
        activeCpu->fdipPrefetcher->failExternalInstPrefetch(id);
    }
}

void
BtbPrefetchHost::onFailed(uint64_t id,
                         const prefetch::ExternalInstPrefetchReq &req)
{
    eraseExternalWaiter(id);
    plugin.onAlgoPrefetchFailed(req.tid, req.vaddr, req.algoTag, id);
    if (activeCpu) {
        activeCpu->wakeFetchForBtbPrefetch();
    }
}

void
BtbPrefetchHost::onCanceled(uint64_t id,
                           const prefetch::ExternalInstPrefetchReq &req)
{
    eraseExternalWaiter(id);
    plugin.onAlgoPrefetchCanceled(req.tid, req.vaddr, req.algoTag, id);
    if (activeCpu && !activeCpu->switchedOut()) {
        activeCpu->wakeFetchForBtbPrefetch();
    }
}

void
BtbPrefetchHost::onPrefetchFill(const FdipTargetContext &ctx, Addr paddr,
                               bool secure, bool pure)
{
    if (current(ctx.tid, ctx.fullAsid, ctx.codeEpoch)) {
        plugin.onL1IFill(ctx.tid, ctx.lineVaddr, paddr, secure, pure);
    }
}

void
BtbPrefetchHost::onPrefetchFill(const prefetch::ExternalInstPrefetchReq &req,
                               Addr paddr, bool secure, bool pure)
{
    if (current(req.tid, req.fullAsid, req.codeEpoch)) {
        plugin.onL1IFill(req.tid, req.vaddr, paddr, secure, pure);
    }
}

void
BtbPrefetchHost::onCacheFill(Addr paddr, bool secure, bool resident,
                             bool pure, PrefetchSourceType)
{
    paddr &= ~Addr(63);
    std::vector<LineWaiter> fills;
    for (auto it = deferredLineWaiters.begin();
         it != deferredLineWaiters.end();) {
        if (!it->requestId && it->paddr == paddr && it->secure == secure) {
            fills.push_back(*it);
            it = deferredLineWaiters.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto &line : fills) {
        if (resident && current(line.tid, line.fullAsid, line.epoch)) {
            plugin.onL1IFill(line.tid, line.vaddr, paddr, secure, pure);
        }
    }
    if (activeCpu && activeCpu->fdipPrefetcher) {
        activeCpu->fdipPrefetcher->notifyLineFill(
            paddr, secure, resident, pure);
    }
}

void
BtbPrefetchHost::onDemandFillError(const RequestPtr &req)
{
    deferredLineWaiters.erase(std::remove_if(
        deferredLineWaiters.begin(), deferredLineWaiters.end(),
        [&req](const auto &line) { return line.demandReq == req; }),
        deferredLineWaiters.end());
}

void
BtbPrefetchHost::onCacheFillCanceled(Addr paddr, bool secure)
{
    paddr &= ~Addr(63);
    deferredLineWaiters.erase(std::remove_if(
        deferredLineWaiters.begin(), deferredLineWaiters.end(),
        [paddr, secure](const auto &line) {
            return !line.requestId && line.paddr == paddr &&
                line.secure == secure;
        }),
        deferredLineWaiters.end());
}

void
BtbPrefetchHost::onCacheEvict(Addr paddr, bool secure, bool prefetched)
{
    if (needsDemandTagObservation()) {
        plugin.onL1IEvict(paddr, secure, prefetched);
    }
}

void
BtbPrefetchHost::onDemandTagResult(const RequestPtr &req, bool cacheHit,
                                  bool prefetchHit)
{
    if (!activeCpu || !needsDemandTagObservation()) {
        return;
    }
    const ThreadID tid = activeCpu->contextToThread(req->contextId());
    if (!activeCpu->observeBtbDemandTag(tid, req, cacheHit, prefetchHit) ||
        cacheHit || req->isUncacheable()) {
        return;
    }
    const auto *ctx = activeCpu->btbDemandContext(tid);
    if (ctx) {
        addLineWaiter({
            tid, req->getVaddr() & ~Addr(63), req->getPaddr() & ~Addr(63),
            req->isSecure(), ctx->fullAsid, ctx->codeEpoch, ctx->ftqId,
            0, 0, req});
    }
}

void
BtbPrefetchHost::addLineWaiter(LineWaiter waiter)
{
    uint64_t evicted = 0;
    if (deferredLineWaiters.size() >= 128) {
        evicted = deferredLineWaiters.front().requestId;
        if (!evicted) {
            plugin.countDroppedDemandWaiter();
        }
        deferredLineWaiters.pop_front();
    }
    deferredLineWaiters.push_back(waiter);
    if (evicted && activeCpu && activeCpu->fdipPrefetcher) {
        activeCpu->fdipPrefetcher->failExternalInstPrefetch(evicted);
    }
}

void
BtbPrefetchHost::eraseExternalWaiter(uint64_t id)
{
    deferredLineWaiters.erase(std::remove_if(
        deferredLineWaiters.begin(), deferredLineWaiters.end(),
        [id](const auto &line) { return line.requestId == id; }),
        deferredLineWaiters.end());
}

void
BtbPrefetchHost::demandAccess(ThreadID tid, const RequestPtr &req,
                             bool cacheHit, bool prefetchHit, bool wrongPath,
                             bool continuation)
{
    plugin.onL1IDemandAccess(
        tid, req->getVaddr() & ~Addr(63), req->getPaddr() & ~Addr(63),
        req->isSecure(), cacheHit, prefetchHit, wrongPath, continuation);
}

} // namespace gem5::branch_prediction::btb_pred
