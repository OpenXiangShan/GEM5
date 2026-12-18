#ifndef __CPU_PRED_BTB_LAST_LEVEL_STORE_HH__
#define __CPU_PRED_BTB_LAST_LEVEL_STORE_HH__

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <vector>

namespace gem5::branch_prediction::btb_pred
{

struct ContextHistory
{
    // Eight PCs identify a context. Look ahead by four branches.
    std::array<uint16_t, 12> pcs{};

    void push(uint64_t pc)
    {
        std::move_backward(pcs.begin(), pcs.end() - 1, pcs.end());
        pcs[0] = (pc >> 1) & 0x3fff;
    }

    uint16_t id(unsigned skip) const
    {
        unsigned result = 0;
        for (unsigned i = 0; i < 8; ++i)
            result ^= static_cast<unsigned>(pcs[skip + i]) << ((2 * i) % 14);
        return result & 0x3fff;
    }
};

class LastLevelStore
{
  public:
    using Tags = std::array<uint16_t, 8>;
    struct Pattern
    {
        int table = -1;
        uint16_t tag = 0;
        int count = 0;

        int strength() const
        {
            return count < 0 ? -count - 1 : count;
        }

        void train(bool taken)
        {
            count = std::clamp(count + (taken ? 1 : -1), -4, 3);
        }
    };

    struct Row
    {
        int id = -1;
        std::array<Pattern, 16> patterns{};

        int confidence() const
        {
            int n = 0;
            for (const auto &p : patterns)
                n += p.table >= 0 && p.strength() >= 2;
            return std::min(n, 3);
        }

        Pattern *match(const Tags &tags, int low, int high = 7)
        {
            Pattern *best = nullptr;
            for (auto &p : patterns) {
                if (p.table >= low && p.table <= high &&
                    p.tag == tags[p.table] &&
                    (!best || p.table > best->table))
                    best = &p;
            }
            return best;
        }

        void allocate(const Tags &tags, int table, bool taken)
        {
            // Two adjacent XiangShan history lengths share four slots.
            auto first = patterns.begin() + (table / 2) * 4;
            auto victim = first;
            for (auto p = first; p != first + 4; ++p) {
                if (p->table < 0) {
                    victim = p;
                    break;
                }
                if (p->strength() < victim->strength() ||
                    (p->strength() == victim->strength() &&
                     p->table < victim->table))
                    victim = p;
            }
            *victim = {table, tags[table], taken ? 0 : -1};
        }
    };

  private:
    // The buffer refers to directory rows. Eviction explicitly invalidates
    // its copy, so a reused directory slot can never supply a stale hit.
    struct Way
    {
        Row *row = nullptr;
        uint64_t age = 0;
    };
    struct Request
    {
        uint16_t id;
        uint64_t due;
    };
    // Seven rows per set, with a small four-way prediction buffer.
    std::vector<std::array<Row, 7>> directory{2048};
    std::array<std::array<Way, 4>, 16> buffer{};
    std::deque<Request> pending;
    uint64_t order = 0;

    void install(Row &row)
    {
        auto &set = buffer[row.id & 15];
        auto victim = &set[0];
        for (auto &way : set) {
            if (way.row == &row)
                return;
            if (way.age < victim->age)
                victim = &way;
        }
        *victim = {&row, ++order};
    }

  public:
    Row *find(uint16_t id)
    {
        for (auto &row : directory[id & 2047])
            if (row.id == id)
                return &row;
        return nullptr;
    }

    Row *cached(uint16_t id)
    {
        for (auto &way : buffer[id & 15]) {
            if (way.row && way.row->id == id) {
                way.age = ++order;
                return way.row;
            }
        }
        return nullptr;
    }

    Row &create(uint16_t id)
    {
        auto &set = directory[id & 2047];
        auto victim = &set[0];
        for (auto &row : set) {
            if (row.id < 0) {
                victim = &row;
                break;
            }
            if (row.confidence() < victim->confidence())
                victim = &row;
        }
        if (victim->id >= 0) {
            pending.erase(std::remove_if(pending.begin(), pending.end(),
                [victim](const Request &q) { return q.id == victim->id; }),
                pending.end());
            for (auto &way : buffer[victim->id & 15])
                if (way.row == victim)
                    way = {};
        }
        *victim = Row{};
        victim->id = id;
        install(*victim);
        return *victim;
    }

    bool request(uint16_t id, uint64_t now, uint64_t latency)
    {
        auto row = find(id);
        if (!row || cached(id))
            return false;
        for (const auto &q : pending)
            if (q.id == id)
                return false;
        pending.push_back({id, now + latency});
        return true;
    }

    unsigned complete(uint64_t now)
    {
        unsigned fills = 0;
        while (!pending.empty() && pending.front().due <= now) {
            if (auto row = find(pending.front().id)) {
                install(*row);
                ++fills;
            }
            pending.pop_front();
        }
        return fills;
    }

    unsigned squash()
    {
        const unsigned n = pending.size();
        pending.clear();
        return n;
    }
};

} // namespace gem5::branch_prediction::btb_pred
#endif
