"""Group PC observations from several ranks of the same workload."""

import csv
import sys
from collections import Counter, defaultdict
from pathlib import Path

groups = defaultdict(list)
counts = defaultdict(Counter)
for path in map(Path, sys.argv[1:]):
    with (path / "PC.csv").open(encoding="utf-8-sig") as f:
        for r in csv.DictReader(f):
            key = tuple(r[k] for k in ("SPEC", "输入", "PC"))
            n = int(r["提交次数"])
            groups[key].append((r["主特征"], n, r["覆盖分类"], r["切片"]))
            for g in (key[0], "ALL"):
                for kind in ["主特征", "覆盖分类"]:
                    counts[g, kind][r[kind]] += n
rows = []
for key, obs in groups.items():
    hot = [t for t in obs if t[1] >= 128]
    labels = Counter(t[0] for t in hot)
    name = (
        "样本少" if not hot else ("跨片变化" if len(labels) > 1 else hot[0][0])
    )
    rows.append(
        [
            *key,
            sum(o[1] for o in obs),
            len(hot),
            name,
            "|".join(o[0] for o in obs),
            "|".join(o[2] for o in obs),
            "|".join(o[3] for o in obs),
        ]
    )
out = Path(sys.argv[1]).parent
with (out / "跨切片PC.csv").open("w", encoding="utf-8-sig") as f:
    w = csv.writer(f)
    w.writerow(
        [
            "SPEC",
            "输入",
            "PC",
            "总提交",
            "样本充足片数",
            "特征一致性",
            "各片主特征",
            "各片覆盖分类",
            "对应切片",
        ]
    )
    w.writerows(sorted(rows, key=lambda r: -r[3]))
with (out / "三组汇总.csv").open("w", encoding="utf-8-sig") as f:
    w = csv.writer(f)
    w.writerow(["SPEC", "维度", "类别", "提交次数", "动态占比%"])
    for (group, kind), c in sorted(counts.items()):
        for k, v in c.most_common():
            w.writerow(
                [group, kind, k, v, round(100 * v / sum(c.values()), 4)]
            )
print(
    len(rows),
    sum(r[3] for r in rows),
    sum(r[4] >= 2 for r in rows),
    sum(r[5] == "跨片变化" for r in rows),
)
