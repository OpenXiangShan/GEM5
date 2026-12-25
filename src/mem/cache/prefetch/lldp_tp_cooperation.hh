#ifndef __MEM_CACHE_PREFETCH_LLDP_TP_COOPERATION_HH__
#define __MEM_CACHE_PREFETCH_LLDP_TP_COOPERATION_HH__

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "base/statistics.hh"
#include "mem/cache/prefetch/hint_control.hh"
#include "mem/packet.hh"

namespace gem5::prefetch
{

class LLDPrefetcher;
class TemporalPrefetcher;

/** Shared predictor and feedback state for the L1D composite prefetcher. */
class LldpTpCooperation
{
  public:
    LldpTpCooperation(statistics::Group *parent, LLDPrefetcher &lldp,
                      TemporalPrefetcher &tp);

    static bool eligible(const PacketPtr &pkt);

    void noteDemand(const PacketPtr &pkt, bool ready);
    void onSend(const PacketPtr &pkt);
    void onFill(uint64_t id, bool resident, bool prefetchOnly);
    void onDemand(uint64_t id, bool ready, Addr reader);
    void onEviction(uint64_t id);
    void onDuplicate(uint64_t id);
    void onDrop(uint64_t id);
    void hintTemporal(const PacketPtr &pkt, bool resident);
    void predictShortcut(const PacketPtr &pkt, const lldp::Hint &hint);
    void scheduleFieldReplay(const PacketPtr &pkt, lldp::Hint hint, Tick when);

  private:
    friend class LLDPrefetcher;
    friend class TemporalPrefetcher;

    static constexpr Addr LineLimit = Addr(1) << 42;
    static constexpr unsigned RuleRows = 64;
    static_assert(RuleRows == HintControl::Rows);

    enum Kind : unsigned { Hint, Field, Edge, Shortcut, Training, Kinds };
    enum Event : unsigned
    {
        Eligible, Allowed, Suppressed, Probe, Queued, Sent, Filled, Timely,
        Late, Unused, Duplicate, Dropped, OwnerFull, LostTraining, Stale,
        Collisions, Train, Deferred, PortConflict, RangeSkip, WrongReader,
        NoRule, ReplayFull, ScoreWrite, FeedbackPortReject,
        DuplicateSettlement, SharedConflictInvalidate, RelationInvalidate,
        DomainClear, EventCount
    };
    enum Bank : unsigned
    {
        ControlBank, HistoryBank, VisitBank, OwnerBank, RecentBank
    };
    enum HistoryKind : unsigned { EdgeAddress = 1, ShortcutAddress };

    struct Relation
    {
        unsigned row;
        Addr producer;
        Addr consumer;
        uint64_t generation;
    };

    // One 64-bit word. Field replay and shortcuts share the descriptor.
    struct Control
    {
        bool valid = false;
        unsigned row = 0;
        Kind kind = Hint;
        unsigned direction = 0;
        unsigned field = 0;
        unsigned strict = 0;
        unsigned relaxed = 0;
        std::array<int8_t, 4> score{};
        std::array<uint8_t, 4> probe{};
    };

    // One 128-bit word. Subtract the two lines to recover the signed delta.
    struct History
    {
        bool valid = false;
        unsigned row = 0;
        HistoryKind kind = EdgeAddress;
        unsigned direction = 0;
        unsigned field = 0;
        Addr origin = 0;
        Addr target = 0;
        unsigned exact = 0;
        unsigned distance = 0;
        bool diverse = false;
        bool admitted = false;
        unsigned probe = 0;
    };

    struct Visit
    {
        bool valid = false;
        unsigned row = 0;
        unsigned direction = 0;
        Addr line = 0;
        std::array<uint8_t, 2> gaps{};
        std::array<uint8_t, 2> gapCount{};
        uint16_t time = 0;
    };

    // Training uses the producer line and field. Cooperative requests use
    // a control reference and lane. Both keep the complete candidate ID.
    struct Owner
    {
        uint64_t id = 0;
        Kind kind = Hint;
        unsigned row = 0;
        unsigned field = 0;
        Addr origin = 0;
        unsigned ref = 0;
        unsigned lane = 0;
        unsigned direction = 0;
        bool sent = false;
        bool filled = false;
        bool hintSettled = false; // Hint feedback has been attempted once.
        bool settled = false; // Late feedback keeps an unfilled owner alive.
        bool waiting = false;
    };

    struct Recent
    {
        bool valid = false;
        Addr line = 0;
        uint16_t time = 0;
        bool sent = false;
    };

    struct Pending
    {
        bool occupied = false;
        bool valid = false;
        unsigned row = 0;
        unsigned ref = 0;
    };

    struct Decision
    {
        bool allowed;
        unsigned ref;
        unsigned tier;
    };

    struct Prediction
    {
        Addr target;
        bool distance;
    };

    LLDPrefetcher &lldp;
    TemporalPrefetcher &tp;
    HintControl hintControl;
    std::array<Control, 8> controls{};
    std::array<History, 4> history{};
    std::array<Visit, 4> visits{};
    std::array<Owner, 16> owners{};
    std::array<Recent, 8> recent{};
    std::array<Pending, 4> pending{};
    uint64_t writtenCycle = 0;
    unsigned writtenBanks = 0;
    uint64_t nextAdmission = 0;
    uint64_t era = 0;
    bool eraValid = false;
    bool localDomain = true;
    bool demandGap = false;

