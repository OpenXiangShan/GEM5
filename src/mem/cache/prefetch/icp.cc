#include "mem/cache/prefetch/icp.hh"

#include <algorithm>
#include <tuple>
#include <utility>

namespace gem5::prefetch::icp
{

void
DensityGate::sample(unsigned threshold)
{
    if (++accesses == Interval) {
        open = 100U * predictions >= threshold * Interval;
        accesses = predictions = 0;
    }
}

bool
DensityGate::admit(unsigned count)
{
    predictions = std::min(Interval, predictions + std::min(count, Interval));
    return open;
}

void
ContinuationTable::track(const Prediction &p)
{
    table[slot(p.address)] = p;
}

std::optional<Prediction>
ContinuationTable::take(Word pc, Word line, unsigned level)
{
    auto &tag = table[slot(line)];
    if (!tag.pc || tag.pc != pc || tag.address != line || tag.level != level)
        return std::nullopt;
    Prediction result = tag;
    tag = {};
    return result;
}

bool
FeedbackFilter::observe(Word pc, Word line)
{
    auto &sample = shadow[index(line)];
    if (!sample.level || sample.line != line || sample.pc != pc)
        return false;
    auto &h = entry(pc, sample.level);
    if (h.pc == pc && h.level == sample.level)
        h.hits = std::min(h.hits + 1, h.predictions);
    sample = {};
    return true;
}

bool
FeedbackFilter::admit(const Prediction &p, unsigned percent)
{
    auto &h = entry(p.pc, p.level);
    if (h.pc != p.pc || h.level != p.level)
        h = {p.pc, p.level};
    const bool allow = h.predictions < 32 ||
                       h.hits * 100 >= percent * h.predictions;
    auto &s = shadow[index(p.address)];
    if (s.pc == p.pc && s.line == p.address && s.level &&
        s.level <= p.level)
        return false;
    s = {p.address, p.pc, p.level};
    if (++h.predictions == 128) {
        h.predictions >>= 1;
        h.hits >>= 1;
    }
    return allow;
}

Word
Operation::apply(Word value, Word other) const
{
    Word a = value, b = same ? value : external ? other : imm;
    if (reverse)
        std::swap(a, b);
    if (unsignedWord || word)
        a = uint32_t(a);
    const unsigned shift = b & (word ? 31 : 63);
    Word result = 0;
    switch (op) {
      case Op::Load:
      case Op::Add: result = a + b; break;
      case Op::Sub: result = a - b; break;
      case Op::Shl: result = a << shift; break;
      case Op::Shr: result = a >> shift; break;
      case Op::Sar:
        result = word ? int32_t(a) >> shift : int64_t(a) >> shift;
        break;
      case Op::And: result = a & b; break;
      case Op::Or: result = a | b; break;
      case Op::Xor: result = a ^ b; break;
      case Op::Sh1Add: result = (a << 1) + b; break;
      case Op::Sh2Add: result = (a << 2) + b; break;
      case Op::Sh3Add: result = (a << 3) + b; break;
      case Op::Unsupported: break;
    }
    return word ? Word(int64_t(int32_t(result))) : result;
}

std::optional<Word>
Load::extract(const uint8_t *line, unsigned offset) const
{
    if (!line || !bytes || bytes > 8 || offset > 64U - bytes)
        return std::nullopt;
    Word value = 0;
    for (unsigned i = 0; i < bytes; ++i)
        value |= Word(line[offset + i]) << (8 * i);
    if (sign && bytes < 8 && (line[offset + bytes - 1] & 0x80))
        value |= ~Word(0) << (bytes * 8);
    return value;
}

Engine::Candidate *
Engine::Selector::find(Word pc)
{
    for (auto &c : candidates) {
        if (c.pc == pc)
            return &c;
    }
    return nullptr;
}

void
Engine::Selector::rank(unsigned minMiss)
{
    candidates.fill({});
    unsigned used = 0;
    std::sort(samples.begin(), samples.end(), [](auto &a, auto &b) {
        return std::tie(a.misses, a.age) > std::tie(b.misses, b.age);
    });
    for (auto &s : samples) {
        if (!s.pc || s.misses < minMiss || used == Top)
            break;
        candidates[used++] = Candidate{s.pc, 0, false, true};
    }
    // Rank by coverage using cross multiplication. Empty entries sort last.
    std::sort(samples.begin(), samples.end(), [](auto &a, auto &b) {
        if (!a.pc || !b.pc)
            return a.pc > b.pc;
        auto lhs = uint64_t(a.hits) * b.misses;
        auto rhs = uint64_t(b.hits) * a.misses;
        return std::tie(lhs, a.hits, a.age) > std::tie(rhs, b.hits, b.age);
    });
    for (unsigned i = 0; i < Top; ++i) {
        const auto &s = samples[i];
        if (!s.pc || uint64_t(s.hits) * 9 < s.misses)
            break;
        if (auto *c = find(s.pc))
            c->friendly = true;
        else
            candidates[used++] = Candidate{s.pc, 0, true, false};
    }
    samples.fill({});
    time = 0;
}

void
Engine::Extractor::observe(unsigned offset)
{
    if (freq[offset] == 255) {
        total = 0;
        for (auto &count : freq) {
            count >>= 1;
            total += count;
        }
    }
    ++freq[offset];
    ++total;
}

void
Engine::demand(unsigned level, Word pc, unsigned offset, bool miss, bool pfHit)
{
    if (!pc || level < 1 || level > 2 || offset >= 64)
        return;
    if (level == 1) {
        for (auto &entry : offsets) {
            if (entry.pc == pc) {
                entry.observe(offset);
                entry.age = ++age;
                break;
            }
        }
    }
    if (!miss && !pfHit)
        return;
    if (level == 1 && config.minDensity)
        gate.sample(config.minDensity);
    auto &selector = selectors[level - 1];
    auto *sample = &selector.samples.front();
    for (auto &s : selector.samples) {
        if (s.pc == pc) {
            sample = &s;
            break;
        }
        if (s.age < sample->age)
            sample = &s;
    }
    if (sample->pc != pc)
        *sample = Sample{pc};
    sample->hits += pfHit;
    sample->misses += miss;
    sample->age = ++selector.time;
    ++counters[level == 1 ? SamplesL1 : SamplesL2];
    if (selector.time >= config.epoch) {
        ++counters[Epochs];
        selector.rank(config.minMiss);
    }
}

bool
Engine::needsValues(Word pc) const
{
    for (const auto &s : sources) {
        if (pc && s.pc == pc)
            return true;
    }
    return false;
}

void
Engine::commit(const Instruction &inst)
{
    if (inst.binary && inst.pc) {
        for (auto &s : sources) {
            if (s.pc != inst.pc)
                continue;
            const Word observed = inst.values[s.index];
            s.stable = s.valid && observed == s.value;
            s.valid = true;
            s.value = observed;
            s.age = ++age;
            ++counters[SourceUpdates];
        }
    }
    if (!nodeCount) {
        if (!inst.pc || !inst.load.bytes || !inst.dest)
            return;
        for (unsigned level = 1; level <= 2; ++level) {
            auto *c = selectors[level - 1].find(inst.pc);
            if (!c || c->attempts >= config.attempts)
                continue;
            ++c->attempts;
            ++counters[Trees];
            treeLevel = level;
            treeFriendly = c->friendly;
            nodes[0] = Node{inst.pc, 0, inst.operation, inst.load, false};
            nodeCount = 1;
            window = 1;
            producer.fill(0);
            producer[inst.dest] = 1; // Node IDs are stored as index + 1.
            break;
        }
        return;
    }

    // Read sources before invalidating a read-modify-write destination.
    const unsigned left = producer[inst.src[0]];
    const unsigned right = inst.binary ? producer[inst.src[1]] : 0;
    if (inst.dest)
        producer[inst.dest] = 0;
    if ((left || right) && inst.pc && inst.operation.op != Op::Unsupported) {
        Operation op = inst.operation;
        op.reverse = !left;
        op.same = inst.binary && inst.src[0] == inst.src[1];
        op.external = inst.binary && !op.same &&
                      inst.src[op.reverse ? 0 : 1] != 0;
        auto *c = inst.load.bytes ?
            selectors[treeLevel - 1].find(inst.pc) : nullptr;
        if (inst.floatLeaf && c && c->successor)
            ++counters[FloatLeaves];
        nodes[nodeCount] = Node{inst.pc, (left ? left : right) - 1, op,
                                inst.load, c && c->successor};
        ++nodeCount;
        if (inst.dest)
            producer[inst.dest] = nodeCount;
    }
    if (++window >= MaxWindow || nodeCount == MaxNodes)
        finishTree();
}

void
Engine::finishTree()
{
    // A reverse pass marks shared prefixes once, even with multiple leaves.
    std::array<bool, MaxNodes> live{};
    for (unsigned i = nodeCount - 1; i; --i) {
        const auto &child = nodes[i];
        if (child.successor || live[i]) {
            live[child.parent] = true;
            record(nodes[child.parent], child);
        }
    }
    nodeCount = 0;
}

Engine::Row *
Engine::lookup(Word pc, unsigned level)
{
    for (auto &r : rows) {
        if (r.pc == pc && r.level == level)
            return &r;
    }
    return nullptr;
}

void
Engine::record(const Node &from, const Node &to)
{
    ++counters[Correlations];
    auto older = [](const auto &a, const auto &b) { return a.age < b.age; };
    auto *row = lookup(from.pc, treeLevel);
    if (!row) {
        row = &*std::min_element(rows.begin(), rows.end(), older);
        *row = {};
        row->pc = from.pc;
        row->level = treeLevel;
    }
    row->age = ++age;
    row->load = from.load;
    if (from.load.bytes) {
        auto *c = selectors[treeLevel - 1].find(from.pc);
        row->friendly = &from == &nodes[0] ? treeFriendly : c && c->friendly;
        if (row->friendly) {
            auto it = std::find_if(offsets.begin(), offsets.end(),
                [&](const auto &e) { return e.pc == from.pc; });
            if (it == offsets.end()) {
                it = std::min_element(offsets.begin(), offsets.end(), older);
                *it = Extractor{from.pc};
            }
            it->age = age;
        }
    }
    Edge *slot = &row->children[0];
    for (auto &edge : row->children) {
        if (edge.pc == to.pc) {
            slot = &edge;
            break;
        }
        if (edge.count < slot->count)
            slot = &edge;
    }
    unsigned count = slot->pc == to.pc ? std::min(255U, slot->count + 1) : 1;
    *slot = Edge{to.pc, to.operation, count};
    if (to.operation.external) {
        const unsigned index = to.operation.reverse ? 0 : 1;
        auto it = std::find_if(sources.begin(), sources.end(),
            [&](auto &s) { return s.pc == to.pc && s.index == index; });
        if (it == sources.end()) {
            it = std::min_element(sources.begin(), sources.end(), older);
            *it = Source{to.pc, index};
        }
        it->age = age;
    }
}

void
Engine::replay(const Row &row, Word value, unsigned depth, bool prefetched,
               unsigned &budget, std::vector<Prediction> &out)
{
    if (depth >= MaxNodes)
        return;
    for (auto &edge : row.children) {
        if (!edge.pc || budget == 0 || out.size() >= config.degree)
            break;
        --budget;
        auto &op = edge.operation;
        Word other = 0;
        if (op.external) {
            auto it = std::find_if(sources.begin(), sources.end(),
                [&](const auto &s) {
                    return s.pc == edge.pc && s.index == (op.reverse ? 0 : 1);
                });
            if (it == sources.end() || !it->stable) {
                ++counters[SourceMisses];
                continue;
            }
            other = it->value;
        }
        Word result = op.apply(value, other);
        if (op.op != Op::Load) {
            if (auto *next = lookup(edge.pc, row.level))
                replay(*next, result, depth + 1, prefetched, budget, out);
            continue;
        }
        ++counters[Candidates];
        Word line = result & ~Word(63);
        if (std::any_of(out.begin(), out.end(), [&](auto &p) {
                return p.address == line;
            })) {
            ++counters[Duplicate];
            continue;
        }
        out.push_back({edge.pc, line, depth + 1, prefetched ? row.level : 3,
                       unsigned(result & 63)});
    }
}

Scan
Engine::pointerScan(Word pc, unsigned offset, bool prefetched)
{
    Scan scan;
    if (!config.cdpPolicy || !pc || offset >= 64)
        return scan;
    auto *row = lookup(pc, 2);
    if (!row)
        row = lookup(pc, 1);
    if (!row || row->load.bytes != 8)
        return scan;
    if (config.cdpPolicy & 1) {
        scan.extend = false;
        ++counters[TrimmedExtensions];
    }
    if (config.cdpPolicy & 2) {
        // Never mask all fields on incomplete or ambiguous training.
        unsigned mask = 0;
        if (prefetched) {
            for (auto &e : offsets) {
                if (e.pc != pc || e.total < 16)
                    continue;
                for (unsigned i = 0; i < 8; ++i) {
                    if (10U * e.freq[8 * i] > e.total)
                        mask |= 1U << i;
                }
                break;
            }
        } else if (!(offset & 7)) {
            mask = 1U << (offset >> 3);
        }
        if (mask && mask != scan.mask) {
            scan.mask = mask;
            ++counters[RestrictedScans];
        }
    }
    return scan;
}

std::vector<Prediction>
Engine::response(unsigned level, Word pc, const uint8_t *line,
                 unsigned offset, bool prefetched, unsigned hitBytes)
{
    std::vector<Prediction> out;
    if (level < 1 || level > 2 ||
        (!prefetched && !(config.demandLevels & level)) ||
        !(config.paths & (prefetched ? level : 4U)))
        return out;
    auto *row = lookup(pc, level);
    if (!row || !row->load.bytes || (prefetched && !row->friendly))
        return out;
    if (hitBytes) {
        if (!config.hitReplay || prefetched || level != 1 ||
            row->load.bytes != hitBytes)
            return out;
        ++counters[HitMatches];
    }
    row->age = ++age;
    ++counters[prefetched ? PrefetchMatches : DemandMatches];
    unsigned budget = MaxNodes * 2;
    auto extract = [&](unsigned pos) {
        if (auto value = row->load.extract(line, pos)) {
            ++counters[Extracted];
            replay(*row, *value, 0, prefetched, budget, out);
        }
    };
    if (prefetched) {
        for (auto &e : offsets) {
            if (e.pc != pc)
                continue;
            bool dense = config.denseIndices && row->load.bytes == 4 &&
                         e.total >= 32;
            if (dense) {
                // Only lower the threshold when the original extractor
                // would predict no offset. Require broad aligned coverage.
                unsigned distinct = 0;
                for (unsigned i = 0; i < 64; ++i) {
                    if (10U * e.freq[i] > e.total || (i % 4 && e.freq[i])) {
                        dense = false;
                        break;
                    }
                    distinct += e.freq[i] != 0;
                }
                dense &= distinct >= 12;
            }
            for (unsigned i = 0; i < 64 && out.size() < config.degree; ++i) {
                if (10U * e.freq[i] > e.total) {
                    extract(i);
                } else if (dense && 20U * e.freq[i] > e.total) {
                    ++counters[DenseOffsets];
                    extract(i);
                }
            }
            break;
        }
    } else {
        extract(offset);
    }
    if (config.minDensity && !gate.admit(out.size())) {
        counters[Sparse] += out.size();
        out.clear();
    }
    return out;
}

} // namespace gem5::prefetch::icp
