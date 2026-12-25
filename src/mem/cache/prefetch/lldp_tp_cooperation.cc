#include "mem/cache/prefetch/lldp_tp_cooperation.hh"

#include <algorithm>
#include <cassert>
#include <memory>
#include <string>

#include "base/logging.hh"
#include "mem/cache/prefetch/lldp.hh"
#include "mem/cache/prefetch/temporal.hh"

namespace gem5::prefetch
{

LldpTpCooperation::CooperationStats::CooperationStats(statistics::Group *parent)
    : statistics::Group(parent, "lldpTpCooperation"),
      ADD_STAT(events, statistics::units::Count::get(),
               "Cooperative predictor events by path and lane"),
      ADD_STAT(ownerPeak, statistics::units::Count::get(),
               "Peak live shared request owners"),
      ADD_STAT(hintLookups, statistics::units::Count::get(),
               "TP Meta lookups issued by LLDP hints"),
      ADD_STAT(hintHits, statistics::units::Count::get(),
               "LLDP hints with a resident TP record"),
      ADD_STAT(edgeWindows, statistics::units::Count::get(),
               "Completed cross-PC proposal windows"),
      ADD_STAT(edgeSampleWindows, statistics::units::Count::get(),
               "Windows with reduced cross-PC proposals"),
      ADD_STAT(hintCandidates, statistics::units::Count::get(),
               "Hint candidate decisions across both lanes"),
      ADD_STAT(hintSettlements, statistics::units::Count::get(),
               "First Hint feedback settlement attempts"),
      ADD_STAT(hintScoreWrites, statistics::units::Count::get(),
               "Hint score writes accepted by the independent update port"),
      ADD_STAT(hintPositiveWrites, statistics::units::Count::get(),
               "Hint positive score writes"),
      ADD_STAT(hintNegativeWrites, statistics::units::Count::get(),
               "Hint negative score writes"),
      ADD_STAT(hintSaturatedWrites, statistics::units::Count::get(),
               "Hint writes clamped to the 3-bit score limits"),
      ADD_STAT(hintProbes, statistics::units::Count::get(),
               "Hint recovery probes allowed after 16 suppressions"),
      ADD_STAT(hintProbePortRejections, statistics::units::Count::get(),
               "Hint probe updates rejected by its single write port"),
      ADD_STAT(hintFeedbackPortRejections, statistics::units::Count::get(),
               "Hint feedback updates rejected by its single write port"),
      ADD_STAT(hintStaleFeedback, statistics::units::Count::get(),
               "Hint feedback rejected by a stale row reference"),
      ADD_STAT(hintDuplicateSettlements, statistics::units::Count::get(),
               "Repeated Hint feedback ignored after the first settlement"),
      ADD_STAT(hintRelationInvalidations, statistics::units::Count::get(),
               "Hint rows cleared by LLDT relation invalidation"),
      ADD_STAT(hintDomainClears, statistics::units::Count::get(),
               "Hint table clears caused by an address-domain change"),
      ADD_STAT(sharedConflictInvalidations, statistics::units::Count::get(),
               "Shared control entries replaced by index collisions"),
      ADD_STAT(sharedConflictReferenceInvalidations,
               statistics::units::Count::get(),
               "Requests invalidated by shared control collisions"),
      ADD_STAT(relationInvalidations, statistics::units::Count::get(),
               "Shared control invalidations from relation changes"),
      ADD_STAT(relationReferenceInvalidations,
               statistics::units::Count::get(),
               "Requests invalidated by relation changes"),
      ADD_STAT(domainClears, statistics::units::Count::get(),
               "Shared control clears caused by address-domain changes"),
      ADD_STAT(domainReferenceInvalidations,
               statistics::units::Count::get(),
               "Requests invalidated by address-domain clears"),
      ADD_STAT(scoreWrites, statistics::units::Count::get(),
               "All cooperative score writes accepted by their update port"),
      ADD_STAT(feedbackPortRejections, statistics::units::Count::get(),
               "All feedback score writes rejected by their update port"),
      ADD_STAT(duplicateSettlements, statistics::units::Count::get(),
               "All repeated feedback settlements ignored after the first")
{
    constexpr std::array<const char *, Kinds> kinds{
        "hint", "field", "edge", "shortcut", "training"
    };
    constexpr std::array<const char *, EventCount> labels{
        "eligible", "allowed", "suppressed", "probe", "queued", "sent",
        "filled", "timely", "late", "unused", "duplicate", "dropped",
        "ownerFull", "lostTraining", "stale", "collision", "train",
        "scheduled", "portConflict", "rangeSkip", "wrongReader", "noRule",
        "replayFull", "scoreWrite", "feedbackPortReject",
        "duplicateSettlement", "sharedConflictInvalidate",
        "relationInvalidate", "domainClear"
    };
    events.init(Kinds * EventCount * 2).flags(statistics::nozero);
    for (unsigned kind = 0; kind < Kinds; ++kind) {
        for (unsigned event = 0; event < EventCount; ++event) {
            for (unsigned lane = 0; lane < 2; ++lane) {
                events.subname((kind * EventCount + event) * 2 + lane,
                    std::string(kinds[kind]) + "_" + labels[event] + "_" +
                    std::to_string(lane));
            }
        }
    }
}

LldpTpCooperation::LldpTpCooperation(statistics::Group *parent,
                                    LLDPrefetcher &lldp,
                                    TemporalPrefetcher &tp)
    : lldp(lldp), tp(tp), stats(parent)
{
    fatal_if(lldp.table.size() > RuleRows,
             "LLDP-TP cooperation supports at most %u LLDT rows", RuleRows);
    lldp.cooperation = this;
    tp.cooperation = this;
}

void
LldpTpCooperation::count(Kind kind, Event event, unsigned lane)
{
    ++stats.events[(kind * EventCount + event) * 2 + lane];
}

void
LldpTpCooperation::recordHintSettlement(
    const HintControl::SettlementResult &result, int reward, unsigned lane)
{
    if (result.status != HintControl::Settlement::Duplicate)
        ++stats.hintSettlements;
    switch (result.status) {
      case HintControl::Settlement::Written:
        ++stats.hintScoreWrites;
        ++stats.scoreWrites;
        if (reward > 0)
            ++stats.hintPositiveWrites;
        else
            ++stats.hintNegativeWrites;
        if (result.saturated)
            ++stats.hintSaturatedWrites;
        count(Hint, ScoreWrite, lane);
        break;
      case HintControl::Settlement::PortRejected:
        ++stats.hintFeedbackPortRejections;
        ++stats.feedbackPortRejections;
        count(Hint, FeedbackPortReject, lane);
        count(Hint, PortConflict, lane);
        break;
      case HintControl::Settlement::Stale:
        ++stats.hintStaleFeedback;
        count(Hint, Stale, lane);
        break;
      case HintControl::Settlement::Duplicate:
        ++stats.hintDuplicateSettlements;
        ++stats.duplicateSettlements;
        count(Hint, DuplicateSettlement, lane);
        break;
    }
}

bool
LldpTpCooperation::eligible(const PacketPtr &pkt)
{
    return !pkt->isSecure() && pkt->req->hasContextId() &&
        pkt->req->contextId() == 0;
}

void
LldpTpCooperation::noteDemand(const PacketPtr &pkt, bool ready)
{
    const bool local = eligible(pkt);
    if (localDomain && !local)
        clearDomain();
    localDomain = local;
    demandGap = !ready;
}

static unsigned
rowHash(unsigned row, unsigned type, unsigned direction = 0)
{
    return (row * 13u) ^ (type * 5u) ^ (direction * 11u);
}

unsigned
LldpTpCooperation::historyIndex(unsigned row, HistoryKind kind,
                                unsigned direction) const
{
    return rowHash(row, unsigned(kind) + 1, direction) % history.size();
}

std::optional<unsigned>
LldpTpCooperation::fieldCode(unsigned offset, unsigned size, bool sign)
{
    if (!size || size > 8 || (size & (size - 1)) || offset + size > 64)
        return {};
    unsigned width = 0;
    for (; size > 1; size >>= 1)
        ++width;
    return offset | (width << 6) | (unsigned(sign) << 8);
}

bool
LldpTpCooperation::writePort(Bank bank, uint64_t cycle, Kind kind)
{
    if (writtenCycle != cycle) {
        writtenCycle = cycle;
        writtenBanks = 0;
    }
    const unsigned bit = 1u << bank;
    if (writtenBanks & bit) {
        count(kind, PortConflict);
        return false;
    }
    writtenBanks |= bit;
    return true;
}

void
LldpTpCooperation::advanceTime(uint64_t cycle)
{
    const auto high = cycle >> 16;
    if (!eraValid || high != era) {
        for (auto &item : recent)
            item.valid = false;
        for (auto &entry : visits)
            entry.valid = false;
        era = high;
        eraValid = true;
    }
}

void
LldpTpCooperation::release(Owner &request)
{
    if (request.id) {
        request.id = 0;
        --occupancy;
    }
}

unsigned
LldpTpCooperation::invalidateControl(unsigned ref)
{
    if (!ref || ref > controls.size() || HintControl::isReference(ref))
        return 0;
    unsigned cleared = 0;
    for (auto &request : owners)
        if (request.id && request.kind != Training && request.ref == ref) {
            request.ref = 0;
            ++cleared;
        }
    for (auto &entry : pending)
        if (entry.occupied && entry.valid && entry.ref == ref) {
            entry.valid = false;
            ++cleared;
        }
    return cleared;
}

unsigned
LldpTpCooperation::invalidateRow(unsigned row, bool domainClear)
{
    unsigned cleared = 0;
    for (unsigned i = 0; i < controls.size(); ++i) {
        auto &entry = controls[i];
        if (entry.valid && entry.row == row) {
            count(entry.kind,
                  domainClear ? DomainClear : RelationInvalidate,
                  entry.direction);
            cleared += invalidateControl(i + 1);
            entry.valid = false;
        }
    }
    for (auto &entry : history)
        if (entry.valid && entry.row == row)
            entry.valid = false;
    for (auto &entry : visits)
        if (entry.valid && entry.row == row)
            entry.valid = false;
    for (auto &request : owners) {
        if (!request.id || request.row != row)
            continue;
        if (request.kind == Training) {
            count(Training, LostTraining);
            release(request);
        } else if (request.ref) {
            request.ref = 0;
            ++cleared;
        }
    }
    for (auto &entry : pending)
        if (entry.occupied && entry.valid && entry.row == row) {
            entry.valid = false;
            ++cleared;
        }
    return cleared;
}

void
LldpTpCooperation::invalidate(unsigned row)
{
    stats.relationReferenceInvalidations += invalidateRow(row, false);
    hintControl.invalidateRow(row);
    ++stats.hintRelationInvalidations;
    count(Hint, RelationInvalidate);
    ++stats.relationInvalidations;
}

void
LldpTpCooperation::clearDomain()
{
    unsigned cleared = 0;
    for (unsigned row = 0; row < lldp.table.size(); ++row)
        cleared += invalidateRow(row, true);
    hintControl.clearDomain();
    ++stats.hintDomainClears;
    count(Hint, DomainClear);
    ++stats.domainClears;
    for (auto &entry : owners) {
        if (entry.id && entry.kind != Training && entry.ref) {
            entry.ref = 0;
            ++cleared;
        }
        release(entry);
    }
    for (auto &entry : pending)
        if (entry.occupied && entry.valid) {
            entry.valid = false;
            ++cleared;
        }
    stats.domainReferenceInvalidations += cleared;
    for (auto &entry : recent)
        entry.valid = false;
    nextAdmission = 0;
}

unsigned
LldpTpCooperation::controlIndex(unsigned row, Kind kind,
                                unsigned direction) const
{
    if (kind == Hint)
        return 0;
    const auto key = kind == Shortcut ? Field : kind;
    return rowHash(row, key, direction) % controls.size();
}

LldpTpCooperation::Control *
LldpTpCooperation::controlFor(unsigned row, Kind kind, unsigned direction)
{
    if (kind == Hint)
        return nullptr;
    const auto key = kind == Shortcut ? Field : kind;
    auto &entry = controls[controlIndex(row, key, direction)];
    return entry.valid && entry.row == row && entry.kind == key &&
        entry.direction == direction ? &entry : nullptr;
}

unsigned
LldpTpCooperation::access(unsigned row, Kind kind, unsigned direction,
                          uint64_t cycle)
{
    if (kind == Hint)
        return 0;
    const auto index = controlIndex(row, kind, direction);
    auto &entry = controls[index];
    if (!controlFor(row, kind, direction)) {
        if (!writePort(ControlBank, cycle, kind))
            return 0;
        if (entry.valid) {
            count(kind, Collisions);
            count(entry.kind, SharedConflictInvalidate, entry.direction);
            ++stats.sharedConflictInvalidations;
            stats.sharedConflictReferenceInvalidations +=
                invalidateControl(index + 1);
        }
        entry = {};
        entry.valid = true;
        entry.row = row;
        entry.kind = (kind == Shortcut ? Field : kind);
        entry.direction = direction;
    }
    return index + 1;
}

bool
LldpTpCooperation::validRef(unsigned ref, unsigned row) const
{
    if (HintControl::isReference(ref))
        return hintControl.validReference(row, ref);
    return ref && ref <= controls.size() && controls[ref - 1].valid &&
        controls[ref - 1].row == row;
}

std::optional<unsigned>
LldpTpCooperation::fieldLane(unsigned row, unsigned field)
{
    const auto *entry = controlFor(row, Field);
    if (!entry || (entry->field >> 6) != (field >> 6))
        return {};
    if (entry->field == field && entry->strict >= 2)
        return 0;
    if (entry->relaxed >= 2)
        return 1;
    return {};
}

bool
LldpTpCooperation::observeField(unsigned row, unsigned field, uint64_t cycle)
{
    auto *entry = controlFor(row, Field);
    if (!entry) {
        const auto ref = access(row, Field, 0, cycle);
        if (!ref)
            return false;
        entry = &controls[ref - 1];
    } else if (!writePort(ControlBank, cycle, Field)) {
        return false;
    }
    if (entry->strict && entry->field == field) {
        entry->strict = std::min(3u, entry->strict + 1);
    } else {
        entry->relaxed = entry->strict && (entry->field >> 6) == (field >> 6) ?
            entry->relaxed : 0;
        // Field-specific feedback may no longer name the observed descriptor.
        count(Field, RelationInvalidate);
        ++stats.relationInvalidations;
        stats.relationReferenceInvalidations +=
            invalidateControl(controlIndex(row, Field, 0) + 1);
        entry->score[0] = entry->score[2] = entry->score[3] = 0;
        entry->probe[0] = entry->probe[2] = entry->probe[3] = 0;
        entry->field = field;
        entry->strict = 1;
    }
    entry->relaxed = std::min(3u, entry->relaxed + 1);
    return true;
}

LldpTpCooperation::Decision
LldpTpCooperation::choose(unsigned row, Kind kind, unsigned lane,
                          uint64_t cycle)
{
    count(kind, Eligible, lane);
    if (kind == Hint) {
        const auto hint = hintControl.choose(row, lane, cycle);
        ++stats.hintCandidates;
        if (hint.portRejected) {
            ++stats.hintProbePortRejections;
            count(Hint, PortConflict, lane);
        }
        if (hint.probe) {
            ++stats.hintProbes;
            count(Hint, Probe, lane);
        }
        count(Hint, hint.allowed ? Allowed : Suppressed, lane);
        return {hint.allowed, hint.ref, hint.tier};
    }
    const auto ref = access(row, kind, 0, cycle);
    if (!ref) {
        count(kind, Suppressed, lane);
        return {false, 0, 0};
    }
    auto &entry = controls[ref - 1];
    const unsigned base = kind == Shortcut ? 2 : 0;
    const unsigned tier = entry.score[base] < -1 ? 0 :
        entry.score[base + 1] >= (kind == Shortcut ? 0 : 2) ? 2 : 1;
    bool allowed = tier > lane;
    if (!allowed && writePort(ControlBank, cycle, kind)) {
        auto &probe = entry.probe[base + lane];
        probe = (probe + 1) & 15;
        allowed = !probe;
        if (allowed)
            count(kind, Probe, lane);
    }
    count(kind, allowed ? Allowed : Suppressed, lane);
    return {allowed, ref, tier};
}

const LldpTpCooperation::History *
LldpTpCooperation::historyFor(unsigned row, HistoryKind kind,
                              unsigned direction) const
{
    const auto &entry = history[historyIndex(row, kind, direction)];
    return entry.valid && entry.row == row && entry.kind == kind &&
        entry.direction == direction ? &entry : nullptr;
}

LldpTpCooperation::History &
LldpTpCooperation::writeHistory(unsigned row, HistoryKind kind,
                                unsigned direction, Kind feature)
{
    auto &entry = history[historyIndex(row, kind, direction)];
    if (!historyFor(row, kind, direction)) {
        if (entry.valid)
            count(feature, Collisions);
        entry = {};
        entry.valid = true;
        entry.row = row;
        entry.kind = kind;
        entry.direction = direction;
    }
    return entry;
}

void
LldpTpCooperation::updateAddress(History &entry, Addr origin, Addr target,
                                 Kind feature)
{
    const auto difference = int64_t(target) - int64_t(origin);
    constexpr int64_t limit = int64_t(1) << 16;
    const bool stable = entry.distance &&
        int64_t(entry.target) - int64_t(entry.origin) == difference;
    const bool samePair = entry.origin == origin && entry.target == target;
    entry.exact = entry.exact && samePair ?
        std::min(3u, entry.exact + 1) : 1;
    if (!difference || difference <= -limit || difference >= limit) {
        entry.distance = 0;
        entry.diverse = false;
        count(feature, RangeSkip, 1);
    } else if (stable) {
        entry.distance = std::min(3u, entry.distance + 1);
        entry.diverse |= entry.origin != origin;
    } else {
        entry.distance = 1;
        entry.diverse = false;
    }
    entry.origin = origin;
    entry.target = target;
}

void
LldpTpCooperation::trainShortcut(unsigned row, unsigned field, Addr origin,
                                 Addr target, uint64_t cycle)
{
    if (origin >= LineLimit || target >= LineLimit ||
        origin == target || !writePort(HistoryBank, cycle, Shortcut))
        return;
    auto &entry = writeHistory(row, ShortcutAddress, 0, Shortcut);
    if (entry.exact && entry.field != field) {
        entry.exact = entry.distance = 0;
        entry.diverse = false;
    }
    entry.field = field;
    updateAddress(entry, origin, target, Shortcut);
    count(Shortcut, Train);
}

std::optional<LldpTpCooperation::Prediction>
LldpTpCooperation::prediction(unsigned row, HistoryKind kind,
                              unsigned direction, Addr line,
                              unsigned field) const
{
    const auto *entry = historyFor(row, kind, direction);
    if (!entry || (kind == EdgeAddress && !entry->admitted) ||
        (kind == ShortcutAddress && entry->field != field))
        return {};
    if (entry->exact >= 2 && entry->origin == line && entry->target != line)
        return Prediction{entry->target, false};
    const auto difference = int64_t(entry->target) - int64_t(entry->origin);
    const auto target = int64_t(line) + difference;
    if (entry->distance >= 3 && (kind != ShortcutAddress || entry->diverse) &&
        target >= 0 && Addr(target) < LineLimit && Addr(target) != line)
        return Prediction{Addr(target), true};
    return {};
}

void
LldpTpCooperation::observeEdge(const Relation &relation, unsigned direction,
                               Addr line, bool miss, uint64_t cycle)
{
    if (line >= LineLimit)
        return;
    advanceTime(cycle);
    auto &slot = visits[rowHash(relation.row, 0) % visits.size()];
    const bool sameRow = slot.valid && slot.row == relation.row;
    Visit visit = sameRow ? slot : Visit{};
    visit.gaps[direction] = (visit.gaps[direction] << 1) | unsigned(demandGap);
    auto &countForDirection = visit.gapCount[direction];
    countForDirection = std::min<unsigned>(8, countForDirection + 1);
    const unsigned previousDirection = direction ^ 1u;
    if (miss && sameRow && slot.direction == previousDirection &&
        slot.line != line &&
        uint16_t(cycle) >= slot.time && uint16_t(cycle) - slot.time <= 256) {
        const auto ref = access(relation.row, Edge, previousDirection, cycle);
        if (ref && writePort(HistoryBank, cycle, Edge)) {
            auto &entry = writeHistory(relation.row, EdgeAddress,
                                       previousDirection, Edge);
            updateAddress(entry, slot.line, line, Edge);
            const bool stable = entry.exact >= 2 || entry.distance >= 3;
            const bool gap = countForDirection >= 3 &&
                __builtin_popcount(visit.gaps[direction]) >= 2;
            bool allowed = stable && gap && controls[ref - 1].score[0] >= -1;
            if (!allowed) {
                entry.probe = (entry.probe + 1) & 7;
                allowed = !entry.probe;
                if (allowed)
                    count(Edge, Probe);
            }
            entry.admitted = allowed;
            count(Edge, allowed ? Train : Suppressed);
        }
    }
    if (writePort(VisitBank, cycle, Edge)) {
        if (slot.valid && !sameRow)
            count(Edge, Collisions);
        visit.valid = true;
        visit.row = relation.row;
        visit.direction = direction;
        visit.line = line;
        visit.time = uint16_t(cycle);
        slot = visit;
    }
}

LldpTpCooperation::Owner *
LldpTpCooperation::owner(uint64_t id)
{
    if (id)
        for (auto &entry : owners)
            if (entry.id == id)
                return &entry;
    return nullptr;
}

LldpTpCooperation::Owner *
LldpTpCooperation::freeOwner()
{
    auto it = std::find_if(owners.begin(), owners.end(),
        [](const auto &entry) { return !entry.id; });
    return it == owners.end() ? nullptr : &*it;
}

bool
LldpTpCooperation::canQueue(Kind kind, unsigned lane, unsigned ref,
                            uint64_t cycle)
{
    if (kind == Hint) {
        if (!hintControl.validReference(ref))
            return false;
    } else {
        if (!ref || ref > controls.size() || !controls[ref - 1].valid)
            return false;
    }
    if (!freeOwner()) {
        count(kind, OwnerFull, lane);
        return false;
    }
    return writePort(OwnerBank, cycle, kind);
}

void
LldpTpCooperation::queued(uint64_t id, Kind kind, unsigned ref,
                          unsigned lane, unsigned direction)
{
    auto *entry = freeOwner();
    unsigned row = 0;
    if (kind == Hint) {
        assert(entry && id && !owner(id) &&
               hintControl.validReference(ref));
        row = hintControl.rowOf(ref);
    } else {
        assert(entry && id && !owner(id) && ref && ref <= controls.size() &&
               controls[ref - 1].valid);
        row = controls[ref - 1].row;
    }
    *entry = {};
    entry->id = id;
    entry->kind = kind;
    entry->ref = ref;
    entry->row = row;
    entry->lane = lane;
    entry->direction = direction;
    stats.ownerPeak = std::max<unsigned>(stats.ownerPeak.value(), ++occupancy);
    count(kind, Queued, lane);
}

void
LldpTpCooperation::bindTraining(uint64_t id, unsigned row, unsigned field,
                                Addr origin, uint64_t cycle)
{
    if (!localDomain || origin >= LineLimit)
        return;
    auto *entry = freeOwner();
    if (!entry || !writePort(OwnerBank, cycle, Training)) {
        if (!entry)
            count(Training, OwnerFull);
        count(Training, LostTraining);
        return;
    }
    *entry = {};
    entry->id = id;
    entry->kind = Training;
    entry->row = row;
    entry->field = field;
    entry->origin = origin;
    stats.ownerPeak = std::max<unsigned>(stats.ownerPeak.value(), ++occupancy);
    count(Training, Queued);
}

void
LldpTpCooperation::finish(uint64_t id, Event event, Addr reader, uint64_t cycle)
{
    auto *request = owner(id);
    if (!request)
        return;
    if (request->kind == Training) {
        if (event == Dropped || event == Duplicate || event == Unused) {
            count(Training, LostTraining);
            release(*request);
        }
        return;
    }
    if (request->settled) {
        if (event != Dropped) {
            if (request->kind == Hint)
                ++stats.hintDuplicateSettlements;
            ++stats.duplicateSettlements;
            count(request->kind, DuplicateSettlement, request->lane);
        }
        if (event == Dropped || event == Unused)
            release(*request);
        return;
    }
    if (event == Late && !request->sent) {
        request->waiting = true;
        return;
    }
    if ((event == Timely && (!request->sent || !request->filled)) ||
        (event == Unused && !request->sent))
        return;
    if (event == Timely && request->kind == Edge) {
        const auto relation = validRef(request->ref, request->row) ?
            readRelation(request->row) : std::nullopt;
        if (!relation || reader != (request->direction ?
            relation->producer : relation->consumer))
            event = WrongReader;
        else
            edgeReady = std::min(edgeReady + 1, 255u);
    }
    count(request->kind, event, request->lane);
    const int reward = event == Timely ? HintControl::TimelyReward :
        (event == Late || event == Unused || event == Duplicate) ?
            HintControl::NegativeReward : 0;
    if (request->kind == Hint) {
        if (reward) {
            const auto result = hintControl.settleOnce(request->hintSettled,
                request->ref, request->row, request->lane, reward, cycle);
            recordHintSettlement(result, reward, request->lane);
        } else if (!validRef(request->ref, request->row)) {
            count(Hint, Stale, request->lane);
        }
    } else if (!validRef(request->ref, request->row)) {
        count(request->kind, Stale, request->lane);
    } else if (reward) {
        if (writePort(ControlBank, cycle, request->kind)) {
            const unsigned lane = request->kind == Edge ? 0 :
                request->lane + (request->kind == Shortcut ? 2 : 0);
            auto &score = controls[request->ref - 1].score[lane];
            score = std::clamp(int(score) + reward, -4, 3);
            ++stats.scoreWrites;
            count(request->kind, ScoreWrite, request->lane);
        } else {
            ++stats.feedbackPortRejections;
            count(request->kind, FeedbackPortReject, request->lane);
        }
    }
    if (event == Late && !request->filled)
        request->settled = true;
    else
        release(*request);
}

void
LldpTpCooperation::notify(uint64_t id, Event event, Addr target, uint64_t cycle)
{
    auto *request = owner(id);
    if (!request)
        return;
    if (request->kind == Training) {
        if (event == Sent) {
            const auto binding = *request;
            release(*request);
            count(Training, Sent);
            observeField(binding.row, binding.field, cycle);
            trainShortcut(binding.row, binding.field, binding.origin,
                          target, cycle);
        }
        return;
    }
    if (event == Sent) {
        if (request->sent)
            return;
        request->sent = true;
    } else if (event == Filled) {
        if (!request->sent || request->filled)
            return;
        request->filled = true;
    }
    count(request->kind, event, request->lane);
    if (event == Sent && request->waiting)
        finish(id, Late, 0, cycle);
    else if (event == Filled && request->settled)
        release(*request);
}

bool
LldpTpCooperation::recentLine(Addr line, uint64_t cycle, bool actual)
{
    advanceTime(cycle);
    const auto &entry = recent[(line ^ (line >> 5)) % recent.size()];
    return entry.valid && entry.line == line && uint16_t(cycle) >= entry.time &&
        uint16_t(cycle) - entry.time < 64 && (!actual || entry.sent);
}

bool
LldpTpCooperation::admitLine(Addr line, uint64_t cycle, Kind kind,
                             bool sameHint)
{
    if (line >= LineLimit || (!sameHint && cycle < nextAdmission) ||
        recentLine(line, cycle, false))
        return false;
    return writePort(RecentBank, cycle, kind);
}

void
LldpTpCooperation::noteAdmission(Addr line, uint64_t cycle)
{
    recent[(line ^ (line >> 5)) % recent.size()] =
        {true, line, uint16_t(cycle), false};
    nextAdmission = cycle + 4;
}

void
LldpTpCooperation::noteSend(Addr line, uint64_t cycle)
{
    advanceTime(cycle);
    if (localDomain && line < LineLimit && writePort(RecentBank, cycle, Hint))
        recent[(line ^ (line >> 5)) % recent.size()] =
            {true, line, uint16_t(cycle), true};
}

std::optional<unsigned>
LldpTpCooperation::reserveReplay(unsigned row, unsigned ref, Kind kind,
                                 unsigned lane)
{
    if (!validRef(ref, row))
        return {};
    for (unsigned i = 0; i < pending.size(); ++i)
        if (!pending[i].occupied) {
            pending[i] = {true, true, row, ref};
            count(kind, Deferred, lane);
            return i;
        }
    count(kind, ReplayFull, lane);
    return {};
}

bool
LldpTpCooperation::completeReplay(unsigned slot)
{
    auto &entry = pending.at(slot);
    const bool valid = entry.valid && validRef(entry.ref, entry.row);
    entry = {};
    return valid;
}

std::optional<LldpTpCooperation::Relation>
LldpTpCooperation::readRelation(unsigned row) const
{
    if (row >= lldp.table.size())
        return {};
    const auto &entry = lldp.table[row];
    const auto &sub = entry.consumers[0];
    if (!entry.valid || entry.context != 0 || !sub.valid ||
        !entry.producerPC || !sub.consumerPC ||
        entry.producerPC == sub.consumerPC)
        return {};
    return Relation{row, entry.producerPC, sub.consumerPC, entry.generation};
}

std::optional<LldpTpCooperation::Relation>
LldpTpCooperation::findRelation(Addr pc, bool consumer) const
{
    if (!consumer) {
        const int row = lldp.findProducer(pc, 0);
        return row < 0 ? std::nullopt : readRelation(row);
    }
    std::optional<Relation> result;
    for (unsigned row = 0; row < lldp.table.size(); ++row) {
        const auto relation = readRelation(row);
        if (!relation || relation->consumer != pc)
            continue;
        if (result)
            return {};
        result = relation;
    }
    return result;
}

bool
LldpTpCooperation::ruleCurrent(const PacketPtr &pkt, const lldp::Hint &hint)
    const
{
    if (!hint.valid || !eligible(pkt))
        return false;
    const int row = lldp.findProducer(hint.producerPC, 0);
    if (row < 0 || lldp.table[row].generation != hint.generation)
        return false;
    const auto &sub = lldp.table[row].consumers[0];
    return lldp.qualified(sub);
}

bool
LldpTpCooperation::prepareFieldReplay(const PacketPtr &pkt, lldp::Hint &hint)
{
    const auto field = fieldCode(hint.offset, hint.size, hint.signExtend);
    if (!localDomain || hint.spatial || !field || !ruleCurrent(pkt, hint))
        return false;
    const unsigned row = lldp.findProducer(hint.producerPC, 0);
    const auto lane = fieldLane(row, *field);
    if (!lane)
        return false;
    hint.cooperativeReplay = true;
    hint.cooperativeLane = *lane;
    hint.cooperativeRow = row;
    hint.chained = true;
    hint.chainDepth = lldp.maxChainDepth;
    return true;
}

bool
LldpTpCooperation::allowEdge()
{
    if (edgeProposals == 32) {
        ++stats.edgeWindows;
        sampleEdges = !otherSent && edgeSent >= 8 &&
            3 * edgeReady < 2 * edgeSent;
        stats.edgeSampleWindows += sampleEdges;
        edgeProposals = edgeSent = edgeReady = 0;
        otherSent = false;
    }
    ++edgeProposals;
    return !sampleEdges || (edgeProposals & 3u) == 0;
}

void
LldpTpCooperation::observeEdge(const PacketPtr &pkt, Addr pc, Addr line,
                             bool miss, const std::vector<Addr> *nativeTargets)
{
    auto relation = findRelation(pc, true);
    const unsigned direction = relation.has_value();
    if (!relation)
        relation = findRelation(pc, false);
    if (!relation)
        return;
    const auto predicted = prediction(relation->row, EdgeAddress, direction,
                                      line);
    const auto cycle = tp.curCycle();
    if (miss && predicted &&
        (!nativeTargets || std::find(nativeTargets->begin(),
         nativeTargets->end(), predicted->target) == nativeTargets->end()) &&
        allowEdge()) {
        const auto ref = access(relation->row, Edge, direction, cycle);
        offer(pkt, pc, predicted->target, Edge, ref, predicted->distance,
              direction);
    }
    observeEdge(*relation, direction, line, miss, cycle);
}

bool
LldpTpCooperation::offer(const PacketPtr &pkt, Addr pc, Addr target, Kind kind,
                        unsigned ref, unsigned lane, unsigned direction,
                        bool sameHint)
{
    const auto cycle = tp.curCycle();
    if (!canQueue(kind, lane, ref, cycle) ||
        !admitLine(target, cycle, kind, sameHint))
        return false;
    const auto id = tp.queueCooperativeTarget(pkt, pc, target);
    if (!id)
        return false;
    noteAdmission(target, cycle);
    queued(id, kind, ref, lane, direction);
    return true;
}

void
LldpTpCooperation::predictShortcut(const PacketPtr &pkt, const lldp::Hint &hint)
{
    if (hint.chained || hint.spatial || !pkt->isDemand() || !pkt->isRead() ||
        !pkt->req->hasXsMetadata() ||
        !pkt->req->getXsMetadata().instXsMetadata || !ruleCurrent(pkt, hint))
        return;
    const auto relation = findRelation(hint.producerPC, false);
    const auto field = fieldCode(hint.offset, hint.size, hint.signExtend);
    if (!relation || !field)
        return;
    const Addr line = pkt->getAddr() / tp.blkSize;
    const auto target = prediction(relation->row, ShortcutAddress, 0, line,
                                   *field);
    if (!target)
        return;
    const auto native = tp.engine.peek(hint.producerPC, 0, line);
    if (native && std::find(native->lines.begin(), native->lines.end(),
                           target->target) != native->lines.end())
        return;
    const unsigned lane = target->distance;
    const auto choice = choose(relation->row, Shortcut, lane, tp.curCycle());
    if (choice.allowed)
        offer(pkt, hint.producerPC, target->target, Shortcut, choice.ref, lane);
}

void
LldpTpCooperation::hintTemporal(const PacketPtr &pkt, bool resident)
{
    if (!localDomain || !eligible(pkt) || !pkt->req->hasXsMetadata())
        return;
    const auto &meta = pkt->req->getXsMetadata();
    if (meta.prefetchSource != PrefetchSourceType::LLDP || meta.prefetchDepth ||
        (resident && !meta.prefetchConsumerPC))
        return;
    const Addr pc = meta.prefetchConsumerPC;
    const Addr line = pkt->getAddr() / tp.blkSize;
    ++stats.hintLookups;
    const auto record = tp.engine.peek(pc, 0, line);
    if (!record)
        return;
    ++stats.hintHits;

    constexpr unsigned firstPosition = 7;
    if (record->lines.size() <= firstPosition ||
        record->lines[firstPosition] == line)
        return;
    const auto relation = findRelation(pc, true);
    if (!relation) {
        count(Hint, NoRule);
        return;
    }
    const auto cycle = tp.curCycle();
    const Addr firstTarget = record->lines[firstPosition];
    const auto firstChoice = choose(relation->row, Hint, 0, cycle);
    const bool first = firstChoice.allowed &&
        !recentLine(firstTarget, cycle, true) &&
        offer(pkt, pc, firstTarget, Hint, firstChoice.ref, 0);

    const unsigned secondPosition = resident ? 11 : 4;
    if (!firstChoice.tier || secondPosition >= record->lines.size())
        return;
    const Addr secondTarget = record->lines[secondPosition];
    if (secondTarget == line || secondTarget == firstTarget ||
        secondTarget >= LineLimit || line >= LineLimit)
        return;
    const auto choice = choose(relation->row, Hint, 1, cycle);
    if (!choice.allowed || recentLine(secondTarget, cycle, true))
        return;
    const auto slot = reserveReplay(relation->row, choice.ref, Hint, 1);
    if (!slot)
        return;
    auto request = std::make_shared<Request>(pkt->getAddr(), tp.blkSize,
        pkt->req->getFlags(), pkt->req->requestorId());
    request->setContext(0);
    if (pkt->req->hasPC())
        request->setPC(pkt->req->getPC());
    auto trigger = Request::XsMetadata(PrefetchSourceType::LLDP);
    trigger.prefetchDataReplayable = meta.prefetchDataReplayable;
    trigger.prefetchDataFloating = meta.prefetchDataFloating;
    trigger.prefetchDataSignExtend = meta.prefetchDataSignExtend;
    request->setXsMetadata(trigger);
    auto send = [this, request, secondTarget, first, slot = *slot,
                 row = relation->row, ref = choice.ref] {
        if (!completeReplay(slot))
            return;
        const auto relation = readRelation(row);
        if (!relation || recentLine(secondTarget, tp.curCycle(), true))
            return;
        Packet origin(request, MemCmd::HardPFReq);
        offer(&origin, relation->consumer, secondTarget, Hint, ref, 1, 0,
              first);
    };
    tp.schedule(new EventFunctionWrapper(send,
        tp.name() + ".cooperative_hint_second", true), tp.clockEdge(Cycles(1)));
}

void
LldpTpCooperation::scheduleFieldReplay(const PacketPtr &pkt, lldp::Hint hint,
                                       Tick when)
{
    const auto lane = hint.cooperativeLane;
    const auto choice = choose(hint.cooperativeRow, Field, lane,
                               lldp.curCycle());
    if (!choice.allowed)
        return;
    const auto slot = reserveReplay(hint.cooperativeRow, choice.ref, Field,
                                    lane);
    if (!slot)
        return;
    hint.cooperativeRef = choice.ref;
    std::array<uint8_t, 8> bytes{};
    std::copy_n(pkt->getConstPtr<uint8_t>(), hint.size, bytes.begin());
    auto request = std::make_shared<Request>(*pkt->req);
    auto replay = [this, request, cmd = pkt->cmd, hint, bytes, slot = *slot] {
        if (!completeReplay(slot))
            return;
        Packet demand(request, cmd);
        std::array<uint8_t, 64> data{};
        std::copy_n(bytes.begin(), hint.size, data.begin() + hint.offset);
        lldp.hintData(hint, &demand, demand.getAddr(), data.data(),
                      data.size());
    };
    lldp.schedule(new EventFunctionWrapper(replay,
        lldp.name() + ".cooperative_field", true), when);
}

void
LldpTpCooperation::onSend(const PacketPtr &pkt)
{
    if (!pkt->req->hasXsMetadata())
        return;
    const auto &meta = pkt->req->getXsMetadata();
    const auto id = meta.prefetchCandidateId;
    const auto cycle = tp.curCycle();
    const Addr line = pkt->getAddr() / tp.blkSize;
    notify(id, Sent, line, cycle);
    if (meta.prefetchSource == PrefetchSourceType::TP && tp.owns(id)) {
        if (eligible(pkt))
            noteSend(line, cycle);
        if (meta.prefetchDepth == 1) {
            if (const auto *binding = owner(id)) {
                if (binding->kind == Edge)
                    edgeSent = std::min(edgeSent + 1, 255u);
                else
                    otherSent = true;
            }
        }
    } else if (meta.prefetchSource == PrefetchSourceType::LLDP) {
        hintTemporal(pkt, false);
    }
}

void
LldpTpCooperation::onFill(uint64_t id, bool resident, bool prefetchOnly)
{
    const auto cycle = tp.curCycle();
    if (resident)
        notify(id, Filled, 0, cycle);
    if (!resident || !prefetchOnly)
        finish(id, Dropped, 0, cycle);
}

void
LldpTpCooperation::onDemand(uint64_t id, bool ready, Addr reader)
{
    finish(id, ready ? Timely : Late, reader, tp.curCycle());
}

void
LldpTpCooperation::onEviction(uint64_t id)
{
    finish(id, Unused, 0, tp.curCycle());
}

void
LldpTpCooperation::onDuplicate(uint64_t id)
{
    finish(id, Duplicate, 0, tp.curCycle());
}

void
LldpTpCooperation::onDrop(uint64_t id)
{
    finish(id, Dropped, 0, tp.curCycle());
}

} // namespace gem5::prefetch