    // A window isolates the utility of edge requests from other TP sends.
    unsigned edgeProposals = 0;
    unsigned edgeSent = 0;
    unsigned edgeReady = 0;
    bool otherSent = false;
    bool sampleEdges = false;

    struct CooperationStats : public statistics::Group
    {
        explicit CooperationStats(statistics::Group *parent);

        statistics::Vector events;
        statistics::Scalar ownerPeak;
        statistics::Scalar hintLookups;
        statistics::Scalar hintHits;
        statistics::Scalar edgeWindows;
        statistics::Scalar edgeSampleWindows;
        statistics::Scalar hintCandidates;
        statistics::Scalar hintSettlements;
        statistics::Scalar hintScoreWrites;
        statistics::Scalar hintPositiveWrites;
        statistics::Scalar hintNegativeWrites;
        statistics::Scalar hintSaturatedWrites;
        statistics::Scalar hintProbes;
        statistics::Scalar hintProbePortRejections;
        statistics::Scalar hintFeedbackPortRejections;
        statistics::Scalar hintStaleFeedback;
        statistics::Scalar hintDuplicateSettlements;
        statistics::Scalar hintRelationInvalidations;
        statistics::Scalar hintDomainClears;
        statistics::Scalar sharedConflictInvalidations;
        statistics::Scalar sharedConflictReferenceInvalidations;
        statistics::Scalar relationInvalidations;
        statistics::Scalar relationReferenceInvalidations;
        statistics::Scalar domainClears;
        statistics::Scalar domainReferenceInvalidations;
        statistics::Scalar scoreWrites;
        statistics::Scalar feedbackPortRejections;
        statistics::Scalar duplicateSettlements;
    } stats;
    unsigned occupancy = 0;

    void count(Kind kind, Event event, unsigned lane = 0);
    void recordHintSettlement(const HintControl::SettlementResult &result,
                              int reward, unsigned lane);
    bool allowEdge();
    std::optional<Relation> readRelation(unsigned row) const;
    std::optional<Relation> findRelation(Addr pc, bool consumer) const;
    bool ruleCurrent(const PacketPtr &pkt, const lldp::Hint &hint) const;
    static std::optional<unsigned> fieldCode(unsigned offset, unsigned size,
                                             bool sign);
    bool prepareFieldReplay(const PacketPtr &pkt, lldp::Hint &hint);
    void observeEdge(const PacketPtr &pkt, Addr pc, Addr line, bool miss,
                     const std::vector<Addr> *nativeTargets);
    void observeEdge(const Relation &relation, unsigned direction, Addr line,
                     bool miss, uint64_t cycle);
    bool offer(const PacketPtr &pkt, Addr pc, Addr target, Kind kind,
               unsigned ref, unsigned lane, unsigned direction = 0,
               bool sameHint = false);

    bool writePort(Bank bank, uint64_t cycle, Kind kind);
    void advanceTime(uint64_t cycle);
    void release(Owner &request);
    unsigned invalidateControl(unsigned ref);
    unsigned invalidateRow(unsigned row, bool domainClear);
    void invalidate(unsigned row);
    void clearDomain();
    unsigned controlIndex(unsigned row, Kind kind, unsigned direction) const;
    Control *controlFor(unsigned row, Kind kind, unsigned direction = 0);
    unsigned access(unsigned row, Kind kind, unsigned direction,
                    uint64_t cycle);
    bool validRef(unsigned ref, unsigned row) const;
    std::optional<unsigned> fieldLane(unsigned row, unsigned field);
    bool observeField(unsigned row, unsigned field, uint64_t cycle);
    Decision choose(unsigned row, Kind kind, unsigned lane, uint64_t cycle);
    unsigned historyIndex(unsigned row, HistoryKind kind,
                          unsigned direction) const;
    const History *historyFor(unsigned row, HistoryKind kind,
                              unsigned direction) const;
    History &writeHistory(unsigned row, HistoryKind kind, unsigned direction,
                          Kind feature);
    void updateAddress(History &entry, Addr origin, Addr target, Kind feature);
    void trainShortcut(unsigned row, unsigned field, Addr origin, Addr target,
                       uint64_t cycle);
    std::optional<Prediction> prediction(unsigned row, HistoryKind kind,
                                        unsigned direction, Addr line,
                                        unsigned field = 0) const;
    Owner *owner(uint64_t id);
    Owner *freeOwner();
    bool canQueue(Kind kind, unsigned lane, unsigned ref, uint64_t cycle);
    void queued(uint64_t id, Kind kind, unsigned ref, unsigned lane,
                unsigned direction = 0);
    void bindTraining(uint64_t id, unsigned row, unsigned field, Addr origin,
                      uint64_t cycle);
    void finish(uint64_t id, Event event, Addr reader, uint64_t cycle);
    void notify(uint64_t id, Event event, Addr target, uint64_t cycle);
    bool recentLine(Addr line, uint64_t cycle, bool actual);
    bool admitLine(Addr line, uint64_t cycle, Kind kind, bool sameHint);
    void noteAdmission(Addr line, uint64_t cycle);
    void noteSend(Addr line, uint64_t cycle);
    std::optional<unsigned> reserveReplay(unsigned row, unsigned ref,
                                          Kind kind, unsigned lane);
    bool completeReplay(unsigned slot);
};

} // namespace gem5::prefetch

#endif // __MEM_CACHE_PREFETCH_LLDP_TP_COOPERATION_HH__
