// Stream a single checkpoint in program order. Only retired observations
// visible at Fetch can train the online predictors.
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <unordered_map>
#include <vector>

using U = unsigned long long;
using namespace std;
constexpr int K = 18;
constexpr int T[] = {32, 128, 512, 1024, 2048, 4096};
struct Count
{
    int n = 0, bad = 0;
    void add(bool ok)
    {
        ++n;
        bad += !ok;
    }
};
struct Stats
{
    int n = 0, same = 0, stride = 0, modal = 0, lag[33]{};
    Count base, extra[K][6], combo[6], constant, assoc;
    unordered_map<U, int> freq;
    vector<U> seq;
};
struct Entry
{
    U key = 0, value = 0;
    unsigned run = 0;
    void train(U k, U v)
    {
        if (!run || key != k || value != v) {
            key = k;
            value = v;
            run = 1;
        } else if (run < 4096)
            ++run;
    }
};
struct Hist
{
    U last = 0, prev = 0, addr = 0, delta = 0;
    unsigned n = 0, arun = 0;
    Entry constant;
};
struct Event
{
    U commit, pc, addr, v, key[K];
};
U
hashKey(U x)
{
    x ^= x >> 23;
    x *= 0x9e3779b97f4a7c15ULL;
    return x ^ (x >> 32);
}
int
main(int argc, char **argv)
{
    assert(argc == 3);
    const int warm = atoi(argv[1]), total = warm + atoi(argv[2]);
    unordered_map<U, Stats> stats;
    unordered_map<U, Hist> hist;
    unordered_map<U, unsigned> ahead;
    deque<Event> q;
    vector<Entry> tables[K];
    for (int k = 0; k < K; k++)
        tables[k].resize(k == 6 ? 65536 : 1024);
    auto lookup = [&](int k, U key) -> Entry & { return tables[k][hashKey(key) % tables[k].size()]; };
    vector<Entry> assoc(1024);
    auto findAssoc = [&](U key, bool train) -> Entry & {
        auto *set = &assoc[2 * (hashKey(key) % 512)];
        for (int j = 0; j < 2; ++j)
            if (set[j].run && set[j].key == key)
                return set[j];
        unsigned victim = set[1].run < set[0].run;
        if (train && set[1 - victim].run > 1)
            --set[1 - victim].run;
        return set[victim];
    };
    vector<Entry> addrTable(2048);
    U path[8]{}, sig[4]{}, prevF = 0, prevC = 0;
    char buf[1024];
    int i = 0;
    while (fgets(buf, sizeof(buf), stdin)) {
        U f, c, pc, a, v, pred;
        unsigned applied;
        if (sscanf(buf, "%llu %llu %llx %llx %llx %u %llx", &f, &c, &pc, &a, &v, &applied, &pred) != 7)
            continue;
        assert(f >= prevF && c >= prevC && c > f);
        prevF = f;
        prevC = c;
        while (!q.empty() && q.front().commit <= f) {
            auto &r = q.front();
            auto &h = hist[r.pc];
            h.constant.train(r.pc, r.v);
            U d = r.addr - h.addr;
            h.arun = h.n && h.delta == d ? h.arun + 1 : 0;
            h.delta = d;
            h.addr = r.addr;
            h.prev = h.last;
            h.last = r.v;
            h.n++;
            auto &ae = addrTable[hashKey(r.key[9]) % addrTable.size()];
            ae.train(r.key[9], r.addr);
            findAssoc(r.key[9], true).train(r.key[9], r.v);
            for (int k = 0; k < K; k++) {
                if (k == 5 && !r.key[k])
                    continue;
                U key = (k == 13 || k == 14) ? r.key[6] : r.key[k];
                lookup(k, key).train(key, r.v);
            }
            --ahead[r.pc];
            q.pop_front();
        }
        auto &h = hist[pc];
        unsigned dist = ++ahead[pc];
        U kpc = hashKey(pc), p = kpc;
        Event r{c, pc, a, v, {kpc}};
        for (int j = 0; j < 8; j++) {
            p = hashKey(p ^ path[j]);
            if (j == 1)
                r.key[1] = p;
            if (j == 7)
                r.key[2] = p;
        }
        r.key[3] = kpc ^ hashKey(h.last + 31 * h.prev);
        r.key[4] = hashKey(kpc ^ hashKey(h.last) ^ hashKey(dist));
        r.key[5] = h.arun >= 3 ? hashKey(kpc ^ (h.addr + dist * h.delta)) : 0;
        r.key[6] = hashKey(kpc ^ a);
        for (int j = 0; j < 4; ++j) {
            r.key[7 + j] = kpc ^ sig[j];
            sig[j] = (sig[j] << (16 >> j)) ^ kpc;
        }
        r.key[11] = kpc ^ hashKey(dist);
        r.key[12] = kpc ^ hashKey(h.last);
        auto &ae = addrTable[hashKey(r.key[9]) % addrTable.size()];
        r.key[13] = ae.run >= 4 && ae.key == r.key[9] ? hashKey(kpc ^ ae.value) : 0;
        r.key[14] = r.key[5];
        r.key[15] = r.key[9] ^ hashKey(dist);
        r.key[16] = r.key[9] ^ hashKey(h.last);
        r.key[17] = r.key[9] ^ hashKey((h.n + dist) % 16);
        for (int j = 7; j > 0; j--)
            path[j] = path[j - 1];
        path[0] = pc;
        q.push_back(r);
        if (i++ < warm)
            continue;
        auto &s = stats[pc];
        auto &seq = s.seq;
        int n = s.n++;
        if (h.constant.run >= 512)
            s.constant.add(h.last == v);
        if (applied)
            s.base.add(pred == v);
        if (n && seq.back() == v)
            ++s.same;
        if (n >= 2 && v != seq.back() && v - seq.back() == seq.back() - seq[n - 2])
            ++s.stride;
        for (int j = 2; j <= min(n, 32); ++j)
            s.lag[j] += v == seq[n - j];
        s.modal = max(s.modal, ++s.freq[v]);
        seq.push_back(v);
        if (applied)
            continue;
        auto &two = findAssoc(r.key[9], false);
        if (two.run >= 2048 && two.key == r.key[9])
            s.assoc.add(two.value == v);
        for (int t = 0; t < 6; t++) {
            Entry *best = nullptr;
            for (int k = 0; k < K; k++) {
                if ((k == 5 || k == 13 || k == 14) && !r.key[k])
                    continue;
                auto &e = lookup(k, r.key[k]);
                if (e.key != r.key[k] || e.run < unsigned(T[t]))
                    continue;
                s.extra[k][t].add(e.value == v);
                if ((k == 1 || k == 2 || k == 3 || k == 4) && (!best || e.run > best->run))
                    best = &e;
            }
            if (best)
                s.combo[t].add(best->value == v);
        }
    }
    assert(i == total);
    printf("pc,n,unique,modal,same,stride,lag,repeat");
    auto head = [](const char *s, int t) { printf(",%s%d,%s%d_bad", s, t, s, t); };
    head("base", 0);
    head("const", 0);
    head("assoc", 2048);
    for (auto name :
         {"pc", "path2", "path8", "context", "distance", "predaddr", "addr", "fold4", "fold8", "fold16", "fold32",
          "phase", "value", "pathaddr", "strideaddr", "pathdist", "pathval", "pathphase", "combo"})
        for (int t : T)
            head(name, t);
    puts("");
    for (auto &[pc, s] : stats) {
        int lag = 2;
        for (int j = 3; j <= min(32, s.n / 2); ++j)
            if (1LL * s.lag[j] * (s.n - lag) > 1LL * s.lag[lag] * (s.n - j))
                lag = j;
        printf("0x%llx,%d,%zu,%d,%d,%d,%d,%d", pc, s.n, s.freq.size(), s.modal, s.same, s.stride, lag, s.lag[lag]);
        auto print = [](Count x) { printf(",%d,%d", x.n, x.bad); };
        print(s.base);
        print(s.constant);
        print(s.assoc);
        for (auto &a : s.extra)
            for (auto b : a)
                print(b);
        for (auto b : s.combo)
            print(b);
        puts("");
    }
}
