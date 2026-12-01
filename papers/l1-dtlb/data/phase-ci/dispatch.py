"""Prepare, submit and verify the common-warmup DTLB phase matrix."""

import argparse
from collections import Counter
from datetime import datetime, timezone
import fcntl
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
from urllib.parse import quote

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[3]
sys.path.insert(0, str(REPO_ROOT))
from util.xs_scripts.ci.benchmarks import resolve_benchmark, workloads

REPO = "OpenXiangShan/GEM5"
WORKFLOW = "manual-perf.yml"
PREFIX = "DTLB-PHASE-v1 "
PROFILE17 = Path("/nfs/home/share/checkpoints_profiles/spec17_rate_gcc16_rva23_novec_260904")
POINTS = {
    "06": ("perlbench_diffmail_2097", "milc_13081"),
    "17": ("502.gcc_rate_refrate_03_ref32.opts-O5_4152", "526.blender_rate_refrate_4517"),
}
SELECTORS = {"06": ",".join(POINTS["06"]), "17": "opts-O5_4152,blender_rate_refrate_4517"}
WEIGHT_SHA = {
    "06": "1e8e850e94dba6f7903c0e28c3ff365b54b380221dc4deaf63e7d72f3596f5b7",
    "17": "dd60dc49692fffbfbd6169f6e28fd404c62f000f1726a2c5e91b0106a44deedc",
}


def require(ok, msg):
    if not ok:
        raise ValueError(msg)


def plan(sha):
    require(bool(re.fullmatch(r"[0-9a-f]{40}", sha)), "Pass a full commit SHA")
    result = {}
    for suite, points in POINTS.items():
        selector = SELECTORS[suite]
        dataset = dict(benchmark_type="spec06-rva23-novec-gcc16-0.3c") if suite == "06" else dict(
            benchmark_type="custom-spec17", checkpoint_path=str(PROFILE17),
            json_path=str(PROFILE17 / "json/checkpoints_cov0.3.json"))
        profile = resolve_benchmark(dataset["benchmark_type"], dataset.get("checkpoint_path", ""),
                                    dataset.get("json_path", ""))
        require(hashlib.sha256(profile.weights.read_bytes()).hexdigest() == WEIGHT_SHA[suite],
                f"Weight file changed for SPEC{suite}")
        selected = list(workloads(profile, selector))
        require(len(selected) == len(points) and {w.name for w in selected} == set(points),
                f"CI selector mismatch for SPEC{suite}: {[w.name for w in selected]}")
        for warm, roi, repeat in (("off", "off", 1), ("off", "always", 1), ("always", "off", 1),
                                  ("always", "always", 1), ("off", "off", 2)):
            key = f"{suite}-W{int(warm == 'always')}R{int(roi == 'always')}-{repeat}"
            flags = ["--warmup-insts-no-switch=20000000", "--maxinsts=40000000",
                     "--disable-l1-direct-compression", "--l1-load-tlb-size=48", "--l1-store-tlb-size=32",
                     f"--l1-store-to-load-refill={warm}", f"--l1-store-to-load-roi-refill={roi}",
                     "--l1-store-to-load-source=l2", "--l1-store-to-load-timing=limited"]
            result[key] = dict(note=PREFIX+key, configuration="kmhv3.py", branch=sha,
                               specific_benchmarks=selector, extra_args=" ".join(flags), **dataset)
    return result


def title(inputs):
    suite = inputs["benchmark_type"]
    if "checkpoint_path" in inputs:
        suite += f" [{inputs['checkpoint_path']}]"
    suite += f" ({inputs['specific_benchmarks']})"
    return " - ".join((inputs["note"], inputs["configuration"], suite, inputs["branch"],
                       inputs["extra_args"] + " [local]"))


def gh(*args, stdin=None):
    result = subprocess.run(["gh", *args], input=stdin, capture_output=True, text=True, timeout=70)
    if result.returncode:
        raise RuntimeError(result.stderr.strip() or "GitHub CLI returned a failure")
    return result.stdout


def get(endpoint, *args):
    return json.loads(gh("api", "--method", "GET", f"repos/{REPO}/{endpoint}", *args))


def remote(ref):
    page = 1
    while True:
        data = get(f"actions/workflows/{WORKFLOW}/runs", "-f", "branch=" + ref, "-f", "event=workflow_dispatch",
                   "-f", "created=>=2026-12-01", "-F", "per_page=100", "-F", f"page={page}")
        yield from data["workflow_runs"]
        if 100 * page >= data["total_count"]:
            return
        page += 1


