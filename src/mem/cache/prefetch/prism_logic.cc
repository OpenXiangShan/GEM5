#include "mem/cache/prefetch/prism_logic.hh"

#include <algorithm>
#include <cassert>

namespace gem5::prefetch
{

namespace
{

uint64_t
hash(uint64_t key)
{
    return key ^ (key >> 7) ^ (key >> 13) ^ (key >> 21);
}

unsigned
signature(uint64_t pc)
{
    return (pc & 0xffffffff) % 16381;
}

uint64_t
frontierKey(uint64_t block)
{
    return hash(block) & ((1ULL << 18) - 1);
}

} // anonymous namespace

PrismLogic::PrismLogic(unsigned sets, uint64_t sample_interval,
                       uint64_t sample_window)
    : llcSets(sets), interval(sample_interval), window(sample_window),
      markov(sets * MaxMarkovWays), pat(sets * MaxPatWays)
{
    assert(sets && window && interval > window);
}

PrismLogic::MetaLine &
PrismLogic::line(std::vector<MetaLine> &table, uint64_t key, unsigned ways)
{
    return table[key % (llcSets * ways)];
}

PrismLogic::Correlation *
PrismLogic::find(MetaLine &line, uint64_t tag)
{
    for (auto &record : line) {
        if (record.valid && record.tag == tag)
            return &record;
    }
    return nullptr;
}

PrismLogic::Correlation &
PrismLogic::allocate(MetaLine &line)
{
    for (auto &record : line) {
        if (!record.valid)
            return record;
    }
    for (;;) {
        for (auto &record : line) {
            if (record.rrpv == 3)
                return record;
        }
        for (auto &record : line)
            ++record.rrpv;
    }
}

void
PrismLogic::trainSignature(uint64_t trigger, uint64_t pc)
{
    if (trigger & 127)
        return;

    auto &set = sampler[(trigger >> 7) & 255];
    for (auto &sample : set) {
        if (sample.valid && sample.block == trigger) {
            auto &confidence = shct[signature(sample.pc)];
            if (confidence)
                --confidence;
            sample.reused = true;
            sample.stamp = samplerClock++;
            return;
        }
    }

    auto victim = std::min_element(set.begin(), set.end(),
        [](const auto &left, const auto &right) {
            return left.stamp < right.stamp;
        });
    auto &confidence = shct[signature(victim->pc)];
    if (!victim->reused && confidence < 7)
        ++confidence;
    *victim = {trigger, pc, samplerClock++, true, false};
}

void
PrismLogic::trainMarkov(Training &entry, uint64_t block)
{
    const auto trigger = entry.history[2];
    if (!trigger || trigger == block)
        return;

    ++counters.trainingReads;
    auto &set = line(markov, trigger, markovAllocation);
    const auto tag = trigger / (llcSets * MaxMarkovWays);
    auto *record = find(set, tag);
    if (!entry.degree) {
        const bool explore = trainingProbe == 0;
        trainingProbe = (trainingProbe + 1) % 8;
        if (!explore)
            return;
    }

    if (record && record->target == block) {
        ++counters.recurrent;
        trainSignature(trigger, entry.pc);
        record->rrpv = 0;
    } else if (entry.hits < 7) {
        ++counters.markovWrites;
        trainSignature(trigger, entry.pc);
        auto &slot = record ? *record : allocate(set);
        const uint8_t rrpv = shct[signature(entry.pc)] == 7 ? 3 : 2;
        slot = {tag, block, rrpv, true};
    } else {
        ++counters.filteredWrites;
    }
}

PrismLogic::Frontier *
PrismLogic::findFrontier(uint64_t block)
{
    const auto key = frontierKey(block);
    for (auto &record : frontier[key % frontier.size()]) {
        if (record.valid && record.key == key)
            return &record;
    }
    return nullptr;
}

void
PrismLogic::remember(uint64_t block, uint64_t next)
{
    if (auto *current = findFrontier(block)) {
        current->next = next;
        return;
    }

    const auto key = frontierKey(block);
    const auto index = key % frontier.size();
    auto &set = frontier[index];
    auto slot = std::find_if(set.begin(), set.end(),
                             [](const auto &entry) { return !entry.valid; });
    if (slot == set.end()) {
        auto &way = frontierFifo[index];
        slot = set.begin() + way;
        way = (way + 1) % set.size();
    }
    *slot = {key, next, true};
}

void
PrismLogic::evictL2(uint64_t block)
{
    if (auto *record = findFrontier(block))
        record->valid = false;
}

void
PrismLogic::predictMarkov(Training &entry, uint64_t block,
                         const Submit &submit)
{
    unsigned degree = entry.degree;
    if (!degree) {
        degree = issueProbe == 0 ? 1 : 0;
        issueProbe = (issueProbe + 1) % 8;
    }

    unsigned step = 0;
    for (; step < degree; ++step) {
        const auto *previous = findFrontier(block);
        if (!previous)
            break;
        block = previous->next;
        ++counters.frontierSteps;
    }

    for (; step < degree; ++step) {
        ++counters.markovReads;
        const auto *record = find(line(markov, block, markovAllocation),
                                  block / (llcSets * MaxMarkovWays));
        if (!record)
            return;
        ++counters.markovHits;
        if (!submit(record->target, Source::Markov)) {
            ++counters.rejected;
            return;
        }
        ++counters.markovAccepted;
        ++entry.issued;
        if (sampling)
            ++queuedCount;
        remember(block, record->target);
        block = record->target;
    }
}

void
PrismLogic::processPat(uint64_t pc, uint64_t block, bool failed,
                       const Submit &submit)
{
    if (failed) {
        ++counters.failedTraining;
        ++failedCount;
        const auto end = std::find(pcQueue.begin(), pcQueue.end(), 0);
        const auto oldest = end == pcQueue.begin() ? 0 : *(end - 1);
        if (patAllocation && oldest) {
            const auto key = hash(oldest);
            auto &set = line(pat, key, patAllocation);
            const auto tag = key / (llcSets * MaxPatWays);
            const bool upper_set = (key / llcSets) % MaxPatWays;
            if (auto *record = find(set, tag)) {
                record->target = block;
                // A one-way alias updates the resident writer's target in place.
                record->rrpv = record->patUpperSet == upper_set ? 0 : 2;
            } else {
                allocate(set) = {tag, block, 2, true, upper_set};
            }
            ++counters.patWrites;
        }
    }

    if (std::find(pcQueue.begin(), pcQueue.end(), pc) != pcQueue.end())
        return;
    std::move_backward(pcQueue.begin(), pcQueue.end() - 1, pcQueue.end());
    pcQueue.front() = pc;

    if (!patAllocation)
        return;
    ++counters.patReads;
    const auto key = hash(pc);
    auto *record = find(line(pat, key, patAllocation),
                        key / (llcSets * MaxPatWays));
    if (!record)
        return;
    ++counters.patHits;
    record->rrpv = 0;
    if (findFrontier(record->target))
        return;
    if (submit(record->target, Source::Pat))
        ++counters.patAccepted;
    else
        ++counters.rejected;
    remember(record->target, 0);
}

void
PrismLogic::beginSampling()
{
    samplingEnabled = true;
    failedCount = 0;
}

void
PrismLogic::recordLlcLoad(bool hit)
{
    if (sampling) {
        ++llcLoads;
        llcHits += hit;
    }
}

void
PrismLogic::finishWindow(const Resize &resize)
{
    const auto old_markov = markovAllocation;
    const auto old_pat = patAllocation;
    const float hit_rate = llcLoads ? double(llcHits) / llcLoads : 0;
    const float useful_rate = queuedCount ?
        double(usefulCount) / queuedCount : 0;
    const float score = 1.5 * hit_rate - useful_rate;
    if (score != 0)
        markovAllocation = score > 0 ? 1 : MaxMarkovWays;

    patAllocation = failedCount * 100 >= window * 30 ? 2 :
                    failedCount * 100 >= window * 15 ? 1 : 0;

    ++counters.windows;
    counters.sampledLlcHits += llcHits;
    counters.sampledLlcLoads += llcLoads;
    counters.sampledUseful += usefulCount;
    counters.sampledAccepted += queuedCount;
    counters.sampledFailedTraining += failedCount;
    counters.grows += markovAllocation > old_markov;
    counters.shrinks += markovAllocation < old_markov;
    if (old_markov != markovAllocation || old_pat != patAllocation)
        resize(markovAllocation, patAllocation);
    failedCount = 0;
    sampling = false;
}

void
PrismLogic::sampleDemand(bool useful, const Resize &resize)
{
    if (!samplingEnabled)
        return;
    if (++demandCount >= interval || firstSample) {
        firstSample = false;
        sampling = true;
        demandCount = 0;
        llcHits = llcLoads = usefulCount = queuedCount = 0;
    }
    if (sampling) {
        usefulCount += useful;
        if (demandCount >= window)
            finishWindow(resize);
    }
}

void
PrismLogic::access(uint64_t pc, uint64_t block, bool hit, bool useful,
                   const Submit &submit, const Resize &resize)
{
    if (!pc || !block)
        return;
    ++counters.demands;
    counters.usefulHits += useful;
    sampleDemand(useful, resize);

    auto &set = training[pc % training.size()];
    auto it = std::find_if(set.begin(), set.end(),
                           [pc](const auto &entry) { return entry.pc == pc; });
    bool failed = it == set.end();
    if (failed) {
        it = std::find_if(set.begin(), set.end(),
                          [](const auto &entry) { return !entry.pc; });
        if (it == set.end()) {
            it = std::min_element(set.begin(), set.end(),
                [](const auto &left, const auto &right) {
                    return left.lastUse < right.lastUse;
                });
        }
        // The reference updates a way's LRU timestamp only on PC hits.
        const auto last_use = it->lastUse;
        *it = Training{};
        it->lastUse = last_use;
        it->pc = pc;
        it->hits = hit;
        it->history[0] = block;
    } else {
        it->lastUse = ++trainingClock;
        it->hits = hit && !useful ? std::min(7u, it->hits + 1) : 0;
        it->useful += useful;
        if (it->issued == 64 || it->useful == 64) {
            const double accuracy = it->issued ?
                double(it->useful) / it->issued : 0;
            if (accuracy <= 0.15 && it->degree)
                --it->degree;
            else if (accuracy > 0.75 && it->degree < 6)
                ++it->degree;
            it->issued = it->useful = 0;
        }

        failed = it->history[0] == block || it->history[2] == block;
        if (it->history[0] != block) {
            predictMarkov(*it, block, submit);
            trainMarkov(*it, block);
            it->history = {block, it->history[0], it->history[1]};
        }
    }
    processPat(pc, block, failed, submit);
}

} // namespace gem5::prefetch
