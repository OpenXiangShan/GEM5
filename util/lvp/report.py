"""Create per-PC reports and weighted dynamic counts from replay output."""

import csv
import sys
from collections import Counter, defaultdict
from pathlib import Path


def pct(a, b):
    return round(100 * a / b, 5) if b else ""


def pattern(r):
    n = r["n"]
    if n < 128:
        return "样本少"
    if r["unique"] == 1:
        return "常量"
    if r["stride"] >= 0.95 * (n - 2):
        return "非零步长"
    if r["repeat"] >= 0.99 * (n - r["lag"]) and r["same"] < 0.95 * (n - 1):
        return "周期"
    if r["modal"] >= 0.95 * n:
        return "主导值"
    if r["same"] >= 0.95 * (n - 1):
        return "分段常量"
    if r["unique"] <= 8:
        return "少量取值"
    if r["unique"] >= 0.95 * n:
        return "高唯一率"
    return "混合"


def outcome(r):
    n = r["n"]
    if n < 128:
        return "样本少"
    if r["base0"] >= n * 0.9 and r["base0_bad"] <= 0.001 * r["base0"]:
        return "已有高覆盖"
    for key, tag in [
        ("assoc2048", "两路路径"),
        ("fold321024", "直接映射路径"),
        ("context128", "值上下文"),
        ("addr128", "地址关联"),
    ]:
        if r[key] >= max(128, 0.05 * n) and r[key + "_bad"] <= 0.001 * r[key]:
            return tag
    if r["base0"]:
        return "已有部分或低精度"
    return "未证实可预测"


def save(p, header, rows):
    with p.open("w", encoding="utf-8-sig") as f:
        w = csv.writer(f)
        w.writerow(header)
        w.writerows(rows)


folder = Path(sys.argv[1])
cohorts = defaultdict(Counter)
pc = []
totals = defaultdict(Counter)
choices = [
    "const0",
    "base0",
    "fold321024",
    "assoc2048",
    "context128",
    "addr128",
    "addr512",
]
fields = [
    "n",
    "base0",
    "base0_bad",
    "fold321024",
    "fold321024_bad",
    "addr128",
    "addr128_bad",
]
for suite, name, pt, weight, source in csv.reader((folder / "inputs.csv").open()):
    file = folder / (suite + "-" + name) / "pc.csv"
    for raw in csv.DictReader(file.open()):
        r = {k: int(v) for k, v in raw.items() if k != "pc"}
        n = r["n"]
        label = pattern(r)
        status = outcome(r)
        pc.append(
            [
                suite,
                name,
                pt,
                raw["pc"],
                n,
                label,
                status,
                r["unique"],
                pct(r["modal"], n),
                pct(r["same"], n - 1),
                pct(r["stride"], max(0, n - 2)),
                r["lag"] if n > 2 else "",
                pct(r["repeat"], max(0, n - r["lag"])),
                *[x for k in choices for x in (r[k], pct(r[k] - r[k + "_bad"], r[k]))],
            ]
        )
        for group in (suite, "ALL"):
            totals[group].update(r)
            for kind, tag in [("特征", label), ("可预测性", status)]:
                c = cohorts[group, kind, tag]
                c["pcs"] += 1
                c.update({k: r[k] for k in fields})
save(
    folder / "PC.csv",
    [
        "SPEC",
        "输入",
        "切片",
        "PC",
        "提交次数",
        "主特征",
        "覆盖分类",
        "不同值数",
        "主导值%",
        "相邻相同%",
        "非零等差%",
        "最佳周期",
        "周期匹配%",
        *[
            x
            for k in [
                "常量",
                "现有",
                "直接映射路径新增",
                "两路路径新增",
                "上下文新增",
                "地址诊断128",
                "地址诊断512",
            ]
            for x in (k + "次数", k + "准确率%")
        ],
    ],
    sorted(pc, key=lambda x: -x[4]),
)
save(
    folder / "分类.csv",
    [
        "SPEC",
        "维度",
        "类别",
        "PC数",
        "提交次数",
        "占比%",
        "现有覆盖%",
        "直接映射路径新增pp",
        "地址诊断128新增pp",
    ],
    [
        [
            g,
            k,
            t,
            c["pcs"],
            c["n"],
            pct(c["n"], totals[g]["n"]),
            pct(c["base0"], c["n"]),
            pct(c["fold321024"], c["n"]),
            pct(c["addr128"], c["n"]),
        ]
        for (g, k, t), c in sorted(cohorts.items())
    ],
)
save(
    folder / "回放.csv",
    ["SPEC", "模型", "总提交", "发出", "错误", "覆盖%", "准确率%"],
    [
        [
            g,
            k,
            c["n"],
            c[k],
            c[k + "_bad"],
            pct(c[k], c["n"]),
            pct(c[k] - c[k + "_bad"], c[k]),
        ]
        for g, c in totals.items()
        for k in c
        if k + "_bad" in c
    ],
)
