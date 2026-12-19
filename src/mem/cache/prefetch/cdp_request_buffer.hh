#ifndef __MEM_CACHE_PREFETCH_CDP_REQUEST_BUFFER_HH__
#define __MEM_CACHE_PREFETCH_CDP_REQUEST_BUFFER_HH__

#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "mem/cache/prefetch/pf_request_buffer.hh"

namespace gem5::prefetch
{

/** CDP source buffer with page-level TLB retry and filter-port arbitration. */
class CDPRequestBuffer : public PFRequestBuffer
{
  public:
    using FilterReadGrant = std::function<bool(bool sendPending)>;

    CDPRequestBuffer(Queued &owner, unsigned capacity, bool mergePageTranslations, const char *statsName,
                     Cycles tlbRetryInterval, std::function<bool(Addr)> filter, FilterReadGrant grantRead);
    ~CDPRequestBuffer() override;

    void selectTranslationCandidate() override;
    bool hasPendingTranslation() const override;
    void issueTranslation() override;
    void wakeOutputPipeline();
    Tick nextPrefetchReadyTime() const override;
    std::optional<ReadyPrefetch> peekReadyPrefetch(Tick now) const override;
    PacketPtr takeReadyPrefetch(uint64_t handle) override;

  protected:
    void prepareEntryForInsert(BufferedPrefetchRequest &request) override;
    void entryInserted(size_t slot) override;
    void entryBecameReady(Tick readyTick) override;
    void entryJoinedTranslation() override;
    void entryRemoved(size_t slot, uint64_t handle) override;

  private:
    struct TlbRetryStats : statistics::Group
    {
        explicit TlbRetryStats(statistics::Group *parent);
        statistics::Scalar missResponses;
        statistics::Scalar retryRequests;
        statistics::Scalar retryMissResponses;
        statistics::Scalar firstMissBlocks;
        statistics::Scalar droppedBlocks;
        statistics::Scalar firstMissesWithClear;
        statistics::Scalar retryMissesWithClear;
        statistics::Scalar firstClearedBlocks;
        statistics::Scalar retryClearedBlocks;
        statistics::Scalar firstLookupsWithMarkedPeer;
        statistics::Scalar firstHitsWithMarkedPeer;
        statistics::Scalar firstMissesWithMarkedPeer;
        statistics::Scalar blocksJoinedInFlight;
    };

    struct TranslationArbiter
    {
        uint64_t nextLow = 0;
        uint64_t nextHigh = 0;
        bool preferLow = false;
        unsigned selectSlot(uint64_t ready, unsigned capacity);
    };

    struct SelectedEntry
    {
        Entry entry;
        unsigned slot;
    };

    struct PageTranslationState
    {
        explicit PageTranslationState(Cycles retryInterval) : retryInterval(retryInterval) {}

        const Cycles retryInterval;
        TranslationArbiter arbiter;
        std::optional<SelectedEntry> selected;
        std::vector<RequestPtr> inFlightPages;
    };

    struct OutputPipeline;
    std::unique_ptr<OutputPipeline> outputPipeline;
    std::optional<TlbRetryStats> tlbRetryStats;
    std::optional<PageTranslationState> pageTranslation;
    std::vector<Tick> retryAtBySlot;

    void handleTlbMiss(const Request &request, bool isRetry);
    void issuePageTranslation();
    void releasePageAfterResponse(const RequestPtr &request, Tick when);
    void finishPageTranslation(const Request &page, std::optional<Addr> translatedPa);
};

}  // namespace gem5::prefetch

#endif  // __MEM_CACHE_PREFETCH_CDP_REQUEST_BUFFER_HH__
