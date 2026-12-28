"""Print the single-core SPEC IPC report for PR Quick Check."""

import json
import math
import re
import sys
from pathlib import Path
from statistics import geometric_mean


def read_sample(archive, slices):
    if set((archive / "passed.lst").read_text().splitlines()) != set(slices):
        raise ValueError(f"Incomplete SPEC slice set in {archive}")
    metadata = dict(
        line.split(": ", 1)
        for line in (archive / "metadata.txt").read_text().splitlines()
    )
    values = []
    for name in slices:
        stats = (archive / "spec_all" / name / "m5out/stats.txt").read_text()
        # run_perf_ci has verified the final dump is complete.
        measured = stats.split("Begin Simulation Statistics")[-1]
        insts = int(re.search(r"^simInsts\s+(\d+)", measured, re.M)[1])
        ipc = float(re.search(r"^system\.cpu\.ipc\s+(\S+)", measured, re.M)[1])
        # The instruction stop can overshoot by one commit group.
        if abs(insts - 4_000_000) > 32 or not math.isfinite(ipc) or ipc <= 0:
            raise ValueError(
                f"Invalid measurement for {name}: {insts} instructions, IPC {ipc}"
            )
        values.append(ipc)
    return metadata, values


def ipc_chart(rows):
    """Render rows sorted by relative IPC change, lowest first."""
    # One checkpoint per benchmark prefix. Keep the table in the same order.
    labels = [name.partition("_")[0] for name, _, _ in rows]
    # Remove floating-point noise at exactly ±1% before counting outliers.
    changes = [
        round((after / before - 1) * 100, 10) for _, before, after in rows
    ]
    below = sum(value < -1 for value in changes)
    above = sum(value > 1 for value in changes)
    count = len(rows)
    within = count - below - above
    summary = (
        f"**{below}** below −1% · **{within}** within ±1% · "
        f"**{above}** above +1%"
    )

    low = min(-2, math.floor(min(changes)))
    high = max(2, math.ceil(max(changes)))
    # Mermaid draws bars from the axis minimum. Overlay the zero series
    # and a background-colored mask so both gains and losses start at zero.
    gains = [max(0, round(value, 4)) for value in changes]
    losses = [min(0, round(value, 4)) for value in changes]
    zeros = [0] * count
    return f"""{summary}

```mermaid
---
config:
  theme: base
  xyChart:
    width: 970
    height: 395
    xAxis:
      labelRotation: -58
      labelFontSize: 16
      showTick: false
      showAxisLine: false
    yAxis:
      labelFontSize: 15
      showTick: false
      showAxisLine: false
  themeVariables:
    xyChart:
      backgroundColor: "#ffffff"
      xAxisLabelColor: "#334155"
      yAxisLabelColor: "#64748b"
      yAxisTitleColor: "#475569"
      plotColorPalette: "#0d9488,#e47736,#ffffff,#dc2626,#dc2626,#64748b"
  themeCSS: |
    .plot rect {{
      shape-rendering: crispEdges;
      transform-box: fill-box;
      transform-origin: center;
      transform: scaleX(0.83);
    }}
    .bar-plot-0 rect:nth-child(-n+{count - above}) {{ fill: #85cfc7; }}
    .bar-plot-1 rect:nth-child(n+{below + 1}) {{ fill: #f6bc98; }}
    .line-plot-3 path, .line-plot-4 path {{
      stroke-dasharray: 6 5;
      stroke-width: 1.6;
    }}
---
xychart-beta
  x-axis {json.dumps(labels, ensure_ascii=False)}
  y-axis "IPC change (%)" {low} --> {high}
  bar {gains}
  bar {zeros}
  bar {losses}
  line {[1] * count}
  line {[-1] * count}
  line {zeros}
```
"""


if __name__ == "__main__":
    listing = Path("spec06.lst").read_text().splitlines()
    slices = [row.split()[0] for row in listing]
    if not slices:
        raise ValueError("No SPEC slices to report")
    pr, current = read_sample(Path(sys.argv[-1]), slices)
    current_mean = geometric_mean(current)
    details = "<details>\n<summary>IPC by slice</summary>\n"
    if len(sys.argv) == 2:
        print(f"### SPEC06 IPC\n\nTested `{pr['commit'][:12]}`\n")
        print(f"**Geometric mean IPC** {current_mean:.6f}\n")
        print(details)
        print("| Slice | IPC |\n| --- | ---: |")
        for name, ipc in zip(slices, current):
            print(f"| {name} | {ipc:.6f} |")
        print(f"| Geometric mean | {current_mean:.6f} |\n\n</details>")
        sys.exit(0)
    base, baseline = read_sample(Path(sys.argv[1]), slices)
    for key in ("checkpoint_root", "config_path"):
        if pr[key] != base[key]:
            raise ValueError(f"Different {key} for PR and base")
    base_mean = geometric_mean(baseline)
    mean_change = current_mean / base_mean - 1
    print(f"### SPEC06 IPC · {mean_change:+.2%} geometric mean\n")
    header = [
        f"Base `{base['commit'][:12]}` → tested merge `{pr['commit'][:12]}`"
    ]
    for key, label in (
        ("ref_so", "NEMU reference"),
        ("extra_args", "Simulation arguments"),
    ):
        if pr[key] != base[key]:
            header.append(f"**{label} changed**")
            details += (
                f"\n{label} changed and may affect IPC.\n\n"
                f"Base `{base[key]}` → PR `{pr[key]}`\n"
            )
    print(" · ".join(header), end="\n\n")

    rows = sorted(
        zip(slices, baseline, current), key=lambda row: row[2] / row[1]
    )
    print(ipc_chart(rows))
    print(details)
    print(
        "| Slice | Base IPC | PR IPC | Change |\n| --- | ---: | ---: | ---: |"
    )
    rows.append(("Geometric mean", base_mean, current_mean))
    for name, before, after in rows:
        print(
            f"| {name} | {before:.6f} | {after:.6f} | {after / before - 1:+.2%} |"
        )
    print("\n</details>")
