#include "mem/cache/prefetch/mop.hh"

#include "cpu/o3/dyn_inst.hh"
#include "debug/MoPTrace.hh"
#include "params/MoPPrefetcher.hh"

namespace gem5::prefetch
{

// Table I uses one-based IDs. Preserve actual source tags through translation,
// queue arbitration, cache fills, unused evictions and first-use feedback.
static int
sourceId(PrefetchSourceType source)
{
    return source >= enums::MoPPMP && source <= enums::MoPK7 ?
        int(source) - int(enums::MoPPMP) + 1 : 0;
}

MoPPrefetcher::MoPPrefetcher(const MoPPrefetcherParams &p)
    : XSCompositePrefetcher(p), cpu(p.training_cpu),
      xs(p.mop_mode == "xs" || p.mop_mode == "xs-k"),
      engine(p.mop_mode), mopStats(this)
{
    fatal_if(blkSize != 64 || !cpu, "MoP needs 64-byte lines and a CPU");
}

void
MoPPrefetcher::regProbeListeners()
{
    XSCompositePrefetcher::regProbeListeners();
    listener = cpu->getProbeManager()->connect<BranchListener>(*this);
}

void
MoPPrefetcher::BranchListener::notify(const o3::DynInstPtr &inst)
{
    if (inst->isCondCtrl())
        pf.history = ((pf.history << 1) | inst->branching()) & 1023;
}

void
MoPPrefetcher::calculatePrefetch(const PrefetchInfo &pfi,
    std::vector<AddrPriority> &addresses, bool late, PrefetchSourceType source,
    bool repeat)
{
    if (xs)
        XSCompositePrefetcher::calculatePrefetch(pfi, addresses, late, source, repeat);
    if (!pfi.hasPC() || pfi.isWrite() || pfi.isStore())
        return;

    ++mopStats.accesses;
    int late_id = late ? sourceId(source) : 0;
    if (late_id)
        ++mopStats.late[late_id - 1];
    const bool busy = xs && (!addresses.empty() ||
        XSCompositePrefetcher::hasPFRequestsInBuffer());
    auto emit = [&](int id, Addr addr, int level) {
        if (usePFBuffer && PFRequestBuffer.size() >= max_pf_buffer_size) {
            ++mopStats.full;
            return false;
        }
        auto src = PrefetchSourceType(int(enums::MoPPMP) + id - 1);
        AddrPriority request(addr, 1, src, pfi.trigger_info);
        request.pfahead = level > 1;
        request.pfahead_host = level;
        if (usePFBuffer)
            Queued::InsertPFRequestToBuffer(request);
        else
            addresses.push_back(request);
        ++mopStats.admitted[id - 1];
        DPRINTF(MoPTrace, "P %#x %d %#x %d\n", pfi.getPC(), id, addr, level);
        return true;
    };
    auto r = engine.access(pfi.getPC(), pfi.getAddr(), history,
                           pfi.isCacheMiss(), late_id, busy, emit);
    prefetchStats.pfGenerated += r.generated;
    prefetchStats.pfFiltered += r.duplicates;
    mopStats.duplicate += r.duplicates;
    mopStats.residual += r.residual;
    mopStats.throttled += r.throttled;
    if (r.depth)
        ++mopStats.k1Depth[r.depth - 3];
    DPRINTF(MoPTrace, "D %#x %#x %d %d %d %d %d %d %d %d\n",
            pfi.getPC(), pfi.getAddr(), pfi.isCacheMiss(), pfi.isPfFirstHit(),
            late, late_id, history, r.residual, r.winner, r.throttled);
}

bool
MoPPrefetcher::hasPFRequestsInBuffer()
{
    return Queued::hasPFRequestsInBuffer() ||
           (xs && XSCompositePrefetcher::hasPFRequestsInBuffer());
}

bool
MoPPrefetcher::GetPFRequestsFromBuffer(std::vector<AddrPriority> &out)
{
    if (xs && XSCompositePrefetcher::GetPFRequestsFromBuffer(out)) {
        for (const auto &a : out)
            engine.remember(a.addr >> 6);
        return true;
    }
    return Queued::GetPFRequestsFromBuffer(out);
}

void
MoPPrefetcher::notifyFill(const PacketPtr &pkt)
{
    if (xs)
        XSCompositePrefetcher::notifyFill(pkt);
    const int id = sourceId(pkt->req->getPFSource());
    if (id && pkt->req->isPrefetch()) {
        ++mopStats.fills[id - 1];
        engine.fill(id);
    }
}

void
MoPPrefetcher::notifyPrefetchUseful(PrefetchSourceType source)
{
    Queued::notifyPrefetchUseful(source);
    engine.useful(sourceId(source));
}

MoPPrefetcher::MoPStats::MoPStats(statistics::Group *parent)
    : statistics::Group(parent, "mop"),
      ADD_STAT(accesses, statistics::units::Count::get(), "Training loads"),
      ADD_STAT(residual, statistics::units::Count::get(), "Base left no request"),
      ADD_STAT(duplicate, statistics::units::Count::get(), "Sandbox suppressions"),
      ADD_STAT(throttled, statistics::units::Count::get(), "Loads with throttle veto"),
      ADD_STAT(full, statistics::units::Count::get(), "Requests lost at full buffer"),
      ADD_STAT(admitted, statistics::units::Count::get(), "Accepted predictions"),
      ADD_STAT(fills, statistics::units::Count::get(), "Prefetch-origin fills"),
      ADD_STAT(late, statistics::units::Count::get(), "Load missed into PFQ or PF MSHR"),
      ADD_STAT(k1Depth, statistics::units::Count::get(), "Triggers by K1 lookahead")
{
    for (auto *v : {&admitted, &fills, &late}) {
        v->init(17);
        for (unsigned i = 0; i < 17; ++i)
            v->subname(i, prefetchSourceTypeName(enums::MoPPMP + i));
    }
    k1Depth.init(6);
    for (int i = 0; i < 6; ++i)
        k1Depth.subname(i, std::to_string(i + 3));
}

} // namespace gem5::prefetch
