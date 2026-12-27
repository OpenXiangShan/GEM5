#include "mem/cache/prefetch/worker.hh"

#include "debug/TPReplay.hh"
#include "debug/WorkerPref.hh"
#include "mem/cache/base.hh"

namespace gem5
{

GEM5_DEPRECATED_NAMESPACE(Prefetcher, prefetch);
namespace prefetch
{

WorkerPrefetcher::WorkerPrefetcher(const WorkerPrefetcherParams &p)
    : Queued(p),
      workerStats(this),
      pfLRUFilter(256)
{
    //Event *event = new EventFunctionWrapper([this]{ enableFunctionTrace(); }, name(), true);
    transferEvent = new EventFunctionWrapper([this](){
        transfer();
    },name(),false);
}

WorkerPrefetcher::WorkerStats::WorkerStats(statistics::Group *parent)
    : statistics::Group(parent),
      ADD_STAT(hintsReceived, statistics::units::Count::get(),
               "Number of hints received"),
      ADD_STAT(hintsOffloaded, statistics::units::Count::get(),
               "Number of hints offloaded"),
      ADD_STAT(tpl2Received, statistics::units::Count::get(),
               "TPL2 hints received by the worker"),
      ADD_STAT(tpl2Queued, statistics::units::Count::get(),
               "TPL2 hints accepted into the local prefetch queue"),
      ADD_STAT(tpl2Dropped, statistics::units::Count::get(),
               "TPL2 hints dropped by worker filtering"),
      ADD_STAT(localBufferFull, statistics::units::Count::get(),
               "New-source hints rejected by the bounded local buffer")
{
}

bool
WorkerPrefetcher::enqueueReceivedHint(DeferredPacket &incoming,
                                      bool bound_new_sources)
{
    auto &dpp = incoming;
    const auto source = dpp.pfInfo.getXsMetadata().prefetchSource;
    const bool tpl2 = source ==
        PrefetchSourceType::TPL2;
    if (tpl2) {
        ++workerStats.tpl2Received;
        const auto &metadata = dpp.pfInfo.getXsMetadata();
        const Addr addr = dpp.pfInfo.getAddr();
        DPRINTF(TPReplay,
                "ev=l2_received tick=%llu src=TPL2 cid=%llu line=%llu "
                "addr=%#llx host=%d\n",
                (unsigned long long)curTick(),
                (unsigned long long)metadata.prefetchCandidateId,
                (unsigned long long)(addr / blkSize),
                (unsigned long long)addr, dpp.pfahead_host);
    }

    // ignore if pfahead_host > itself level
    if ((dpp.pfahead ? (dpp.pfahead_host <= cache->level()) : true) &&
        (source == PrefetchSourceType::SStream)) {
        Addr filter_key = sharedFilterKey(dpp.pfInfo, dpp.pfInfo.getAddr());
        if (pfLRUFilter.contains(filter_key)) {
            DPRINTF(WorkerPref,
                    "Worker: offload: [%lx, %d] skip recently in "
                    "localBuffer\n",
                    dpp.pfInfo.getAddr(), dpp.pfahead_host);
            return false;
        }
        pfLRUFilter.insert(filter_key, 0);
    }

    workerStats.hintsReceived++;

    if (bound_new_sources &&
        (source == PrefetchSourceType::LLDPScan ||
         source == PrefetchSourceType::TPL2) &&
        localBuffer.size() >= queueSize) {
        ++workerStats.localBufferFull;
        prefetchDropped(dpp);
        delete dpp.pkt;
        dpp.pkt = nullptr;
        return false;
    }

    DPRINTF(WorkerPref, "Worker: put [%lx, %d] into localBuffer(size:%lu)\n", dpp.pfInfo.getAddr(), dpp.pfahead_host,
            localBuffer.size());
    localBuffer.push_back(dpp);

    if (!transferEvent->scheduled()) {
        schedule(transferEvent, nextCycle());
    }
    return true;
}

void
WorkerPrefetcher::rxHint(BaseMMU::Translation *translation)
{
    auto *ptr = static_cast<DeferredPacket *>(translation);
    enqueueReceivedHint(*ptr, false);
}

void
WorkerPrefetcher::transfer()
{
    // ignore information of pfi, grab the information from the local buffer
    unsigned count = 0;
    auto dpp_it = localBuffer.begin();
    while (count < depth && !localBuffer.empty()) {
        const bool tpl2 = dpp_it->pfInfo.getXsMetadata().prefetchSource ==
            PrefetchSourceType::TPL2;
        const uint64_t traceId =
            dpp_it->pfInfo.getXsMetadata().prefetchCandidateId;
        const Addr traceAddr = dpp_it->pfInfo.getAddr();
        auto traceDrop = [&](const char *reason) {
            if (!tpl2)
                return;
            ++workerStats.tpl2Dropped;
            DPRINTF(TPReplay,
                    "ev=l2_dropped tick=%llu src=TPL2 cid=%llu line=%llu "
                    "addr=%#llx reason=%s\n",
                    (unsigned long long)curTick(),
                    (unsigned long long)traceId,
                    (unsigned long long)(traceAddr / blkSize),
                    (unsigned long long)traceAddr, reason);
        };
        auto traceQueued = [&]() {
            if (!tpl2)
                return;
            ++workerStats.tpl2Queued;
            DPRINTF(TPReplay,
                    "ev=l2_queued tick=%llu src=TPL2 cid=%llu line=%llu "
                    "addr=%#llx queue=%llu\n",
                    (unsigned long long)curTick(),
                    (unsigned long long)traceId,
                    (unsigned long long)(traceAddr / blkSize),
                    (unsigned long long)traceAddr,
                    (unsigned long long)pfq.size());
        };
        auto drop_local_packet = [this, &dpp_it](bool queue_rejected) {
            if (queue_rejected)
                prefetchQueueRejected(*dpp_it);
            else
                prefetchDropped(*dpp_it);
            if (dpp_it->pkt != nullptr) {
                delete dpp_it->pkt;
                dpp_it->pkt = nullptr;
            }
        };
        if (queueFilter) {
            if (alreadyInQueue(pfq, dpp_it->pfInfo, dpp_it->priority)) {
                drop_local_packet(true);
                traceDrop("pfq");
                DPRINTF(WorkerPref, "Worker: [%lx, %d] was already in pfq\n", dpp_it->pfInfo.getAddr(),
                        dpp_it->pfahead_host);
            } else if (alreadyInQueue(pfqMissingTranslation, dpp_it->pfInfo,
                                      dpp_it->priority)) {
                drop_local_packet(true);
                traceDrop("pfq_translation");
                DPRINTF(WorkerPref, "Worker: [%lx, %d] was already in pfq\n", dpp_it->pfInfo.getAddr(),
                        dpp_it->pfahead_host);
            } else if (!admitPfControlDeferredPacket(*dpp_it)) {
                drop_local_packet(true);
                traceDrop("policy");
                DPRINTF(WorkerPref, "Worker: [%lx, %d] dropped by PF control admission\n",
                        dpp_it->pfInfo.getAddr(), dpp_it->pfahead_host);
            } else {
                addToQueue(pfq, *dpp_it);
                traceQueued();
                DPRINTF(WorkerPref, "Worker: put [%lx, %d] into local pfq\n", dpp_it->pfInfo.getAddr(),
                        dpp_it->pfahead_host);
            }
        } else {
            if (!admitPfControlDeferredPacket(*dpp_it)) {
                drop_local_packet(true);
                traceDrop("policy");
                DPRINTF(WorkerPref, "Worker: [%lx, %d] dropped by PF control admission\n",
                        dpp_it->pfInfo.getAddr(), dpp_it->pfahead_host);
            } else {
                addToQueue(pfq, *dpp_it);
                traceQueued();
                DPRINTF(WorkerPref, "Worker: put [%lx, %d] into local pfq\n", dpp_it->pfInfo.getAddr(),
                        dpp_it->pfahead_host);
            }
        }
        dpp_it = localBuffer.erase(dpp_it);
        count++;
        latestTransferTick = curTick();
    }
    if (!localBuffer.empty() && !transferEvent->scheduled()) {
        schedule(transferEvent, nextCycle());
    }
}

}  // namespace prefetch
}  // namespace gem5
