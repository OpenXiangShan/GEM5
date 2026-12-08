#include "mem/cache/prefetch/icp_model.hh"

#include <algorithm>
#include <cassert>
#include <limits>
#include <tuple>

namespace gem5::prefetch
{

bool
IcpModel::Instruction::operator==(const Instruction &other) const
{
    return std::tie(op, immediate, loadBytes, signExtend, wordOp,
                    usesImmediate) ==
           std::tie(other.op, other.immediate, other.loadBytes,
                    other.signExtend, other.wordOp, other.usesImmediate);
}

IcpModel::IcpModel(unsigned epoch, unsigned top, unsigned miss_threshold,
                   unsigned attempts)
    : epoch(epoch), top(top), missThreshold(miss_threshold),
      attemptLimit(attempts)
{
    assert(epoch > 0 && epoch <= 65535 && top > 0 && top <= 32 &&
           attempts > 0);
}

void
IcpModel::clear()
{
    for (auto &level : levels) {
        level.samples = {};
        level.candidates.clear();
        level.events = 0;
    }
    rows = {};
    offsets = {};
    values = {};
    producers = {};
    replay.clear();
    nodeCount = commitCount = rebuildCycles = 0;
}

void
IcpModel::access(unsigned level, Word pc, unsigned offset, bool miss,
                 bool pf_hit)
{
    assert(level >= 1 && level <= 2 && offset < LineBytes);
    auto *row = findRow(pc);
    if (row && row->friendly[level - 1]) {
        auto *entry = findOffsets(pc, level);
        if (entry) {
            entry->last = ++age;
            if (entry->counts[offset] == 15) {
                for (auto &count : entry->counts)
                    count /= 2;
            }
            ++entry->counts[offset];
        }
    }
    if (!miss && !pf_hit)
        return;

    auto &state = levels[level - 1];
    auto entry = std::find_if(state.samples.begin(), state.samples.end(),
        [pc](const Sample &sample) { return sample.last && sample.pc == pc; });
    if (entry == state.samples.end()) {
        entry = std::min_element(state.samples.begin(), state.samples.end(),
            [](const Sample &a, const Sample &b) { return a.last < b.last; });
        *entry = Sample{};
        entry->pc = pc;
    }
    entry->last = ++age;
    entry->hits += pf_hit;
    entry->misses += miss;
    if (++state.events == epoch)
        endEpoch(state);
}

void
IcpModel::endEpoch(Level &level)
{
    level.candidates.clear();

    auto select = [&](bool friendly) {
        auto sorted = level.samples;
        auto score = [friendly](const Sample &a, const Sample &b) {
            if (friendly)
                return int64_t(a.hits) * (b.hits + b.misses) -
                       int64_t(b.hits) * (a.hits + a.misses);
            return int64_t(a.misses) - b.misses;
        };
        std::sort(sorted.begin(), sorted.end(),
            [&](const Sample &a, const Sample &b) {
                if (bool(a.last) != bool(b.last))
                    return bool(a.last);
                const auto order = score(a, b);
                return order ? order > 0 : a.pc < b.pc;
            });
        unsigned selected = 0;
        for (const auto &sample : sorted) {
            if (!sample.last || selected == top)
                break;
            if (friendly ? sample.hits * 10 < sample.hits + sample.misses :
                           sample.misses < missThreshold)
                continue;
            auto candidate = std::find_if(level.candidates.begin(),
                level.candidates.end(), [&](const Candidate &entry) {
                    return entry.pc == sample.pc;
                });
            if (candidate == level.candidates.end()) {
                if (level.candidates.size() == TableRows)
                    break;
                level.candidates.push_back({sample.pc});
                candidate = level.candidates.end() - 1;
            }
            if (friendly)
                candidate->friendly = true;
            else
                candidate->successor = true;
            ++selected;
        }
    };
    select(false);
    select(true);
    level.samples = {};
    level.events = 0;
    ++counts.epochs;
}

IcpModel::Candidate *
IcpModel::findCandidate(unsigned level, Word pc)
{
    auto &candidates = levels[level - 1].candidates;
    auto iter = std::find_if(candidates.begin(), candidates.end(),
        [pc](const Candidate &c) { return c.pc == pc; });
    return iter == candidates.end() ? nullptr : &*iter;
}

void
IcpModel::assignProducer(int reg, int node)
{
    if (reg == NoRegister)
        return;
    Producer *available = nullptr;
    for (auto &producer : producers) {
        if (producer.reg == reg) {
            producer = node < 0 ? Producer{} :
                       Producer{reg, static_cast<unsigned>(node)};
            return;
        }
        if (producer.reg == NoRegister)
            available = &producer;
    }
    if (node >= 0) {
        assert(available);
        *available = {reg, static_cast<unsigned>(node)};
    }
}

int
IcpModel::findProducer(int reg) const
{
    if (reg != NoRegister) {
        for (const auto &producer : producers) {
            if (producer.reg == reg)
                return producer.node;
        }
    }
    return -1;
}

void
IcpModel::retire(const Commit &record)
{
    if (record.gap) {
        nodeCount = commitCount = rebuildCycles = 0;
        ++counts.gaps;
    }
    for (unsigned idx = 0; idx < record.src.size(); ++idx) {
        auto *value = findValue(record.pc, idx);
        if (value && record.src[idx].valid) {
            value->confident = value->seen &&
                               value->last == record.src[idx].value;
            value->last = record.src[idx].value;
            value->age = ++age;
            value->seen = true;
        }
    }
    if (rebuildCycles)
        return;

    if (!nodeCount) {
        if (record.inst.op != Op::Load || record.dest[0] == NoRegister)
            return;

        for (unsigned level = 1; level <= 2; ++level) {
            auto *candidate = findCandidate(level, record.pc);
            if (candidate && candidate->attempts < attemptLimit) {
                ++candidate->attempts;
                treeLevel = level;
                nodes[0] = {record.pc, record.inst, 0, 0, false, false,
                            candidate->friendly};
                producers = {};
                assignProducer(record.dest[0], 0);
                ++counts.trees;
                nodeCount = commitCount = 1;
                return;
            }
        }
        return;
    }

    unsigned input = 0;
    int parent = findProducer(record.src[0].reg);
    if (parent < 0) {
        input = 1;
        parent = findProducer(record.src[1].reg);
    }
    int node = -1;
    if (parent >= 0) {
        const auto *candidate = findCandidate(treeLevel, record.pc);
        const bool load = record.inst.op == Op::Load;
        const bool successor = load && candidate && candidate->successor;
        const bool friendly = load && candidate && candidate->friendly;
        // Both operands may come from this parent (e.g. add x3, x2, x2).
        const bool external = record.inst.op != Op::Load &&
                              !record.inst.usesImmediate &&
                              findProducer(record.src[1 - input].reg) != parent;
        node = nodeCount++;
        nodes[node] = {record.pc, record.inst, unsigned(parent), input,
                       external, successor, friendly};
    }
    for (unsigned i = 0; i < record.dest.size(); ++i) {
        assignProducer(record.oldDest[i], -1);
        assignProducer(record.dest[i], i == 0 ? node : -1);
    }

    ++commitCount;
    if (commitCount == TreeCommits)
        ++counts.limitCommits;
    if (nodeCount == TreeNodes)
        ++counts.limitNodes;
    if (commitCount == TreeCommits || nodeCount == TreeNodes)
        rebuildCycles = nodeCount;
}

void
IcpModel::stepTraining()
{
    if (rebuildCycles && --rebuildCycles == 0)
        installTree();
}

void
IcpModel::installTree()
{
    // Node IDs are in creation order, so each parent is visited first.
    std::array<bool, TreeNodes> reachable{}, needed{};
    reachable[0] = true;
    for (unsigned i = 1; i < nodeCount; ++i) {
        const auto &node = nodes[i];
        reachable[i] = reachable[node.parent] &&
                       node.inst.op != Op::Unsupported;
        needed[i] = reachable[i] && node.successor;
        counts.unsupported += node.successor && !reachable[i];
    }
    for (unsigned i = nodeCount - 1; i > 0; --i) {
        if (needed[i])
            needed[nodes[i].parent] = true;
    }
    for (unsigned i = 1; i < nodeCount; ++i) {
        if (needed[i])
            installEdge(nodes[nodes[i].parent], nodes[i]);
    }
    nodeCount = commitCount = 0;
}

IcpModel::Row *
IcpModel::findRow(Word pc)
{
    auto it = std::find_if(rows.begin(), rows.end(),
        [pc](const Row &row) { return row.last && row.pc == pc; });
    return it == rows.end() ? nullptr : &*it;
}

IcpModel::Row &
IcpModel::allocateRow(Word pc)
{
    auto *row = findRow(pc);
    if (!row) {
        row = &*std::min_element(rows.begin(), rows.end(),
            [](const Row &a, const Row &b) { return a.last < b.last; });
        *row = Row{};
        row->pc = pc;
    }
    row->last = ++age;
    return *row;
}

void
IcpModel::installEdge(const Node &from, const Node &to)
{
    auto &row = allocateRow(from.pc);
    if (from.inst.op == Op::Load) {
        if (from.friendly) {
            const bool reset = !row.friendly[treeLevel - 1] ||
                               !(row.load == from.inst);
            allocateOffsets(from.pc, treeLevel, reset);
        }
        row.load = from.inst;
        row.root[treeLevel - 1] = true;
        row.friendly[treeLevel - 1] = from.friendly;
    }
    auto edge = std::find_if(row.edges.begin(), row.edges.end(),
        [&](const Edge &entry) {
            return entry.level == treeLevel && entry.to.pc == to.pc &&
                   entry.to.inst == to.inst && entry.to.input == to.input &&
                   entry.to.external == to.external;
        });
    if (edge == row.edges.end()) {
        edge = std::min_element(row.edges.begin(), row.edges.end(),
            [](const Edge &a, const Edge &b) {
                return std::tie(a.count, a.last) < std::tie(b.count, b.last);
            });
        const unsigned old_level = edge->level;
        if (edge->count)
            ++counts.replacements;
        *edge = Edge{to, static_cast<uint8_t>(treeLevel), 0, 0};
        if (old_level && old_level != treeLevel &&
            std::none_of(row.edges.begin(), row.edges.end(),
                [old_level](const Edge &e) { return e.level == old_level; })) {
            row.root[old_level - 1] = false;
            row.friendly[old_level - 1] = false;
            if (auto *entry = findOffsets(from.pc, old_level))
                *entry = {};
        }
        ++counts.installed;
    }
    if (edge->count != std::numeric_limits<uint8_t>::max())
        ++edge->count;
    edge->last = ++age;
    if (to.external)
        allocateValue(to.pc, 1 - to.input);
}

IcpModel::OffsetEntry *
IcpModel::findOffsets(Word pc, unsigned level)
{
    auto it = std::find_if(offsets.begin(), offsets.end(),
        [pc, level](const OffsetEntry &entry) {
            return entry.last && entry.pc == pc && entry.level == level;
        });
    return it == offsets.end() ? nullptr : &*it;
}

void
IcpModel::allocateOffsets(Word pc, unsigned level, bool reset)
{
    auto *entry = findOffsets(pc, level);
    if (!entry) {
        entry = &*std::min_element(offsets.begin(), offsets.end(),
            [](const auto &a, const auto &b) { return a.last < b.last; });
        reset = true;
    }
    if (reset)
        *entry = OffsetEntry{pc, level, 0, {}};
    entry->last = ++age;
}

IcpModel::Value *
IcpModel::findValue(Word pc, unsigned operand)
{
    auto it = std::find_if(values.begin(), values.end(), [&](const Value &v) {
        return v.age && v.pc == pc && v.operand == operand;
    });
    return it == values.end() ? nullptr : &*it;
}

void
IcpModel::allocateValue(Word pc, unsigned operand)
{
    auto *value = findValue(pc, operand);
    if (!value) {
        value = &*std::min_element(values.begin(), values.end(),
            [](const Value &a, const Value &b) { return a.age < b.age; });
        *value = Value{};
        value->pc = pc;
        value->operand = operand;
    }
    value->age = ++age;
}

unsigned
IcpModel::pcTag(Word pc)
{
    const auto low = pc & 15;
    unsigned high = 0;
    for (pc >>= 4; pc; pc >>= 6)
        high ^= pc & 63;
    return (high << 4) | low;
}

void
IcpModel::fill(Word pc, const uint8_t *line, unsigned offset, unsigned bytes,
               const Origin &origin)
{
    assert(origin.level >= 1 && origin.level <= 2);
    ++(origin.demand ? counts.demandFills : counts.prefetchFills);
    Row *match = nullptr;
    const unsigned level = origin.level - 1;
    for (auto &row : rows) {
        if (!row.last || !row.root[level] || pcTag(row.pc) != pcTag(pc))
            continue;
        if (match) {
            ++counts.aliases;
            return;
        }
        match = &row;
    }
    if (!match || (!origin.demand && !match->friendly[level]))
        return;
    if (origin.demand && bytes != match->load.loadBytes)
        return;

    auto extract = [&](unsigned start) {
        const unsigned width = match->load.loadBytes;
        if (!width || start >= LineBytes || width > LineBytes - start)
            return;
        Word value = 0;
        for (unsigned byte = 0; byte < width; ++byte)
            value |= Word(line[start + byte]) << (8 * byte);
        if (match->load.signExtend)
            value = extend(value, width * 8);
        enqueueEdges(*match, value, origin, 1);
    };
    if (origin.demand) {
        extract(offset);
    } else {
        const auto *entry = findOffsets(match->pc, origin.level);
        if (!entry)
            return;
        unsigned total = 0;
        for (auto count : entry->counts)
            total += count;
        for (unsigned i = 0; i < LineBytes; ++i) {
            if (10 * entry->counts[i] > total)
                extract(i);
        }
    }
}

void
IcpModel::enqueueEdges(Row &row, Word value, const Origin &origin,
                      unsigned depth)
{
    // A learned PC graph can contain an arithmetic back-edge; bound every walk.
    if (depth >= TreeNodes)
        return;
    for (const auto &edge : row.edges) {
        if (edge.level != origin.level)
            continue;
        if (replay.size() == ReplayCapacity) {
            ++counts.replayDropped;
            continue;
        }
        replay.push_back({edge.to, value, origin, depth});
        ++counts.replays;
    }
}

std::optional<IcpModel::Prediction>
IcpModel::stepReplay()
{
    if (replay.empty())
        return std::nullopt;

    const auto item = replay.front();
    replay.pop_front();
    const auto &node = item.node;
    if (node.inst.op == Op::Load) {
        ++counts.candidates;
        return Prediction{item.input + node.inst.immediate,
                          node.pc, item.origin};
    }

    Word other = node.inst.usesImmediate ? node.inst.immediate : item.input;
    if (node.external) {
        const auto *source = findValue(node.pc, 1 - node.input);
        if (!source || !source->confident) {
            ++counts.noConfidence;
            return std::nullopt;
        }
        other = source->last;
    }
    auto *row = findRow(node.pc);
    if (row) {
        const Word lhs = node.input == 0 ? item.input : other;
        const Word rhs = node.input == 0 ? other : item.input;
        enqueueEdges(*row, compute(node.inst, lhs, rhs), item.origin,
                     item.depth + 1);
    }
    return std::nullopt;
}

IcpModel::Word
IcpModel::extend(Word value, unsigned bits)
{
    if (bits == 64)
        return value;
    const Word sign = Word{1} << (bits - 1);
    const Word mask = (sign << 1) - 1;
    return ((value & mask) ^ sign) - sign;
}

IcpModel::Word
IcpModel::compute(const Instruction &inst, Word lhs, Word rhs)
{
    const unsigned shift = rhs & (inst.wordOp ? 31 : 63);
    Word result = 0;
    switch (inst.op) {
      case Op::Add: result = lhs + rhs; break;
      case Op::Sub: result = lhs - rhs; break;
      case Op::Shl: result = lhs << shift; break;
      case Op::Shr:
        result = (inst.wordOp ? lhs & 0xffffffff : lhs) >> shift;
        break;
      case Op::Sar: {
        const auto signed_lhs =
            static_cast<int64_t>(inst.wordOp ? extend(lhs, 32) : lhs);
        result = signed_lhs >> shift;
        break;
      }
      case Op::And: result = lhs & rhs; break;
      case Op::Or: result = lhs | rhs; break;
      case Op::Xor: result = lhs ^ rhs; break;
      default: assert(false);
    }
    return inst.wordOp ? extend(result, 32) : result;
}

} // namespace gem5::prefetch
