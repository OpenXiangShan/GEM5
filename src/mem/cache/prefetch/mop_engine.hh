// Online reconstruction of MoP (arXiv:2608.13027v2, Sections III-IV).
// Addresses are virtual byte addresses at the interface and lines internally.
#ifndef __MEM_CACHE_PREFETCH_MOP_ENGINE_HH__
#define __MEM_CACHE_PREFETCH_MOP_ENGINE_HH__

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace gem5::prefetch::mop
{

using Line = uint64_t;
using Delta = int64_t;

// Four-way LRU. Keep full keys and addresses in the simulator.
template<class T, unsigned Entries = 256>
class Table
{
    struct Way
    {
        uint64_t key = 0, age = 0;
        T data{};
    };
    std::array<std::array<Way, 4>, Entries / 4> sets{};
    uint64_t time = 0;

  public:
    T &get(uint64_t key)
    {
        auto &set = sets[(key ^ (key >> 8) ^ (key >> 17)) % sets.size()];
        Way *pick = &set[0];
        for (auto &w : set) {
            if (w.age && w.key == key) {
                w.age = ++time;
                return w.data;
            }
            if (w.age < pick->age)
                pick = &w;
        }
        *pick = {key, ++time, {}};
        return pick->data;
    }
};

struct Stride
{
    Line last = 0;
    Delta delta = 0;
    int conf = 0;
    bool valid = false;

    void train(Line now)
    {
        if (valid && last != now) {
            Delta d = now - last;
            if (d == delta)
                conf = std::min(7, conf + 1);
            else if (conf > 1)
                --conf;
            else
                delta = d, conf = 1;
        }
        valid = true;
        last = now;
    }
};

struct Allocation
{
    // 0 = UI, 1..6 = IA0..5, -1..-9 = IB0..-8.
    struct Sample { int state = 0, issued = 0, confirmed = 0; };
    std::array<Sample, 3> sources{};
    int demands = 0, dead = 0;

    void update(bool issued)
    {
        dead = std::max(0, dead + (issued ? -1 : 1));
        if (dead == 150) {
            *this = {};
            return;
        }
        if (++demands != 100)
            return;
        demands = 0;
        bool promoted = false;
        for (auto &s : sources) {
            if (s.state < -1)
                ++s.state;
            else if (s.state >= 0 && s.issued) {
                if (4 * s.confirmed > 3 * s.issued)
                    s.state = std::min(6, s.state + 1);
                else if (s.state == 1 || (s.state > 1 &&
                         20 * s.confirmed < s.issued))
                    --s.state;
                else if (!s.state && 20 * s.confirmed < s.issued)
                    s.state = -9;
            }
            promoted |= s.state > 0;
            s.issued = s.confirmed = 0;
        }
        for (auto &s : sources)
            if (s.state == 0 || s.state == -1)
                s.state = promoted ? -1 : 0;
    }
};

class Engine
{
    struct Region
    {
        uint64_t bits = 0, signature = 0, prior = 0;
        unsigned last = 0;
        int direction = 0, run = 0;
    };
    struct Pattern { uint64_t recent = 0, merged = 0; };
    struct Sandbox
    {
        uint64_t pc = 0;
        unsigned samples = 0;
        int level = 0;
    };
    struct Stream
    {
        Stride lines, bytes;
        std::array<Stride, 3> lanes{};
        std::array<Delta, 6> period{};
        unsigned seen = 0, prevHistory = 0;
        int depth = 3;
        Line head = 0;
        bool segment = false;
        struct Vote { Delta delta = 0; int count = 0; };
        std::array<Vote, 4> votes{};
    };
    struct Correlation { Line next = 0; int conf = 0; };
    struct BranchStride { Delta delta = 0; int conf = 0; };
    struct History { Line line = 0; };
    struct Window
    {
        unsigned fills = 0, useful = 0;
        uint64_t resume = 0;
        void fill(unsigned size, uint64_t time)
        {
            if (++fills == size) {
                if (4 * useful < size)
                    resume = time + 2048;
                fills = useful = 0;
            }
        }
    };
    Table<Allocation, 64> allocation;
    Table<Region, 16> regions;
    Table<Pattern, 64> pht;
    Table<Stride, 64> cs, gs;
    Table<Region, 8> rst;
    Table<Sandbox, 512> box;
    Table<Stream> streams;
    Table<Stride> local;
    Table<Correlation, 1024> pairs;
    Table<BranchStride, 4096> branches;
    Table<uint64_t, 1024> ghbIndex;
    std::array<History, 2048> ghb{};
    uint64_t time = 0, seq = 0;
    Window all, k1, k6;
    const bool xs, baseOnly, kOnly;

  public:
    explicit Engine(const std::string &mode)
        : xs(mode == "xs" || mode == "xs-k"), baseOnly(mode == "base"),
          kOnly(mode == "xs-k") {}

    void useful(int src)
    {
        if (src >= 4)
            ++all.useful;
        if (src == 11)
            ++k1.useful;
        if (src == 16)
            ++k6.useful;
    }
    void fill(int src)
    {
        if (src >= 4)
            all.fill(128, time);
        if (src == 11)
            k1.fill(32, time);
        if (src == 16)
            k6.fill(32, time);
    }
    void remember(Line line) { box.get(line).level = 1; }

    struct Result
    {
        int generated = 0, duplicates = 0, winner = 0, depth = 0;
        bool residual = false, throttled = false;
    };

    template<class Emit>
    Result access(uint64_t pc, uint64_t addr, unsigned history, bool miss,
                  int late, bool busy, Emit emit)
    {
        ++time;
        Result r;
        const Line line = addr >> 6;
        const unsigned off = line & 63;
        const Line page = line >> 6;
        auto &s = streams.get(pc);
        const bool valid = s.lines.valid;
        const Line last = s.lines.last;
        const Delta d = line - last;
        const Delta bytes = addr - s.bytes.last;
        s.lines.train(line);
        s.bytes.train(addr);
        auto &region = regions.get(page);
        const uint64_t bit = 1ULL << off;
        const bool first = !region.bits;
        if (first)
            region.signature = (pc << 6) ^ off;
        const uint64_t old = region.bits;
        region.bits |= bit;
        const int dir = off > region.last ? 1 : -1;
        if (!first && !(old & bit)) {
            region.run = dir == region.direction ? region.run + 1 : 1;
            region.direction = dir;
        }
        region.last = off;

        // Alecto samples hypothetical CS while it waits for AT promotion.
        auto &at = allocation.get(pc);
        auto &hit = box.get(line);
        if (!xs && hit.pc == pc)
            for (int i = 0; i < 3; ++i)
                if (hit.samples & (1 << i))
                    ++at.sources[i].confirmed;
        hit.samples = 0;
        hit.level = 1;

        // Table I source order. An admitted base request blocks extensions,
        // but not other base engines. A duplicate never claims the gate.
        auto send = [&](int src, Line target, int level = 1) {
            if (target == line || target >= (1ULL << 58))
                return;
            if (src > 3) {
                if (!r.residual || (r.winner && r.winner != src) ||
                    (kOnly && src < 11))
                    return;
                if (time < all.resume || (src == 11 && time < k1.resume) ||
                    (src == 16 && time < k6.resume)) {
                    r.throttled = true;
                    return;
                }
            }
            auto &slot = box.get(target);
            if (src <= 3) {
                auto &sample = at.sources[src - 1];
                if (slot.pc != pc) {
                    slot.pc = pc;
                    slot.samples = 0;
                }
                const unsigned mask = 1 << (src - 1);
                if (!(slot.samples & mask)) {
                    ++sample.issued;
                    slot.samples |= mask;
                }
                if (src == 2 && sample.state == 0)
                    return;
            }
            ++r.generated;
            if (slot.level && slot.level <= level) {
                ++r.duplicates;
                return;
            }
            if (emit(src, target << 6, level)) {
                slot.level = level;
                r.winner = src;
                if (src == 11)
                    r.depth = s.depth;
            }
        };

        if (!xs) {
            auto &p = pht.get(region.signature);
            if (first) {
                auto &a = at.sources[0];
                int n = 0;
                for (int j = 1; a.state >= 0 && j < 64 && n < 3 + a.state; ++j) {
                    const unsigned i = (off + j) & 63;
                    if (p.merged & (1ULL << i))
                        send(1, page * 64 + i, ++n > 3 ? 2 : 1);
                }
                region.prior = p.recent;
                p.recent = bit;
            } else {
                p.merged |= region.prior & region.bits;
                p.recent |= bit;
            }
            auto &c = at.sources[1];
            if (c.state >= 0) {
                auto &st = cs.get(pc);
                st.train(line);
                if (st.conf >= 2 && std::abs(st.delta) <= 256)
                    for (int i = 1; i <= 3 + c.state; ++i)
                        send(2, line + i * st.delta, i > 3 ? 2 : 1);
            }
            auto &g = at.sources[2];
            if (g.state >= 0) {
                auto &st = gs.get(pc);
                st.train(line);
                auto &area = rst.get(page);
                area.bits |= bit;
                if (area.bits != bit && off != area.last)
                    area.direction = off > area.last ? 1 : -1;
                area.last = off;
                if (__builtin_popcountll(area.bits) >= 4 &&
                    std::abs(st.delta) == 1 && st.delta == area.direction)
                    for (int i = 1; i <= 3 + g.state; ++i)
                        send(3, line + i * area.direction, i > 3 ? 2 : 1);
            }
            at.update(r.winner != 0);
        }
        r.residual = !busy && !r.winner;
        if (baseOnly)
            return r;

        // Train even when another source won, or the throttle is active.
        const Delta stride = s.lines.delta;
        if (s.lines.conf >= 3 && std::abs(stride) == 1)
            for (int i = 8; i <= 12; ++i)
                send(4, line + stride * i);
        if (region.run >= 3 && __builtin_popcountll(region.bits) >= 5)
            for (int i = 1; i <= 3; ++i)
                if ((line + i * dir) / 64 == page)
                    send(5, line + i * dir);

        // Associate each access with a predicted lane, otherwise with the
        // nearest unconfirmed lane. Keep distant streams separate.
        Stride *lane = nullptr;
        for (auto &l : s.lanes) {
            if (l.conf && l.last + l.delta == line) {
                lane = &l;
                break;
            }
            if (l.valid && l.conf < 2 && std::abs(Delta(line - l.last)) <= 32 &&
                (!lane || std::abs(Delta(line - l.last)) <
                          std::abs(Delta(line - lane->last))))
                lane = &l;
        }
        if (!lane) {
            lane = &*std::min_element(s.lanes.begin(), s.lanes.end(),
                [](const auto &a, const auto &b) {
                    return a.valid != b.valid ? !a.valid : a.conf < b.conf;
                });
            *lane = {};
        }
        lane->train(line);
        if (lane->conf >= 2 && lane->delta != stride)
            send(6, line + lane->delta * 2);

        if (region.run >= 2 && ((dir > 0 && off >= 60) || (dir < 0 && off <= 3)))
            send(7, dir > 0 ? (page + 1) * 64 : page * 64 - 1);
        if (miss && !(old & bit) && (old & ((bit << 1) | (bit >> 1))))
            send(8, line + dir);
        if (s.bytes.conf >= 3 && std::abs(s.bytes.delta) < 64) {
            int steps = 1 + 64 / std::abs(s.bytes.delta);
            send(9, (addr + steps * s.bytes.delta) >> 6);
        }

        if (valid && d) {
            auto &pair = pairs.get(last);
            if (pair.next == line)
                pair.conf = std::min(3, pair.conf + 1);
            else if (!pair.conf)
                pair = {line, 1};
            else
                --pair.conf;
        }
        auto &next = pairs.get(line);
        if (next.conf >= 2)
            send(10, next.next);

        if (late == 11)
            s.depth = std::min(8, s.depth + 1);
        else if (s.lines.conf < 3 || time < k1.resume)
            s.depth = std::max(3, s.depth - 1);
        if (s.lines.conf >= 3 && std::abs(stride) <= 256)
            for (int i = 1; i <= s.depth; ++i)
                send(11, line + i * stride);

        auto &sub = local.get((pc * 0x9e3779b9ULL) ^ page);
        sub.train(line);
        Line target = line + sub.delta * 2;
        if (sub.conf >= 2 && target / 64 == page)
            send(12, target);

        if (valid) {
            auto &a = s.period;
            std::rotate(a.begin(), a.begin() + 1, a.end());
            a.back() = bytes;
            s.seen = std::min(6u, s.seen + 1);
            for (unsigned n : {2u, 3u}) {
                if (s.seen < 2 * n || !std::equal(a.end() - n, a.end(),
                    a.end() - 2 * n))
                    continue;
                uint64_t pred = addr;
                for (unsigned i = 0; i < n * 4 && pred / 64 == line; ++i)
                    pred += a[6 - n + i % n];
                if (std::abs(Delta(pred / 64 - line)) <= 256)
                    send(13, pred / 64);
                break;
            }
        }

        if (valid && std::abs(d) > 32) {
            s.head = line;
            s.segment = true;
            for (auto &v : s.votes)
                if (v.count >= 2)
                    send(14, line + v.delta);
        } else if (s.segment && d) {
            Delta delta = line - s.head;
            if (std::abs(delta) <= 16 && delta) {
                auto *victim = &s.votes[0];
                for (auto &v : s.votes) {
                    if (v.count && v.delta == delta) {
                        victim = &v;
                        break;
                    }
                    if (v.count < victim->count)
                        victim = &v;
                }
                if (!victim->count || victim->delta == delta) {
                    victim->delta = delta;
                    victim->count = std::min(15, victim->count + 1);
                } else {
                    for (auto &v : s.votes)
                        --v.count;
                }
            } else {
                s.segment = false;
            }
        }

        // G/AC: replay successors of the last occurrence before appending.
        auto &index = ghbIndex.get(line);
        if (index && seq - index < ghb.size() && ghb[index % ghb.size()].line == line)
            for (uint64_t i = index + 1; i <= std::min(index + 3, seq); ++i)
                send(15, ghb[i % ghb.size()].line);
        if (!seq || ghb[seq % ghb.size()].line != line) {
            index = ++seq;
            ghb[seq % ghb.size()] = {line};
        }
        if (s.lines.conf >= 3 && std::abs(stride) > 256)
            send(16, line + stride * 2);

        // The previous access's history predicts the transition *to* now.
        auto key = [pc](unsigned h) { return (pc << 10) ^ h; };
        if (valid) {
            auto &prev = branches.get(key(s.prevHistory));
            if (prev.delta == d && d > 0)
                prev.conf = std::min(7, prev.conf + 1);
            else if (prev.conf > 1)
                --prev.conf;
            else
                prev = {d, d > 0 ? 1 : 0};
        }
        s.prevHistory = history;
        auto &b = branches.get(key(history));
        if (miss && b.conf >= 2 && b.delta <= 256 &&
            !(s.lines.conf >= 3 && b.delta == stride))
            send(17, line + b.delta);
        return r;
    }
};

} // namespace gem5::prefetch::mop

#endif
