#include "mem/cache/prefetch/icp.hh"

#include <string_view>

#include "arch/riscv/regs/misc.hh"
#include "base/logging.hh"
#include "base/trace.hh"
#include "cpu/o3/dyn_inst.hh"
#include "debug/InstructionCorrelation.hh"
#include "mem/cache/prefetch/queued.hh"
#include "params/InstructionCorrelationPrefetcher.hh"

namespace gem5::prefetch
{
namespace
{

IcpModel::Instruction
decode(const StaticInst &inst)
{
    using Op = IcpModel::Op;
    std::string_view name = inst.getMnemonic();
    if (name.substr(0, 2) == "c_")
        name.remove_prefix(2);
    if (inst.isLoad()) {
        if (name == "ld" || name == "ldsp")
            return {Op::Load, uint64_t(inst.getImm()), 8};
        if (name == "lw" || name == "lwsp" || name == "lwu")
            return {Op::Load, uint64_t(inst.getImm()), 4, name != "lwu"};
        if (name == "lh" || name == "lhu")
            return {Op::Load, uint64_t(inst.getImm()), 2, name == "lh"};
        if (name == "lb" || name == "lbu")
            return {Op::Load, uint64_t(inst.getImm()), 1, name == "lb"};
        return {};
    }

    if (name == "addi4spn" || name == "addi16sp")
        name = "addi";
    const bool word = !name.empty() && name.back() == 'w';
    if (word)
        name.remove_suffix(1);
    const bool immediate = !name.empty() && name.back() == 'i';
    if (immediate)
        name.remove_suffix(1);

    Op op = Op::Unsupported;
    if (name == "add")
        op = Op::Add;
    else if (name == "sub")
        op = Op::Sub;
    else if (name == "sll")
        op = Op::Shl;
    else if (name == "srl")
        op = Op::Shr;
    else if (name == "sra")
        op = Op::Sar;
    else if (name == "and")
        op = Op::And;
    else if (name == "or")
        op = Op::Or;
    else if (name == "xor")
        op = Op::Xor;

    return {op, uint64_t(inst.getImm()), 0, false, word, immediate};
}

int
integerTag(PhysRegIdPtr reg)
{
    return reg && reg->classValue() == IntRegClass ?
           reg->flatIndex() : IcpModel::NoRegister;
}

bool
basicPrefetch(PrefetchSourceType source)
{
    return source != PrefetchSourceType::PF_NONE &&
           source != PrefetchSourceType::IcpDemand &&
           source != PrefetchSourceType::IcpPrefetch;
}

} // namespace

InstructionCorrelationPrefetcher::InstructionCorrelationPrefetcher(
    const Params &p)
    : ClockedObject(p), cpu(p.cpu),
      queues{dynamic_cast<Queued *>(p.l1_queue),
             dynamic_cast<Queued *>(p.l2_queue),
             dynamic_cast<Queued *>(p.llc_queue)},
      model(p.epoch, p.top_pcs, p.min_misses, p.attempt_limit),
      trainingEvent([this] { train(); }, name() + ".train"),
      replayEvent([this] { replay(); }, name() + ".replay"), stats(this)
{
    fatal_if(!queues[0] || !queues[1] || !queues[2],
             "%s needs the L1D, L2, and LLC prefetch queues", name());
}

void
InstructionCorrelationPrefetcher::regProbeListeners()
{
    using Listener = ProbeListenerArg<InstructionCorrelationPrefetcher,
                                      o3::DynInstPtr>;
    commitListener = cpu->getProbeManager()->connect<Listener>(
        this, "Commit", &InstructionCorrelationPrefetcher::committed);
}

uint64_t
InstructionCorrelationPrefetcher::addressSpace() const
{
    return cpu->readMiscRegNoEffect(RiscvISA::MISCREG_SATP, 0);
}

void
InstructionCorrelationPrefetcher::committed(const o3::DynInstPtr &inst)
{
    if (inst->threadNumber != 0)
        return;
    const auto space = addressSpace();
    if (trainingSpace != space) {
        trainingSpace = space;
        model.clear();
        commits.clear();
        gap = false;
        ++stats.contextResets;
    }
    if (commits.size() == IcpModel::CommitCapacity) {
        gap = true;
        ++stats.commitDropped;
        return;
    }

    IcpModel::Commit record;
    record.pc = inst->pcState().instAddr();
    record.gap = gap;
    gap = false;
    record.inst = decode(*inst->staticInst);
    for (unsigned i = 0;
         i < record.src.size() && i < inst->numSrcRegs(); ++i) {
        auto reg = inst->extRenamedSrcIdx(i);
        const auto tag = integerTag(reg.PhyReg());
        if (tag == IcpModel::NoRegister)
            continue;
        record.src[i] = {tag, cpu->getReg(reg), true};
        if (reg.IEOper())
            record.inst.op = IcpModel::Op::Unsupported;
    }
    for (unsigned i = 0;
         i < record.dest.size() && i < inst->numDestRegs(); ++i) {
        if (inst->staticInst->destRegIdx(i).index() == 0)
            continue;
        record.dest[i] = integerTag(inst->renamedDestIdx(i));
        record.oldDest[i] = integerTag(inst->prevDestIdx(i).PhyReg());
    }
    commits.push_back(record);
    if (!trainingEvent.scheduled())
        schedule(trainingEvent, nextCycle());
}

void
InstructionCorrelationPrefetcher::train()
{
    model.stepTraining();
    for (unsigned i = 0; i < IcpModel::CommitCapacity && !commits.empty(); ++i) {
        const auto installed = model.counts.trees;
        model.retire(commits.front());
        if (model.counts.trees != installed) {
            DPRINTF(InstructionCorrelation, "Training root PC %#x\n",
                    commits.front().pc);
        }
        commits.pop_front();
    }
    if (!commits.empty() || model.needsTrainingCycle())
        schedule(trainingEvent, nextCycle());
}

bool
InstructionCorrelationPrefetcher::validAccess(PacketPtr pkt) const
{
    const auto &req = pkt->req;
    return trainingSpace && req->hasPC() && req->hasPaddr() &&
           req->hasContextId() && req->contextId() ==
               cpu->getContext(0)->contextId() &&
           addressSpace() == *trainingSpace &&
           !req->isUncacheable() && !req->isInstFetch() &&
           !req->isCacheMaintenance();
}

void
InstructionCorrelationPrefetcher::access(unsigned level, PacketPtr pkt,
                                         bool miss,
                                         PrefetchSourceType block_source)
{
    if (pkt->isRead() && !pkt->cmd.isSWPrefetch() &&
        !pkt->cmd.isHWPrefetch() && !pkt->req->isPrefetch() &&
        validAccess(pkt)) {
        model.access(level, pkt->req->getPC(),
                     pkt->req->getPaddr() % IcpModel::LineBytes,
                     miss, basicPrefetch(block_source));
    }
}

void
InstructionCorrelationPrefetcher::fill(unsigned level, PacketPtr target,
                                       PacketPtr response)
{
    if (!target->isRead() || target->cmd.isSWPrefetch() ||
        !validAccess(target) || response->isError() ||
        !response->hasData() || response->getSize() != IcpModel::LineBytes)
        return;

    const auto &req = target->req;
    const auto source = req->hasXsMetadata() ?
                        req->getXsMetadata().prefetchSource :
                        req->getPFSource();
    const bool demand = !req->isPrefetch() && !target->cmd.isHWPrefetch();
    if (!demand && !basicPrefetch(source))
        return;

    const Addr addr = req->getPaddr();
    const unsigned offset = addr % IcpModel::LineBytes;
    if (addr - offset != response->getAddr())
        return;

    const auto old_replays = model.counts.replays;
    model.fill(req->getPC(), response->getConstPtr<uint8_t>(), offset,
               req->getSize(), {req->contextId(), *trainingSpace,
                                target->isSecure(), demand, level});
    if (model.counts.replays != old_replays) {
        DPRINTF(InstructionCorrelation,
                "Fill trigger level=%d demand=%d pc=%#x paddr=%#x\n",
                level, demand, req->getPC(), addr);
    }
    if (model.needsReplayCycle() && !replayEvent.scheduled())
        schedule(replayEvent, nextCycle());
}

void
InstructionCorrelationPrefetcher::replay()
{
    const auto prediction = model.stepReplay();
    if (prediction) {
        const auto &origin = prediction->origin;
        const unsigned destination = origin.demand ? 3 : origin.level;
        const auto source = origin.demand ? PrefetchSourceType::IcpDemand :
                                            PrefetchSourceType::IcpPrefetch;
        bool accepted = false;
        if (addressSpace() == origin.addressSpace) {
            accepted = queues[destination - 1]->enqueueIcp(
                prediction->target, prediction->pc, origin.context,
                origin.secure, source,
                [this, space = origin.addressSpace] {
                    return addressSpace() == space;
                });
        }
        if (!accepted)
            ++stats.rejected;
        DPRINTF(InstructionCorrelation,
                "Predict pc=%#x va=%#x destination=%d accepted=%d\n",
                prediction->pc, prediction->target, destination, accepted);
    }
    if (model.needsReplayCycle())
        schedule(replayEvent, nextCycle());
}

InstructionCorrelationPrefetcher::Stats::Stats(
    InstructionCorrelationPrefetcher *owner)
    : statistics::Group(owner),
      ADD_STAT(commitDropped, statistics::units::Count::get(),
               "Commit records dropped when ICP FIFO was full"),
      ADD_STAT(contextResets, statistics::units::Count::get(),
               "New ICP address spaces"),
      ADD_STAT(rejected, statistics::units::Count::get(),
               "Predictions rejected before translation"),
      ADD_STAT(epochs, statistics::units::Count::get(), "Classification epochs"),
      ADD_STAT(trees, statistics::units::Count::get(), "Dependency trees begun"),
      ADD_STAT(installed, statistics::units::Count::get(), "Edges installed"),
      ADD_STAT(replacements, statistics::units::Count::get(), "Edges evicted"),
      ADD_STAT(limitCommits, statistics::units::Count::get(),
               "Trees reaching the commit limit"),
      ADD_STAT(limitNodes, statistics::units::Count::get(),
               "Trees reaching the node limit"),
      ADD_STAT(gaps, statistics::units::Count::get(), "FIFO sequence gaps"),
      ADD_STAT(unsupported, statistics::units::Count::get(),
               "Paths stopped by unsupported operations"),
      ADD_STAT(demandFills, statistics::units::Count::get(),
               "Demand target data returns"),
      ADD_STAT(prefetchFills, statistics::units::Count::get(),
               "Basic prefetch target data returns"),
      ADD_STAT(aliases, statistics::units::Count::get(),
               "Ambiguous compressed PC tags"),
      ADD_STAT(replayDropped, statistics::units::Count::get(),
               "Nodes dropped at the replay FIFO capacity"),
      ADD_STAT(noConfidence, statistics::units::Count::get(),
               "Replay nodes missing a confident source"),
      ADD_STAT(candidates, statistics::units::Count::get(),
               "Replay predictions delivered to the translation boundary")
{
    auto &counts = owner->model.counts;
    counters = &counts;
    epochs.scalar(counts.epochs);
    trees.scalar(counts.trees);
    installed.scalar(counts.installed);
    replacements.scalar(counts.replacements);
    limitCommits.scalar(counts.limitCommits);
    limitNodes.scalar(counts.limitNodes);
    gaps.scalar(counts.gaps);
    unsupported.scalar(counts.unsupported);
    demandFills.scalar(counts.demandFills);
    prefetchFills.scalar(counts.prefetchFills);
    aliases.scalar(counts.aliases);
    replayDropped.scalar(counts.replayDropped);
    noConfidence.scalar(counts.noConfidence);
    candidates.scalar(counts.candidates);
}

void
InstructionCorrelationPrefetcher::Stats::resetStats()
{
    statistics::Group::resetStats();
    *counters = {};
}

} // namespace gem5::prefetch
