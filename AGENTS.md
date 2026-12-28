# Repository Guidelines

This file defines the collaboration rules and workflow entry points for this repository.

- For non-trivial behavioral changes, explain the background, assumptions, risks, and validation plan.
- If documentation conflicts, treat the source code as the ground truth, then consult architecture and process docs.

## Planning

For complex or ambiguous tasks, make a concise plan before editing and keep it
updated during the task. Do not create a separate plan file unless explicitly
requested or the work needs to span multiple sessions or contributors.

Before implementing a non-trivial mechanism, identify the behavior to validate
and check whether existing XS-GEM5 settings or code can provide it. Compare
relevant upstream gem5 or XiangShan RTL implementations where applicable.

## Repository Map

Use the directories relevant to the task:

- `src/`: core source code (C++ / Python), especially `arch/riscv/`, `cpu/o3/`, and `cpu/pred/`
- `configs/`: runtime configurations, especially `configs/example/kmhv3.py`
- `tests/`: test entry points
- `util/`: helper scripts and tools
- `docs/`: architecture, design, and other project documentation
  - `docs/design-docs/frontend/`: design-oriented Kunminghu v3 frontend/BPU notes; prefer this directory for design motivation, constraints, and tradeoffs

## Environment Assumptions

This repository is primarily developed on shared Linux servers.

- For full-system, checkpoint, and difftest-related tasks, prefer assuming `GCBV_REF_SO` is available.
- The default CI-style reference path is:
  `GCBV_REF_SO=/nfs/home/share/gem5_ci/ref/normal/riscv64-nemu-interpreter-so`
- Normal single-core GCB checkpoint slices are expected to carry their own restorer.
  Do not require `GCB_RESTORER`; pass `--gcpt-restorer` only when intentionally
  overriding the embedded restorer for legacy checkpoints.
- Whether an external restorer and `AM_HOME` are needed depends on the task:
  - legacy restore override workflows may require checking the relevant restorer variable
  - some frontend micro-tests and bare-metal test flows may require checking `AM_HOME`
- Before running environment-dependent tasks, check the relevant variables instead of assuming local defaults are correct.

## Build, Run, and Test Entry Points

Common entry points:

- Build optimized binary:
  `scons build/RISCV/gem5.opt --gold-linker -j64`
- Build debug binary:
  `scons build/RISCV/gem5.debug --gold-linker -j64 --debug-cycle`
- Run the XiangShan configuration with a normal bin image:
  `./build/RISCV/gem5.opt ./configs/example/kmhv3.py --raw-cpt --generic-rv-cpt=<path>`
- Run the XiangShan configuration with a checkpoint slice (`.zstd` GCPT slice):
  `./build/RISCV/gem5.opt ./configs/example/kmhv3.py --generic-rv-cpt=<path>`
  - do not add `--raw-cpt` for checkpoint slices such as SPEC slice `.zstd` inputs
- SE mode example:
  `./build/RISCV/gem5.opt ./configs/example/se.py -c <binary>`
- Build all unit tests:
  `scons build/RISCV/unittests.opt -j100 --unit-test`

Use [ARCHITECTURE.md](ARCHITECTURE.md) when investigating module boundaries, configuration entry points, or execution flow.

## Style and Naming

- C / C++: follow `.clang-format`
- Python: follow the repository's existing formatting and checking workflow
- Follow the naming conventions of the surrounding module; C++ and Python do not share one universal naming scheme.
- Use English for code comments and commit messages
- Keep changes simple and avoid introducing functionality unrelated to the current task

## Validation Expectations

Complete the requested change and relevant validation, including fixing failures caused by the change. Choose checks that match the affected behavior and risk; the full unit-test build above is an available entry point, not a default requirement for every edit.

Prefer these principles:

- Behavioral changes: provide a minimal reproduction, key logs, statistics, or test results
- Refactors: confirm there is no behavioral regression, and compare key statistics when needed
- Frontend / BPU / timing-related changes: prefer targeted workloads, unit tests, or checkpoint-based regression
- Analysis tasks: clearly distinguish confirmed facts, current hypotheses, and unresolved questions

Once relevant checks pass, broaden or repeat them only for new changes, failures, or unresolved concerns. If validation is blocked, report the gap and remaining risk.

For already-authorized local work, continue through inspection, edits, and affected checks without repeated confirmation. Ask when missing information materially changes the task; continue independent work while it is unresolved.

## Commit messages and pull requests

Write commits, PR titles, and the main PR text in English. Supplementary
diagram labels and walkthroughs may be in Chinese.
Use `type(scope): description` for both titles, e.g. `refactor(bpu): Separate prediction from training`.
Use an imperative verb, prefer an existing gem5 scope (`bpu`, `cpu-o3`, `mem-cache`, `arch-riscv`), and keep commit subjects within 65 characters.

Types: `feat`, `fix`, `perf`, `refactor`, `ci`, `test`, `build`, `docs`, `chore`, `style`.
Use `feat` for new capabilities, `fix` for defects, `perf` for tuning existing policies or parameters, and `refactor` for behavior-preserving restructuring.

Prefer small, independently reviewable PRs. Split unrelated changes and keep
each behavior change with its regression tests. Stack PRs only for genuine
dependencies and document the review order.

Use the default PR template (Motivation, Design, Validation). Carry the agreed rationale from design discussions into the PR so a reviewer can understand the choice from the body alone.
For a consequential decision, explain which requirement, reference, or alternative shaped it and what tradeoff follows. Scale the detail to the change, omit inapplicable sections, and report actual results and untested cases.
For fixes, include the cause and regression check. For refactors, explain why and how you checked behavior.

Authors should address blocking feedback before requesting re-review. For
substantial revisions, summarize what changed, how prior concerns were handled,
and what remains unverified.

Use these labels when applicable. Routine maintenance needs neither.

- `rtl-alignment`: Link the relevant RTL PR, design document, or commit. Explain what gem5 models, simplifies, or still omits.
- `exploration`: Describe the bottleneck, hypothesis, prior work, design, baseline, and measured results. Explain what supports the attribution and what remains uncertain.

## Repository Skills

Reusable agent workflows live under `.agents/skills/`. Agents that support the
Agent Skills format should discover them there. Other agents may read the
matching `SKILL.md` explicitly when a task fits its description. Keep a single
canonical copy under `.agents/skills/`; do not duplicate skills under
tool-specific directories such as `.codex/skills/`.

- Before requesting review, use [pr-self-review](.agents/skills/pr-self-review/SKILL.md)
  to check scope, reuse, correctness, and validation.
- When preparing Design, use [pr-visualize](.agents/skills/pr-visualize/SKILL.md)
  to illustrate timing, ownership, or other behavior that is hard to follow in a diff.
- Authors can use [pr-follow-up](.agents/skills/pr-follow-up/SKILL.md) on demand
  for feedback, PR CI failures, and re-review summaries.
