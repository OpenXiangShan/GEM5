"""Compare matched checkpoint runs. Aggregate by loads and by input."""

from pathlib import Path
import csv, re, sys, statistics
from collections import Counter, defaultdict

old, new = map(Path, sys.argv[1:3])


def stats(folder):
    raw = (folder / "stats.txt").read_text().split("Begin Simulation Statistics")[-1]
    r = {
        k.split(".")[-1]: int(v)
        for k, v in re.findall(
            r"^(simInsts|system.cpu.numCycles|system.cpu.valuePred.(?:"
            r"VPsupported|VPpredicted|VPcorrected|predictors.pathIssued|"
            r"predictors.pathCorrect)|system.cpu.commit.squashDueToValuePrediction)\s+(\d+)",
            raw,
            re.M,
        )
    }
    assert len(r) == 8 and abs(r["simInsts"] - 2000000) < 100, folder
    return Counter(r)


def pct(a, b):
    return round(a * 100 / b, 6) if b else ""


def row(s, a, b, speeds):
    return [
        s,
        len(speeds),
        a["VPsupported"],
        pct(a["VPpredicted"], a["VPsupported"]),
        pct(b["VPpredicted"], b["VPsupported"]),
        pct(a["VPcorrected"], a["VPpredicted"]),
        pct(b["VPcorrected"], b["VPpredicted"]),
        b["pathIssued"],
        b["pathIssued"] - b["pathCorrect"],
        pct(b["pathCorrect"], b["pathIssued"]),
        b["squashDueToValuePrediction"] - a["squashDueToValuePrediction"],
        round(100 * (statistics.geometric_mean(speeds) - 1), 5),
    ]


assert (old / "inputs.csv").read_bytes() == (new / "inputs.csv").read_bytes()
detail = []
totals = defaultdict(lambda: (Counter(), Counter(), []))
for suite, name, *rest in csv.reader((old / "inputs.csv").open()):
    tag = suite + "-" + name
    if not (new / tag / "done").exists() or not (old / tag / "done").exists():
        assert len(sys.argv) > 3, tag
        continue
    a, b = stats(old / tag), stats(new / tag)
    assert not a["pathIssued"] and b["pathCorrect"] <= b["pathIssued"]
    rate = a["numCycles"] / b["numCycles"]
    detail.append(row(tag, a, b, [rate]))
    for k in (suite, "ALL"):
        x, y, s = totals[k]
        x.update(a)
        y.update(b)
        s.append(rate)
with (new / "对照.csv").open("w", encoding="utf-8-sig") as f:
    w = csv.writer(f)
    w.writerow(
        [
            "SPEC或输入",
            "样本数",
            "基线load",
            "现有覆盖%",
            "新覆盖%",
            "现有准确率%",
            "新准确率%",
            "路径预测",
            "路径错误",
            "路径准确率%",
            "VP冲刷增量",
            "等权周期加速%",
        ]
    )
    for k in sorted(totals):
        result = row(k, *totals[k])
        print(result)
        w.writerow(result)
    w.writerows(sorted(detail, key=lambda r: -r[7]))
