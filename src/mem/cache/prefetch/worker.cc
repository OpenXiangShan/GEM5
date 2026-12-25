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
               "TPL2 hints dropped by worker filtering")
{
}

void
WorkerPrefetcher::rxHint(BaseMMU::Translation *dpp)
{
    auto ptr = reinterpret_cast<DeferredPacket *>(dpp);
    const bool tpl2 = ptr->pfInfo.getXsMetadata().prefetchSource ==
        PrefetchSourceType::TPL2;
    if (tpl2) {
        ++workerStats.tpl2Received;
        const auto &metadata = ptr->pfInfo.getXsMetadata();
        const Addr addr = ptr->pfInfo.getAddr();
        DPRINTF(TPReplay,
                "ev=l2_received tick=%llu src=TPL2 cid=%llu line=%llu "
                "addr=%#llx host=%d\n",
                (unsigned long long)curTick(),
                (unsigned long long)metadata.prefetchCandidateId,
                (unsigned long long)(addr / blkSize),
                (unsigned long long)addr, ptr->pfahead_host);
    }

    // ignore if pfahead_host > itself level
    if ((ptr->pfahead ? (ptr->pfahead_host <= cache->level()) : true) &&
        (ptr->pfInfo.getXsMetadata().prefetchSource == PrefetchSourceType::SStream)) {
        Addr filter_key = sharedFilterKey(ptr->pfInfo, ptr->pfInfo.getAddr());
        if (pfLRUFilter.contains(filter_key)) {
            DPRINTF(WorkerPref,
                    "Worker: offload: [%lx, %d] skip recently in "
                    "localBuffer\n",
                    ptr->pfInfo.getAddr(), ptr->pfahead_host);
            return;
        }
        pfLRUFilter.insert(filter_key, 0);
    }

    workerStats.hintsReceived++;

    DPRINTF(WorkerPref, "Worker: put [%lx, %d] into localBuffer(size:%lu)\n", ptr->pfInfo.getAddr(), ptr->pfahead_host,
            localBuffer.size());
    localBuffer.push_back(*ptr);

    if (!transferEvent->scheduled()) {
        schedule(transferEvent, nextCycle());
    }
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
        auto drop_local_packet = [this, &dpp_it]() {
            prefetchDropped(*dpp_it);
            if (dpp_it->pkt != nullptr) {
                delete dpp_it->pkt;
                dpp_it->pkt = nullptr;
            }
        };
        if (queueFilter) {
            if (alreadyInQueue(pfq, dpp_it->pfInfo, dpp_it->priority)) {
                drop_local_packet();
                traceDrop("pfq");
                DPRINTF(WorkerPref, "Worker: [%lx, %d] was already in pfq\n", dpp_it->pfInfo.getAddr(),
                        dpp_it->pfahead_host);
            } else if (alreadyInQueue(pfqMissingTranslation, dpp_it->pfInfo,
                                      dpp_it->priority)) {
                drop_local_packet();
                traceDrop("pfq_translation");
                DPRINTF(WorkerPref, "Worker: [%lx, %d] was already in pfq\n", dpp_it->pfInfo.getAddr(),
                        dpp_it->pfahead_host);
            } else if (!admitPfControlDeferredPacket(*dpp_it)) {
                drop_local_packet();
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
                drop_local_packet();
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
