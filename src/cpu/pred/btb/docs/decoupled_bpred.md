# DecoupledBPUWithBTB

`DecoupledBPUWithBTB` produces staged branch predictions, accounts for override
bubbles, and enqueues FetchTargets for instruction fetch.

## Data Model

| Type | Responsibility |
|---|---|
| `BranchInfo` | Shared classification, PC, destination and instruction size |
| `BTBEntry` | Component storage, including counter, tag and validity |
| `BranchPrediction` | Candidate direction, final target, base direction/strength and source |
| `FullBTBPrediction` | One stage's ordered candidates and TAGE information for MGSC |
| `BranchOutcome` | Actual execution facts, reusing the common branch description |
| `FetchTarget` | Prediction/history snapshots, component metadata and execution facts |

`FullBTBPrediction::btbEntries` contains `BranchPrediction` objects ordered by PC.
The storage, prediction and execution records each contain a `BranchInfo branch`
value; they do not inherit fields or comparison operators. `branch.pc` comparisons
are explicit at identity lookups. Each candidate carries `taken` and a single
`branch.target`. BTB lookup initializes the target; ITTAGE or RAS refines it in
place. ITTAGE falls back to its input
candidate target on a miss. S3 fast-training of uBTB, AheadBTB and PairTAGE
consumes the final candidate target, matching RTL fastTrain. Component-local
BTB storage and prediction metadata retain their own snapshots.

Candidates retain the not-taken conditional prefix up to the first taken branch.
Direction history consumes that prefix; the selected next PC and path history
use the final predicted target. The saved base direction is independent of later
TAGE/MGSC overrides. Components retain native storage snapshots and provider
metadata for training; a candidate does not carry a BTB counter or tag.

## Stage Composition

`requestNewPrediction(tid)` clears stage results, assigns their thread
and block PC, and calls the enabled components' `putPCHistory()` in this order:

```text
uBTB -> aBTB -> MicroTAGE -> PairTAGE -> MBTB -> TAGE -> RAS -> ITTAGE -> MGSC
```

Components still fill stages from their configured `numDelay` onward. TAGE,
MicroTAGE and MGSC update candidate directions; RAS and ITTAGE update final
targets. Each stage retains its own candidate set, and repeated-PC metadata
retains the existing later-stage overwrite order. This data-model refactor does
not introduce a new pipeline or move composition into a new top-level API.

PairTAGE keeps its private storage, First/Second phase machine, prediction and
training live entries, confidence and squash behavior. Its output adapter clears
older candidates on a hit: a taken block emits one candidate, while a fallthrough
block leaves the vector empty. A miss preserves earlier predictions.

`generateFinalPredAndCreateBubbles()` selects the latest valid prediction,
including fallthrough. The earliest matching stage determines `predSource`.
The first valid stage sets the active prediction and the initial delay.
Each redirect replaces both, setting the delay to the redirecting stage's
zero-based index. Invalid stages keep their slots but cannot redirect.

Intermediate stages compare taken status and, for taken branches, control
PC and branch type (including the RAS action). A target difference alone
leaves the active prediction intact. The last valid stage compares direction,
control PC and target against the active prediction using `match()`. This
models Kunminghu v3 S2 and S3 when RAS and ITTAGE provide late targets.

For example, a stale intermediate MBTB target between identical uRAS and
RAS predictions costs zero bubbles. If only the final target differs from
the active target, the delay is two bubbles in a three-stage pipeline.
A fallthrough → taken → fallthrough sequence also costs two bubbles and
counts as a revert. With four stages, fallthrough → taken → fallthrough
→ fallthrough still costs two bubbles.

`overrideRevertCount` counts a prediction once if its last redirect restores
an earlier active prediction. An ignored intermediate target that happens
to match the final target does not qualify. `overrideBubbleNum` counts
bubbles actually consumed, which can be fewer if a squash clears pending
bubbles. `overrideCount` and `commitOverrideBubbleNum` retain their
source-based definitions.

`processNewPrediction()` waits for the thread's override bubbles and FTQ
space before enqueuing a FetchTarget and updating speculative histories.
The optional PairTAGE second block still uses the original source check.

## Training and Recovery

FetchTargets retain component metadata through `getPredictionMeta(tid)`.
`PredictionUpdateContext` and `PreparedUpdate` combine the saved prediction state
with execution outcomes for the existing resolve/commit update paths.
`HistoryRecoveryContext` supplies the snapshot used during squash recovery.

PairTAGE concurrent SMT prediction remains unsupported; enabling it with more
than one predicting thread per cycle is rejected. Production uRAS is not part of
this BPU's enabled component list; the `uras.test` target tests a mock stack.