def reconcile(state, ref, sha, cells, rows):
    seen = set()
    ids = set()
    for row in rows:
        name = row["display_title"]
        if not name.startswith(PREFIX):
            continue
        key = name.split(" - ", 1)[0][len(PREFIX):]
        require(key in cells and name == title(cells[key]), f"Unexpected phase workflow inputs: {name}")
        require((row["event"], row["path"], row["head_branch"], row["head_sha"]) ==
                ("workflow_dispatch", ".github/workflows/" + WORKFLOW, ref, sha), f"Wrong workflow ref: {key}")
        require(key not in seen and row["id"] not in ids, f"Duplicate dispatch: {key}")
        seen.add(key)
        ids.add(row["id"])
        old = state.get(key, {})
        require(old.get("id", row["id"]) == row["id"], f"Run ID changed for {key}")
        state[key] = {k: row[k] for k in ("id", "run_number", "head_sha", "head_branch", "display_title",
                                          "html_url", "status", "conclusion", "created_at")}
    require(all(k in seen or r["status"] in ("reserved", "acknowledged") for k,r in state.items()),
            "Previously verified runs missing from GitHub response")
    return seen


def save(path, payload):
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(payload, indent=2) + "\n")
    tmp.replace(path)


def dispatch(key, inputs, ref, ledger, path):
    runs = ledger["runs"]
    runs[key] = dict(status="reserved", attempted=datetime.now(timezone.utc).isoformat())
    save(path, ledger)
    try:
        # Direct POST avoids a preliminary lookup per cell. A lost POST response
        # remains reserved until the matching run becomes visible on GitHub.
        raw = gh("api", "--method", "POST", f"repos/{REPO}/actions/workflows/{WORKFLOW}/dispatches",
                 "--input", "-", stdin=json.dumps({"ref": ref, "inputs": inputs}))
    except (RuntimeError, subprocess.TimeoutExpired) as error:
        msg = str(error)
        # A TLS handshake or a dial error precedes the HTTP request. Timeouts
        # waiting for a response, resets, EOF etc. may follow a completed POST.
        if "net/http: TLS handshake timeout" in msg or "dial tcp" in msg:
            del runs[key]
            save(path, ledger)
            print(f"{key}: could not connect; eligible for another pass", file=sys.stderr, flush=True)
        else:
            print(f"{key}: no dispatch receipt yet: {error}", file=sys.stderr, flush=True)
        return
    runs[key]["status"] = "acknowledged"
    if raw.strip():
        response = json.loads(raw)
        if "workflow_run_id" in response:
            runs[key]["id"] = response["workflow_run_id"]
    save(path, ledger)
    print(f"{key}: dispatch acknowledged", flush=True)


def write_index(path, ref, sha, cells, rows):
    lines = ["# DTLB 预热与计量阶段开关实验", "",
             f"GitHub 核验于 {datetime.now(timezone.utc).isoformat(timespec='seconds')}，分支 `{ref}`，提交 `{sha}`。",
             "", "W 表示预热阶段，R 表示计量阶段。1 表示允许仅来自 L2 的额外回填，0 表示关闭。每组两个切片。",
             "", "| 套件 / 策略 / 重复 | GitHub run | Run ID | 状态 | 结论 |", "|---|---|---|---|---|"]
    for k in cells:
        r = rows[k]
        lines.append(f"| {k} | [#{r['run_number']}]({r['html_url']}) | {r['id']} | "
                     f"{r['status']} | {r['conclusion'] or '—'} |")
    path.write_text("\n".join(lines) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ref", required=True)
    parser.add_argument("--sha", required=True)
    parser.add_argument("--state-dir", type=Path, default=HERE)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--submit", action="store_true")
    mode.add_argument("--verify", action="store_true")
    args = parser.parse_args()
    cells = plan(args.sha)
    if not (args.submit or args.verify):
        print(json.dumps(cells, indent=2))
        return 0
    require(get("git/ref/heads/" + quote(args.ref, safe="/"))["object"]["sha"] == args.sha,
            "Remote branch head differs from the test commit")
    args.state_dir.mkdir(exist_ok=True, parents=True)
    path = args.state_dir / "runs.json"
    expected = dict(repo=REPO, workflow=WORKFLOW, ref=args.ref, sha=args.sha, inputs=cells)
    with (args.state_dir / "dispatch.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        ledger = json.loads(path.read_text()) if path.exists() else dict(**expected, runs={})
        require(all(ledger.get(k)==v for k,v in expected.items()), "Local ledger belongs to a different matrix")
        runs = ledger["runs"]
        require(runs.keys() <= cells.keys(), "Unexpected cells in ledger")
        seen = reconcile(runs, args.ref, args.sha, cells, remote(args.ref))
        save(path, ledger)
        missing = [k for k in cells if k not in runs]
        if args.submit and missing:
            for k in missing:
                dispatch(k, cells[k], args.ref, ledger, path)
            seen = reconcile(runs, args.ref, args.sha, cells, remote(args.ref))
            save(path, ledger)
        print(f"{len(seen)}/{len(cells)} runs independently verified: " +
              str(dict(Counter(runs[k]['status'] for k in seen))))
        if seen == cells.keys():
            write_index(args.state_dir / "run-index-zh.md", args.ref, args.sha, cells, runs)
            return 0
        print("Waiting for GitHub run IDs:", sorted(cells.keys()-seen))
        return 2


if __name__ == "__main__":
    sys.exit(main())
