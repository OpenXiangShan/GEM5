#include "mem/cache/prefetch/temporal.hh"

#include "cpu/base.hh"
#include "debug/TemporalPrefetcher.hh"
#include "mem/cache/prefetch/lldp_tp_cooperation.hh"
#include "params/TemporalPrefetcher.hh"

namespace gem5::prefetch
{
TemporalPrefetcher::TPStats::TPStats(statistics::Group *parent,
    unsigned metaSetsCount, unsigned samplerSetsCount)
    : statistics::Group(parent, "tp"),
      ADD_STAT(trains, statistics::units::Count::get(), "Demand load observations"),
      ADD_STAT(filterHits, statistics::units::Count::get(), "Filter PC hits"),
      ADD_STAT(samplerHits, statistics::units::Count::get(), "Sampler base address hits"),
      ADD_STAT(pairs, statistics::units::Count::get(), "Pairs sent to Recorder"),
      ADD_STAT(records, statistics::units::Count::get(), "Records installed in Meta/Data"),
      ADD_STAT(recorderReplacements, statistics::units::Count::get(), "Partial records emitted on replacement"),
      ADD_STAT(metaHits, statistics::units::Count::get(), "Trigger hits in Meta/Data"),
      ADD_STAT(metaBlocked, statistics::units::Count::get(), "Confidence blocked record installs"),
      ADD_STAT(issueBlocked, statistics::units::Count::get(), "Confidence blocked groups"),
      ADD_STAT(issueProbes, statistics::units::Count::get(), "Sparse group probes"),
      ADD_STAT(metaProbes, statistics::units::Count::get(), "Sparse install probes"),
      ADD_STAT(candidates, statistics::units::Count::get(), "TP replay candidates"),
      ADD_STAT(queued, statistics::units::Count::get(), "TP accepted queue entries"),
      ADD_STAT(useful, statistics::units::Count::get(), "TP useful feedback"),
      ADD_STAT(late, statistics::units::Count::get(), "TP late feedback"),
      ADD_STAT(dropped, statistics::units::Count::get(), "TP queue drops"),
      ADD_STAT(ownerExpired, statistics::units::Count::get(), "Bounded feedback owners evicted"),
      ADD_STAT(monitorHits, statistics::units::Count::get(), "First TP line hits"),
      ADD_STAT(monitorUnused, statistics::units::Count::get(), "Unused TP evictions"),
      ADD_STAT(accuracyWindows, statistics::units::Count::get(), "Completed TP accuracy windows"),
      ADD_STAT(backoffs, statistics::units::Count::get(), "Low-accuracy pauses"),
      ADD_STAT(pausedCycles, statistics::units::Cycle::get(), "TP send cycles disabled"),
      ADD_STAT(backoffDrops, statistics::units::Count::get(), "Queued TP requests cancelled"),
      ADD_STAT(pausedGroups, statistics::units::Count::get(), "Native TP groups suppressed"),
      ADD_STAT(pausedCooperative, statistics::units::Count::get(), "Cooperative TP targets suppressed"),
      ADD_STAT(trainRoles, statistics::units::Count::get(), "LLDP roles on training PCs"),
      ADD_STAT(recordRoles, statistics::units::Count::get(), "LLDP roles on replay records"),
      ADD_STAT(roleSets, statistics::units::Count::get(), "Role table set access/eviction/occupancy"),
      ADD_STAT(filterSets, statistics::units::Count::get(), "Filter set access/eviction/occupancy"),
      ADD_STAT(samplerSets, statistics::units::Count::get(), "Sampler set access/eviction/occupancy"),
      ADD_STAT(recorderSets, statistics::units::Count::get(), "Recorder set access/eviction/occupancy"),
      ADD_STAT(metaSets, statistics::units::Count::get(), "Meta set access/eviction/occupancy"),
      ADD_STAT(confidenceSets, statistics::units::Count::get(),
               "Confidence set access/eviction/occupancy"),
      ADD_STAT(feedbackEvents, statistics::units::Count::get(),
               "TP candidate lifecycle events"),
      ADD_STAT(previousWindowFeedback, statistics::units::Count::get(),
               "Lifecycle events for earlier-window candidates"),
      ADD_STAT(recordControl, statistics::units::Count::get(),
               "TP record feedback control events"),
      ADD_STAT(trainingActivity, statistics::units::Count::get(),
               "Raw observations and consecutive-line training activity"),
      ADD_STAT(compressionPotential, statistics::units::Count::get(),
               "Accepted records with lossless signed 16-bit relative lines"),
      ADD_STAT(compressionStorage, statistics::units::Count::get(),
               "Compact/full record pool allocations and resident records"),
      ADD_STAT(onlineRoleKinds, statistics::units::Count::get(),
               "Role observations by integer/FP producer and consumer"),
      ADD_STAT(replacementControl, statistics::units::Count::get(),
               "RRIP aging and first-use promotion"),
      ADD_STAT(policyControl, statistics::units::Count::get(),
               "TP retention and feedback-guided training activity"),
      ADD_STAT(effectFeedback, statistics::units::Count::get(),
               "Actual sends and independent load/residency outcomes"),
      ADD_STAT(trainingKinds, statistics::units::Count::get(),
               "Training observations by scalar type and LLDP roles"),
      ADD_STAT(lifecycleKinds, statistics::units::Count::get(),
               "Queued/sent/timely/unused candidates by trigger type/role"),
      ADD_STAT(storageKinds, statistics::units::Count::get(),
               "Installed/evicted records by scalar type/role"),
      ADD_STAT(rolelessTraining, statistics::units::Count::get(),
               "Cooperative TP training decisions for roleless hits")
{
    const std::array<const char *, unsigned(FeedbackEvent::Count)> events = {
        "queued", "sent", "timely", "notReady", "permissionMiss",
        "lateDemand", "unused", "cacheDuplicate", "mshrDuplicate",
        "wbDuplicate", "dropped", "expired", "staleRecord",
        "duplicateTerminal", "unknown", "generationExpired", "unownedSent",
        "readTimely", "otherTimely"};
    feedbackEvents.init(events.size());
    previousWindowFeedback.init(events.size());
    for (unsigned i = 0; i < events.size(); ++i) {
        feedbackEvents.subname(i, events[i]);
        previousWindowFeedback.subname(i, events[i]);
    }
    const std::array<const char *, 6> controls = {
        "blocked", "probes", "sameContentRefresh", "staleFeedback",
        "generationWrap", "sentCost"};
    recordControl.init(controls.size());
    for (unsigned i = 0; i < controls.size(); ++i)
        recordControl.subname(i, controls[i]);
    const std::array<const char *, 6> activity = {
        "sameLine", "coalesced", "probes", "crossLine",
        "crossLineTrained", "samplerWrites"};
    trainingActivity.init(activity.size());
    for (unsigned i = 0; i < activity.size(); ++i)
        trainingActivity.subname(i, activity[i]);
    const std::array<const char *, 8> poolMetrics = {
        "compactWrites", "fullWrites", "fallback", "failure", "formatSwitch",
        "compactLive", "fullLive", "hostPayloadBytes"};
    compressionStorage.init(poolMetrics.size());
    for (unsigned i = 0; i < poolMetrics.size(); ++i)
        compressionStorage.subname(i, poolMetrics[i]);
    compressionPotential.init(3);
    compressionPotential.subname(0, "encodableRecords");
    compressionPotential.subname(1, "installedLines");
    compressionPotential.subname(2, "encodableLines");
    onlineRoleKinds.init(4);
    for (unsigned i = 0; i < 4; ++i)
        onlineRoleKinds.subname(i, std::to_string(i));
    replacementControl.init(3);
    replacementControl.subname(0, "roleProbe");
    replacementControl.subname(1, "rripAge");
    replacementControl.subname(2, "timelyPromotion");
    const std::array<const char *, 3> policyNames = {
        "qualityReads", "bypassPairs", "samplerWriteSkips"};
    policyControl.init(policyNames.size());
    for (unsigned i = 0; i < policyNames.size(); ++i)
        policyControl.subname(i, policyNames[i]);
    const std::array<const char *, 5> effects = {
        "sent", "loadHit", "timely", "late", "noLoadHit"};
    effectFeedback.init(12);
    for (unsigned group = 0; group < 2; ++group)
        for (unsigned i = 0; i < effects.size(); ++i)
            effectFeedback.subname(group * 5 + i,
                std::string(group ? "dependent_" : "ordinary_") + effects[i]);
    effectFeedback.subname(10, "unresolvedOwnerExpired");
    effectFeedback.subname(11, "unownedEvent");
    const std::array<const char *, 3> kinds = {"integer", "fp", "unknown"};
    const std::array<const char *, 4> roles = {
        "ordinary", "producer", "consumer", "both"};
    const std::array<const char *, 4> lifecycle = {
        "queued", "sent", "timely", "unused"};
    const std::array<const char *, 3> storage = {"install", "evict", "probe"};
    trainingKinds.init(12);
    lifecycleKinds.init(48);
    storageKinds.init(36);
    constexpr std::array<const char *, 5> decisions = {
        "trials", "protected", "restored", "sampled", "skipped"};
    rolelessTraining.init(decisions.size()).flags(statistics::nozero);
    for (unsigned i = 0; i < decisions.size(); ++i)
        rolelessTraining.subname(i, decisions[i]);
    for (unsigned kind = 0; kind < 3; ++kind)
        for (unsigned role = 0; role < 4; ++role) {
            const unsigned index = kind * 4 + role;
            const auto label = std::string(kinds[kind]) + "_" + roles[role];
            trainingKinds.subname(index, label);
            for (unsigned event = 0; event < lifecycle.size(); ++event)
                lifecycleKinds.subname(event * 12 + index,
                    std::string(lifecycle[event]) + "_" + label);
            for (unsigned event = 0; event < storage.size(); ++event)
                storageKinds.subname(event * 12 + index,
                    std::string(storage[event]) + "_" + label);
        }
    const std::array<statistics::Vector *, 6> tables = {
        &roleSets, &filterSets, &samplerSets, &recorderSets,
        &metaSets, &confidenceSets};
    const std::array<unsigned, 6> sets = {
        temporal::Engine::ROLE_SETS, temporal::Engine::FILTER_SETS, samplerSetsCount,
        temporal::Engine::RECORDER_SETS, metaSetsCount,
        temporal::Engine::CONF_SETS};
    const std::array<const char *, 3> metrics = {
        "access", "eviction", "occupancy"};
    for (unsigned table = 0; table < tables.size(); ++table) {
        tables[table]->init(sets[table] * metrics.size());
        for (unsigned metric = 0; metric < metrics.size(); ++metric)
            for (unsigned set = 0; set < sets[table]; ++set)
                tables[table]->subname(metric * sets[table] + set,
                    std::string(metrics[metric]) + "_" + std::to_string(set));
    }
    for (auto *vector : {&trainRoles, &recordRoles}) {
        vector->init(4);
        vector->subname(0, "ordinary");
        vector->subname(1, "producer");
        vector->subname(2, "consumer");
        vector->subname(3, "both");
    }
}

TemporalPrefetcher::TemporalPrefetcher(const TemporalPrefetcherParams &p)
    : Queued(p), engine(p.record_length),
      trainingCPU(p.training_cpu), throttleCycles(p.throttle_cycles),
      monitor(p.enable_accuracy_monitor, p.accuracy_window,
              p.unused_threshold, p.backoff_cycles),
      stats(this, temporal::Engine::META_SETS, engine.samplerSets())
{
    fatal_if(p.record_length < 9 || p.record_length > 16 || !throttleCycles,
             "TP requires record_length in [9,16] and a positive throttle");
    engine.setInvalidationHandler([this](unsigned slot) {
        invalidateRecord(slot);
    });
}

bool
TemporalPrefetcher::owns(uint64_t id) const
{
    return id && (id >> 48) == requestorId;
}

void
TemporalPrefetcher::event(FeedbackEvent kind, const Owner *owner)
{
    stats.feedbackEvents[unsigned(kind)]++;
    if (owner && owner->window != feedbackWindow)
        stats.previousWindowFeedback[unsigned(kind)]++;
    if (owner) {
        const int index = kind == FeedbackEvent::Queued ? 0 :
            kind == FeedbackEvent::Sent ? 1 :
            kind == FeedbackEvent::Timely ? 2 :
            kind == FeedbackEvent::Unused ? 3 : -1;
        if (index >= 0)
            stats.lifecycleKinds[index * 12 + owner->kindRole]++;
    }
}

void
TemporalPrefetcher::invalidateRecord(unsigned slot)
{
    for (auto &[id, owner] : owners) {
        if (owner.record.slot() == slot && !owner.record.settled()) {
            owner.record.settle();
            event(FeedbackEvent::GenerationExpired, &owner);
        }
    }
}

void
TemporalPrefetcher::finish(uint64_t id, FeedbackEvent kind,
    std::optional<temporal::FeedbackKind> reward)
{
    if (!owns(id))
        return;
    const auto it = owners.find(id);
    if (it == owners.end()) {
        event(FeedbackEvent::Unknown);
        return;
    }
    auto &owner = it->second;
    if (owner.record.settled()) {
        event(FeedbackEvent::DuplicateTerminal, &owner);
        return;
    }
    event(kind, &owner);
    if (reward) {
        if (*reward == temporal::FeedbackKind::Timely ||
            *reward == temporal::FeedbackKind::PermissionMiss)
            stats.useful++;
        else if (*reward == temporal::FeedbackKind::Late)
            stats.late++;
        if (!engine.feedback(owner.record, *reward)) {
            event(FeedbackEvent::StaleRecord, &owner);
        }
    }
    // Preserve the v3.1 PC credit, independently of record replacement.
    if (kind == FeedbackEvent::Timely || kind == FeedbackEvent::NotReady ||
        kind == FeedbackEvent::PermissionMiss)
        engine.useful(owner.pc, owner.context, false);
    else if (kind == FeedbackEvent::LateDemand ||
             kind == FeedbackEvent::MshrDuplicate) {
        engine.useful(owner.pc, owner.context, true);
        if (kind == FeedbackEvent::MshrDuplicate)
            stats.late++;
    }
    // A demand may merge after MSHR allocation but before downstream send.
    // Keep the sent bit independently so that send is still counted once.
    owner.record.settle();
}

void
TemporalPrefetcher::DependenceListener::notify(const o3::XsDynInstMetaPtr &meta)
{
    if (!meta || meta->squashed ||
        !meta->lldpChain.valid ||
        meta->lldpContext == InvalidContextID)
        return;
    const unsigned kind = unsigned(meta->lldpChain.producerFloating) * 2 +
        !meta->lldpLoad;
    parent.stats.onlineRoleKinds[kind]++;
    parent.engine.mark(meta->lldpChain.producerPC, meta->lldpContext, 1);
    parent.engine.mark(meta->instAddr, meta->lldpContext, 2);
}

void
TemporalPrefetcher::regProbeListeners()
{
    Queued::regProbeListeners();
    if (trainingCPU && !dependenceListener)
        dependenceListener = trainingCPU->getProbeManager()->connect<DependenceListener>(*this);
}

lldp::Hint
TemporalPrefetcher::loadTrain(const PacketPtr &pkt, bool miss)
{
    trainLoad(pkt, miss);
    return {};
}

bool
TemporalPrefetcher::trainLoad(const PacketPtr &pkt, bool miss)
{
    if (!pkt->isRead() || !pkt->isDemand() || pkt->req->isPrefetch() ||
        pkt->req->isInstFetch() || pkt->req->isUncacheable() ||
        pkt->req->isCacheMaintenance() || !pkt->req->hasPC() ||
        !pkt->req->hasContextId())
        return false;
    if (pkt->req->hasXsMetadata()) {
        const auto owner = pkt->req->getXsMetadata().instXsMetadata;
        if (owner) {
            if (owner->squashed)
                return false;
            const auto identity = std::make_pair(pkt->req->contextId(), owner->seqNum);
            if (std::find(observedLoads.begin(), observedLoads.end(), identity) != observedLoads.end())
                return false;
            observedLoads.push_back(identity);
            if (observedLoads.size() > 256)
                observedLoads.pop_front();
        }
    }
    const Addr pc = pkt->req->getPC();
    const ContextID context = pkt->req->contextId();
    const auto inst = pkt->req->hasXsMetadata() ?
        pkt->req->getXsMetadata().instXsMetadata : nullptr;
    const uint8_t kind = inst && inst->lldpLoad ? 0 :
        inst && inst->lldpDirectLoad ? 1 : 2;
    const auto role = engine.roles(pc, context);
    stats.trainRoles[role]++;
    stats.trainingKinds[kind * 4 + role]++;
    const Addr line = pkt->req->getPaddr() / blkSize;
    const bool joint = cooperation && LldpTpCooperation::eligible(pkt);
    const auto record = engine.observe(pc, context, line, kind, joint && !miss);
    if (record) {
        if (monitor.paused(curCycle()))
            stats.pausedGroups++;
        else
            replay(pkt, pc, context, line, kind, *record, miss);
    }
    if (joint)
        cooperation->observeEdge(pkt, pc, line, miss,
                                 record ? &record->lines : nullptr);
    return !miss && (role & 1);
}

uint64_t
TemporalPrefetcher::queueCooperativeTarget(const PacketPtr &pkt, Addr pc,
                                          Addr target)
{
    if (monitor.paused(curCycle())) {
        stats.pausedCooperative++;
        return 0;
    }
    PrefetchInfo origin(pkt, pkt->getAddr(), true,
                        Request::XsMetadata(PrefetchSourceType::TP));
    PrefetchInfo candidate(origin, target * blkSize);
    candidateId = (candidateId + 1) & ((1ULL << 48) - 1);
    if (!candidateId)
        ++candidateId;
    const uint64_t id = (uint64_t(requestorId) << 48) | candidateId;
    candidate.setXsMetadata(Request::XsMetadata(
        PrefetchSourceType::TP, 0, temporal::hashPC(pc), 0, id));
    AddrPriority command(target * blkSize, 0, PrefetchSourceType::TP);
    command.isVA = false;
    command.depth = 1;
    return admitPfControlCandidate(PrefetchSourceType::TP) &&
        insert(pkt, candidate, command) ? id : 0;
}

unsigned
TemporalPrefetcher::replay(const PacketPtr &pkt, Addr pc, ContextID context,
    Addr line, uint8_t kind, const temporal::Replay &record, bool miss)
{
    DPRINTF(TemporalPrefetcher, "replay pc=%#x trigger=%#x length=%u roles=%u\n",
            pc, line * blkSize, record.lines.size(), record.roles);
    stats.recordRoles[record.roles]++;
    unsigned accepted = 0;
    for (const auto target : record.lines) {
        if (target == line)
            continue;
        stats.candidates++;
        PrefetchInfo origin(pkt, pkt->req->getPaddr(), miss,
                            Request::XsMetadata(PrefetchSourceType::TP));
        PrefetchInfo candidate(origin, target * blkSize);
        candidateId = (candidateId + 1) & ((1ULL << 48) - 1);
        if (!candidateId)
            ++candidateId;
        const uint64_t id = (uint64_t(requestorId) << 48) | candidateId;
        // Record.pc is already the trigger's 22-bit hash; never hash it twice.
        auto metadata = Request::XsMetadata(
            PrefetchSourceType::TP, 0, record.pc, 0, id);
        candidate.setXsMetadata(metadata);
        AddrPriority command(target * blkSize, 0, PrefetchSourceType::TP);
        command.isVA = false;
        statsQueued.pfIdentified++;
        if (admitPfControlCandidate(PrefetchSourceType::TP) &&
            insert(pkt, candidate, command)) {
            owners[id] = {pc, context, record.reference, feedbackWindow,
                          uint8_t(kind * 4 + record.roles), {}, false};
            ownerOrder.push_back(id);
            event(FeedbackEvent::Queued, &owners.at(id));
            if (ownerOrder.size() > 1024) {
                const auto old = owners.find(ownerOrder.front());
                if (old != owners.end()) {
                    if (old->second.outcome.sent() &&
                        !old->second.outcome.resolved())
                        stats.effectFeedback[10]++;
                    if (!old->second.record.settled()) {
                        stats.ownerExpired++;
                        event(FeedbackEvent::Expired, &old->second);
                    }
                    owners.erase(old);
                }
                ownerOrder.pop_front();
            }
            ++accepted;
            stats.queued++;
        }
    }
    if (accepted)
        engine.issued(pc, context, accepted);
    return accepted;
}

void
TemporalPrefetcher::addToQueue(std::list<DeferredPacket> &queue, DeferredPacket &dpp)
{
    dpp.tick = std::max(dpp.tick, nextSend);
    nextSend = dpp.tick + throttleCycles * clockPeriod();
    Queued::addToQueue(queue, dpp);
    if (packetReady)
        packetReady(dpp.tick);
}

Tick
TemporalPrefetcher::nextPrefetchReadyTime() const
{
    return std::max(Queued::nextPrefetchReadyTime(), nextIssue);
}

bool
TemporalPrefetcher::hasPendingPacket()
{
    return nextPrefetchReadyTime() <= curTick();
}

PacketPtr
TemporalPrefetcher::getPacket()
{
    if (!hasPendingPacket())
        return nullptr;
    PacketPtr pkt = Queued::getPacket();
    if (pkt) {
        nextIssue = curTick() + throttleCycles * clockPeriod();
        DPRINTF(TemporalPrefetcher, "issue pc=%#x pa=%#x id=%llu\n",
                pkt->req->getPC(), pkt->getAddr(),
                pkt->req->getXsMetadata().prefetchCandidateId);
        if (!pfq.empty() && packetReady)
            packetReady(nextPrefetchReadyTime());
    }
    return pkt;
}

void
TemporalPrefetcher::prefetchDropped(const DeferredPacket &dpp)
{
    const auto id = dpp.pfInfo.getXsMetadata().prefetchCandidateId;
    if (cooperation)
        cooperation->onDrop(id);
    finish(id, FeedbackEvent::Dropped);
    stats.dropped++;
}

void
TemporalPrefetcher::resolveLine(bool useful)
{
    if (useful)
        stats.monitorHits++;
    else
        stats.monitorUnused++;
    const auto result = monitor.observe(curCycle(), useful);
    if (result == temporal::AccuracyMonitor::None)
        return;
    stats.accuracyWindows++;
    if (result == temporal::AccuracyMonitor::Disable) {
        stats.backoffs++;
        // Only TP requests live in this child. Use normal drop callbacks
        // so a cancelled cooperative owner is released exactly once.
        const auto dropped = cancelPending([](const auto &) { return true; });
        stats.backoffDrops += dropped;
        DPRINTF(TemporalPrefetcher, "TP accuracy backoff, dropped %u\n",
                dropped);
    }
}

void
TemporalPrefetcher::notifyPrefetchUseful(PrefetchSourceType source, uint64_t id)
{
    Queued::notifyPrefetchUseful(source);
}

void
TemporalPrefetcher::notifyPrefetchDemandHit(PrefetchSourceType source,
    uint64_t id, const PacketPtr &demand, bool ready, bool miss)
{
    Queued::notifyPrefetchUseful(source);
    if (source != PrefetchSourceType::TP)
        return;
    // Only a satisfied demand clears the cache line's prefetched bit.
    // Cooperative sends have no native record owner but still count here.
    if (!miss)
        resolveLine(true);
    const auto it = owners.find(id);
    const bool first = it != owners.end() && !it->second.record.settled();
    if (first && ready)
        event(demand->isRead() ? FeedbackEvent::ReadTimely :
              FeedbackEvent::OtherTimely, &it->second);
    finish(id, ready ? FeedbackEvent::Timely : miss ?
        FeedbackEvent::PermissionMiss : FeedbackEvent::NotReady,
        ready ? temporal::FeedbackKind::Timely :
                temporal::FeedbackKind::PermissionMiss);
}

void
TemporalPrefetcher::notifyPrefetchSent(const PacketPtr &pkt)
{
    if (!pkt->req->hasXsMetadata())
        return;
    const auto &metadata = pkt->req->getXsMetadata();
    const auto id = metadata.prefetchCandidateId;
    if (metadata.prefetchSource != PrefetchSourceType::TP || !owns(id) ||
        (cooperation && metadata.prefetchDepth == 1))
        return;
    const auto it = owners.find(id);
    if (it == owners.end()) {
        event(FeedbackEvent::UnownedSent);
        return;
    }
    panic_if(!pkt->req->hasPC() ||
        pkt->req->getPC() != temporal::hashPC(it->second.pc) ||
        metadata.prefetchProducerPC != pkt->req->getPC() ||
        !pkt->req->hasContextId() ||
        pkt->req->contextId() != it->second.context,
        "TP trigger hashPC/context changed before downstream send");
    outcome(id, temporal::OutcomeEvent::Sent);
    auto &owner = it->second;
    if (owner.record.sent())
        return;
    event(FeedbackEvent::Sent, &owner);
    owner.record.markSent();
}
void
TemporalPrefetcher::outcome(uint64_t id, temporal::OutcomeEvent event)
{
    if (!owns(id))
        return;
    const auto it = owners.find(id);
    if (it == owners.end()) {
        stats.effectFeedback[11]++;
        return;
    }
    auto &owner = it->second;
    const auto pc = temporal::hashPC(owner.pc);
    if (event == temporal::OutcomeEvent::Sent && !owner.outcome.sent()) {
        const auto c = engine.confidenceForHash(pc, owner.context);
        owner.dependent = c && c->dependent;
    }
    const unsigned credit = owner.outcome.advance(event);
    if (!credit)
        return;
    engine.outcome(pc, owner.context, credit);
    for (unsigned i = 0; i < 5; ++i)
        if (credit & (1U << i))
            stats.effectFeedback[unsigned(owner.dependent) * 5 + i]++;
}

void
TemporalPrefetcher::notifyPrefetchRead(uint64_t id, bool hit, bool ready)
{
    outcome(id, !hit ? temporal::OutcomeEvent::Late : ready ?
        temporal::OutcomeEvent::HitReady : temporal::OutcomeEvent::HitDelayed);
}

void
TemporalPrefetcher::notifyPrefetchResidencyEnd(uint64_t id)
{
    outcome(id, temporal::OutcomeEvent::Evicted);
}

void
TemporalPrefetcher::pfHitInCache(PrefetchSourceType source, uint64_t id)
{
    Queued::pfHitInCache(source, id);
    if (source == PrefetchSourceType::TP)
        finish(id, FeedbackEvent::CacheDuplicate);
}
void
TemporalPrefetcher::pfHitInWB(PrefetchSourceType source, uint64_t id)
{
    Queued::pfHitInWB(source, id);
    if (source == PrefetchSourceType::TP)
        finish(id, FeedbackEvent::WbDuplicate);
}
void
TemporalPrefetcher::pfHitInMSHR(PrefetchSourceType source, uint64_t id)
{
    Queued::pfHitInMSHR(source, id);
    if (source == PrefetchSourceType::TP)
        finish(id, FeedbackEvent::MshrDuplicate);
}
void
TemporalPrefetcher::prefetchUnused(PrefetchSourceType source, uint64_t id)
{
    Queued::prefetchUnused(source);
    if (source == PrefetchSourceType::TP) {
        resolveLine(false);
        finish(id, FeedbackEvent::Unused, temporal::FeedbackKind::Unused);
    }
}
void
TemporalPrefetcher::prefetchUnused(Addr, PrefetchSourceType source, uint64_t id)
{
    prefetchUnused(source, id);
}
void
TemporalPrefetcher::notifyPrefetchMerged(uint64_t id)
{
    finish(id, FeedbackEvent::LateDemand, temporal::FeedbackKind::Late);
}

void
TemporalPrefetcher::resetStats()
{
    Queued::resetStats();
    pausedBaseline = monitor.pausedCycles(curCycle());
    ++feedbackWindow;
    // Reset the reporting baseline, preserving the learned state and the
    // engine's lifetime counters (which also drive its aging epochs).
    lastDumpCounters = engine.counters;
    const auto &pool = engine.recordPools();
    lastPoolCounters = {pool.compactWrites, pool.fullWrites, pool.fallbacks,
                        pool.failures, pool.formatSwitches};
    engine.visitTables([](unsigned, auto &table) {
        table.reportedAccesses = table.setAccesses;
        table.reportedEvictions = table.setEvictions;
    });
}

void
TemporalPrefetcher::preDumpStats()
{
    Queued::preDumpStats();
    stats.pausedCycles = monitor.pausedCycles(curCycle()) - pausedBaseline;
    const auto &c = engine.counters;
    const auto &pool = engine.recordPools();
    const std::array<uint64_t, 5> poolCounters = {
        pool.compactWrites, pool.fullWrites, pool.fallbacks,
        pool.failures, pool.formatSwitches};
    for (unsigned i = 0; i < poolCounters.size(); ++i)
        stats.compressionStorage[i] += poolCounters[i] - lastPoolCounters[i];
    lastPoolCounters = poolCounters;
    stats.compressionStorage[5] = pool.compactOccupancy();
    stats.compressionStorage[6] = pool.fullOccupancy();
    stats.compressionStorage[7] = pool.allocatedBytes();
    // Engine counters survive a gem5 statistics reset. Publish increments
    // since the preceding dump or reset, including resets without a dump.
    stats.trains += c.trains - lastDumpCounters.trains;
    stats.filterHits += c.filterHits - lastDumpCounters.filterHits;
    stats.samplerHits += c.samplerHits - lastDumpCounters.samplerHits;
    stats.pairs += c.pairs - lastDumpCounters.pairs;
    stats.records += c.records - lastDumpCounters.records;
    stats.recorderReplacements += c.replacements - lastDumpCounters.replacements;
    stats.metaHits += c.metaHits - lastDumpCounters.metaHits;
    stats.metaBlocked += c.metaBlocked - lastDumpCounters.metaBlocked;
    stats.issueBlocked += c.issueBlocked - lastDumpCounters.issueBlocked;
    stats.issueProbes += c.issueProbes - lastDumpCounters.issueProbes;
    stats.metaProbes += c.metaProbes - lastDumpCounters.metaProbes;
    const std::array<uint64_t, 6> controls = {
        0, 0,
        c.recordRefreshes - lastDumpCounters.recordRefreshes,
        c.staleFeedback - lastDumpCounters.staleFeedback,
        c.generationWraps - lastDumpCounters.generationWraps,
        0};
    for (unsigned i = 0; i < controls.size(); ++i)
        stats.recordControl[i] += controls[i];
    const std::array<uint64_t, 6> activity = {
        c.sameLine - lastDumpCounters.sameLine,
        0, 0,
        c.crossLine - lastDumpCounters.crossLine,
        c.crossLineTrained - lastDumpCounters.crossLineTrained,
        c.samplerWrites - lastDumpCounters.samplerWrites};
    for (unsigned i = 0; i < activity.size(); ++i)
        stats.trainingActivity[i] += activity[i];
    stats.compressionPotential[0] +=
        c.encodableRecords - lastDumpCounters.encodableRecords;
    stats.compressionPotential[1] +=
        c.installedLines - lastDumpCounters.installedLines;
    stats.compressionPotential[2] +=
        c.encodableLines - lastDumpCounters.encodableLines;
    stats.replacementControl[1] += c.rripAges - lastDumpCounters.rripAges;
    stats.replacementControl[2] +=
        c.replacementPromotions - lastDumpCounters.replacementPromotions;
    for (unsigned i = 0; i < 12; ++i) {
        stats.storageKinds[i] +=
            c.installsByKind[i] - lastDumpCounters.installsByKind[i];
        stats.storageKinds[12 + i] +=
            c.evictionsByKind[i] - lastDumpCounters.evictionsByKind[i];
        stats.storageKinds[24 + i] +=
            c.probesByKind[i] - lastDumpCounters.probesByKind[i];
    }
    const std::array<uint64_t, 3> policyDeltas = {
        c.qualityReads - lastDumpCounters.qualityReads,
        c.bypassPairs - lastDumpCounters.bypassPairs,
        c.samplerWriteSkips - lastDumpCounters.samplerWriteSkips};
    for (unsigned i = 0; i < policyDeltas.size(); ++i)
        stats.policyControl[i] += policyDeltas[i];
    const std::array<uint64_t, 5> roleless = {
        c.rolelessTrials - lastDumpCounters.rolelessTrials,
        c.rolelessProtected - lastDumpCounters.rolelessProtected,
        c.rolelessRestored - lastDumpCounters.rolelessRestored,
        c.rolelessSampled - lastDumpCounters.rolelessSampled,
        c.rolelessSkipped - lastDumpCounters.rolelessSkipped};
    for (unsigned i = 0; i < roleless.size(); ++i)
        stats.rolelessTraining[i] += roleless[i];
    lastDumpCounters = c;
    const std::array<statistics::Vector *, 6> vectors = {
        &stats.roleSets, &stats.filterSets, &stats.samplerSets,
        &stats.recorderSets, &stats.metaSets, &stats.confidenceSets};
    engine.visitTables([&](unsigned index, auto &table) {
        const auto sets = table.data.size();
        for (unsigned set = 0; set < sets; ++set) {
            auto &vector = *vectors[index];
            vector[set] += table.setAccesses[set] - table.reportedAccesses[set];
            vector[sets + set] +=
                table.setEvictions[set] - table.reportedEvictions[set];
            vector[2 * sets + set] = std::count_if(
                table.data[set].begin(), table.data[set].end(),
                [](const auto &entry) { return temporal::entryValid(entry); });
            table.reportedAccesses[set] = table.setAccesses[set];
            table.reportedEvictions[set] = table.setEvictions[set];
        }
    });
}
} // namespace gem5::prefetch
