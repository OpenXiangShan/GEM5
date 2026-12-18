#include "mem/cache/prefetch/icp_controller.hh"

#include <algorithm>
#include <string>

#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "mem/cache/prefetch/sms.hh"

namespace gem5::prefetch::icp
{

namespace
{

Load
decodeLoad(const std::string &name)
{
    if (name == "ld" || name == "c_ld" || name == "c_ldsp") return {8, false};
    if (name == "lw" || name == "c_lw" || name == "c_lwsp") return {4, true};
    if (name == "lwu") return {4, false};
    if (name == "lh") return {2, true};
    if (name == "lhu") return {2, false};
    if (name == "lb") return {1, true};
    if (name == "lbu") return {1, false};
    return {};
}

Operation
decodeArithmetic(std::string name, Word imm)
{
    if (name.compare(0, 2, "c_") == 0)
        name.erase(0, 2);
    Operation op;
    op.imm = imm;
    if (name.size() > 3 && name.compare(name.size() - 3, 3, "_uw") == 0) {
        op.unsignedWord = true;
        name.resize(name.size() - 3);
    } else if (name.size() > 1 && name.back() == 'w') {
        op.word = true;
        name.pop_back();
    }
    if (name == "add" || name == "addi" || name == "mv") op.op = Op::Add;
    if (name == "sub") op.op = Op::Sub;
    if (name == "sll" || name == "slli") op.op = Op::Shl;
    if (name == "srl" || name == "srli") op.op = Op::Shr;
    if (name == "sra" || name == "srai") op.op = Op::Sar;
    if (name == "and" || name == "andi") op.op = Op::And;
    if (name == "or" || name == "ori") op.op = Op::Or;
    if (name == "xor" || name == "xori") op.op = Op::Xor;
    if (name == "sh1add") op.op = Op::Sh1Add;
    if (name == "sh2add") op.op = Op::Sh2Add;
    if (name == "sh3add") op.op = Op::Sh3Add;
    return op;
}

unsigned
integerTag(const RegId &reg)
{
    return reg.classValue() == IntRegClass && reg.index() < 32 ?
        reg.index() : 0;
}

} // anonymous namespace

Controller::Controller(XSCompositePrefetcher &pf, Config cfg)
    : statistics::Group(&pf, "icp"), owner(pf), engine(cfg),
      minAccuracy(cfg.minAccuracy),
      skipCovered(cfg.skipCovered),
      feedback(minAccuracy ? std::make_unique<FeedbackFilter>() : nullptr),
      lookahead(cfg.lookahead), destination(cfg.destination),
      hitReplay(cfg.hitReplay), pfPolicy(cfg.pfPolicy),
      floatLeaves(cfg.floatLeaves),
      feedbackPrefetchOnly(cfg.feedbackPrefetchOnly),
      continuations(lookahead ? std::make_unique<ContinuationTable>() : nullptr),
      ADD_STAT(events, statistics::units::Count::get(),
               "Instruction correlation prefetcher activity"),
      tickEvent([this] { tick(); }, pf.name() + ".icp")
{
    const char *names[] = {
        "samplesL1", "samplesL2", "epochs", "trees", "correlations",
        "sourceUpdates", "sourceMisses", "demandMatches", "prefetchMatches",
        "extracted", "candidates", "duplicate", "overflow", "submittedL1",
        "submittedL2", "submittedL3", "filtered", "feedback", "existing",
        "continuations", "hitMatches", "skippedIndirect", "skippedSpatial",
        "restrictedScans", "trimmedExtensions", "sparse",
        "floatLeaves", "denseOffsets"
    };
    static_assert(std::size(names) == NumEvents);
    events.init(NumEvents);
    for (unsigned i = 0; i < NumEvents; ++i)
        events.subname(i, names[i]);
}

void
Controller::connect(BaseCPU *cpu)
{
    fatal_if(!dynamic_cast<o3::CPU *>(cpu) || cpu->numThreads != 1,
             "ICP requires a single-threaded O3 core");
    listener = cpu->getProbeManager()->connect<Listener>(
        this, "Commit", &Controller::commit);
}

void
Controller::commit(const o3::DynInstPtr &inst)
{
    Instruction ins;
    ins.pc = inst->pcState().instAddr();
    bool capture = inst->numSrcRegs() == 2 && engine.needsValues(ins.pc);
    if (!engine.detecting() && !inst->isLoad() && !capture)
        return;
    const auto &si = inst->staticInst;
    if (inst->numDestRegs())
        ins.dest = integerTag(si->destRegIdx(0));
    // At in-order commit architectural names plus invalidation identify
    // the last writer. Read values through the actual renamed operands.
    if (si->supportsLldp() && !inst->isVector() && inst->numSrcRegs() &&
        inst->numSrcRegs() <= 2 && si->srcRegIdx(0).classValue() == IntRegClass &&
        (inst->numSrcRegs() < 2 || si->srcRegIdx(1).classValue() == IntRegClass)) {
        ins.src[0] = integerTag(si->srcRegIdx(0));
        ins.binary = inst->numSrcRegs() == 2;
        if (ins.binary) {
            ins.src[1] = integerTag(si->srcRegIdx(1));
            if (capture) {
                for (unsigned i = 0; i < 2; ++i) {
                    if (ins.src[i])
                        ins.values[i] = inst->getRegOperand(si.get(), i);
                }
            }
        }
        if (inst->isLoad() && !ins.binary) {
            ins.load = decodeLoad(si->getName());
            // Float destinations have no integer producer tag. They can
            // end a chain but their bits never become address operands.
            if (floatLeaves && engine.detecting() && !ins.dest) {
                const auto &name = si->getName();
                if (name == "fld" || name == "c_fld" || name == "c_fldsp") {
                    ins.load = {8, false};
                    ins.floatLeaf = true;
                } else if (name == "flw") {
                    ins.load = {4, false};
                    ins.floatLeaf = true;
                }
            }
            if (ins.load.bytes)
                ins.operation = {Op::Load, Word(si->getImm())};
        } else if (ins.dest && engine.detecting()) {
            ins.operation = decodeArithmetic(si->getName(), si->getImm());
        }
    }
    engine.commit(ins);
}

void
Controller::demand(unsigned level, PacketPtr pkt, bool miss, bool pfHit)
{
    const auto &req = pkt->req;
    if (pkt->isRead() && pkt->isDemand() && !req->isPrefetch() &&
        !req->isUncacheable() && !req->isInstFetch() && req->hasPC() &&
        req->hasContextId() && req->hasVaddr()) {
        engine.demand(level, req->getPC(), req->getVaddr() & 63, miss, pfHit);
        if (level == 1 && feedback &&
            feedback->observe(req->getPC(), req->getVaddr() & ~Word(63)))
            ++engine.counters[Feedback];
    }
}

Scan
Controller::pointerScan(const RequestPtr &req)
{
    if (!req->hasPC() || !req->hasVaddr() || req->isInstFetch())
        return {};
    return engine.pointerScan(req->getPC(), req->getVaddr() & 63,
                              req->isPrefetch());
}

void
Controller::hit(PacketPtr pkt, const uint8_t *line, Tick ready)
{
    if (hitReplay && !pkt->req->isPrefetch() && !pkt->cmd.isHWPrefetch())
        response(1, pkt, line, std::max(curTick(), ready));
}

void
Controller::response(unsigned level, PacketPtr pkt, const uint8_t *line,
                     Tick hitReady)
{
    const auto &req = pkt->req;
    if (!line || !pkt->isRead() || !req->hasPC() || !req->hasVaddr() ||
        !req->hasContextId() || req->isInstFetch() || req->isUncacheable())
        return;
    bool pf = pkt->cmd.isHWPrefetch() || req->isPrefetch();
    unsigned offset = req->getVaddr() & 63;
    unsigned hops = 0;
    if (req->hasXsMetadata() &&
        req->getXsMetadata().prefetchSource == PrefetchSourceType::ICP) {
        if (!pf || !continuations)
            return;
        auto parent = continuations->take(req->getPC(),
            req->getVaddr() & ~Word(63), level);
        if (!parent)
            return;
        offset = parent->offset;
        hops = parent->hops + 1;
        ++engine.counters[Continuations];
        pf = false; // Use the known byte offset, not the PF histogram.
    } else if (pf && pfPolicy) {
        // A pointer scanned by CDP may target a different load from the
        // one whose PC was copied to the prefetch. Spatial hints can also
        // belong to other fields. Keep the baseline prefetch itself.
        auto src = req->hasXsMetadata() ?
            req->getXsMetadata().prefetchSource : PrefetchSourceType::PF_NONE;
        if (src == PrefetchSourceType::CDP) {
            ++engine.counters[SkippedIndirect];
            return;
        }
        if (pfPolicy == 2 && src != PrefetchSourceType::SStream &&
            src != PrefetchSourceType::SStride) {
            ++engine.counters[SkippedSpatial];
            return;
        }
    }
    auto candidates = engine.response(level, req->getPC(), line, offset, pf,
                                      hitReady ? pkt->getSize() : 0);
    for (auto p : candidates) {
        if (hops && p.address == (req->getVaddr() & ~Word(63)))
            continue;
        p.hops = hops;
        if (!pf && destination)
            p.level = destination;
        // Consult the shared filter without inserting. A speculative
        // correlation must not suppress the regular stream that follows.
        if (skipCovered && owner.pfBlockLRUFilter.contains(
                contextKey(p.address, req->contextId()))) {
            ++engine.counters[Existing];
            continue;
        }
        if (feedback && (pf || !feedbackPrefetchOnly) &&
            !feedback->admit(p, minAccuracy)) {
            ++engine.counters[Filtered];
            continue;
        }
        if (queue.size() == 32) {
            ++engine.counters[Overflow];
            continue;
        }
        if (std::any_of(queue.begin(), queue.end(), [&](auto &pending) {
              return pending.prediction.address == p.address &&
                     pending.context == req->contextId();
            })) {
            ++engine.counters[Duplicate];
            continue;
        }
        // Hit data cannot drive a request before the cache read completes.
        Tick ready = std::max(owner.clockEdge(), hitReady) +
                     p.latency * owner.clockPeriod();
        queue.push_back({p, ready, req->contextId(), pkt->isSecure()});
        if (hops)
            break; // One child per continuation avoids exponential fanout.
    }
    if (!queue.empty() && !tickEvent.scheduled())
        owner.schedule(tickEvent, queue.front().ready);
}

void
Controller::tick()
{
    const auto &entry = queue.front();
    const auto &p = entry.prediction;
    // Never retain a packet from a completed MSHR. The descriptor provides
    // identity only. The destination always requires an actual VA translation.
    if (owner.admitPfControlCandidate(PrefetchSourceType::ICP)) {
        auto req = std::make_shared<Request>(p.address, 64, 0,
            owner.requestorId, p.pc, entry.context);
        req->setPaddr(0);
        if (entry.secure)
            req->setFlags(Request::SECURE);
        Packet pkt(req, MemCmd::ReadReq);
        Base::PrefetchInfo info(&pkt, p.address, true,
            Request::XsMetadata(PrefetchSourceType::ICP));
        Queued::AddrPriority command(p.address, 0, PrefetchSourceType::ICP);
        command.forceTranslation = true;
        command.pfahead = p.level > 1;
        command.pfahead_host = p.level;
        if (continuations && p.hops < lookahead && p.level <= 2)
            continuations->track(p);
        ++engine.counters[SubmittedL1 + p.level - 1];
        owner.statsQueued.pfIdentified++;
        owner.insert(&pkt, info, command);
    }
    queue.pop_front();
    if (!queue.empty())
        owner.schedule(tickEvent, std::max(owner.nextCycle(), queue.front().ready));
}

void
Controller::preDumpStats()
{
    statistics::Group::preDumpStats();
    for (unsigned i = 0; i < NumEvents; ++i)
        events[i] = engine.counters[i];
}

void
Controller::resetStats()
{
    engine.counters.fill(0);
    statistics::Group::resetStats();
}

} // namespace gem5::prefetch::icp
