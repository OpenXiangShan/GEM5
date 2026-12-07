from util.solver.spec import (
    Choice,
    InferTunable,
    Maximize,
    Range,
    SolveSpec,
    Stop,
)


# EStride is the only child when --vp-type=estride, so predictors[0] is it.
_ESTRIDE = "system.cpu[0].valuePred.predictors[0]"


class EStrideConfidenceBayesSearch(SolveSpec):
    # Confidence-dynamics search around the previously searched optimum.
    #
    # The earlier EStride score search found the useful predict gate at
    # thresholdPercent * 2^logMaxConfidence = 192-256, with logMaxConfidence=10
    # and thresholdPercent=0.25 as the pinned winner.  This search keeps the
    # counter width at 10 bits so that the gate and the new misprediction
    # decrement are not confounded by a changing MAXCONFIDENCE, then explores
    # the two remaining confidence knobs:
    #
    #   - thresholdPercent: prediction gate in [128, 512] counter units
    #   - confidenceDecrement: absolute decrement on a stride misprediction,
    #     from 1/128 of MAXCONFIDENCE up to a full reset (1024)
    #
    # SafeStride is disabled for the whole run.  idealkmhv3.py also sets
    # enableSafeStride=False, so the config-default baseline and every
    # candidate share the same global gate state.
    config_path = "configs/example/idealkmhv3.py"
    benchmark_type = "spec06-rva23-novec-gcc16-0.3c"
    specific_benchmarks = ""
    extra_args = "--enable-vp --vp-type=estride"
    solver_name = "bayes"
    summary_top_n = 16

    # Pinned: the search is about per-entry confidence, not the global gate.
    enableSafeStride = InferTunable(
        target=f"{_ESTRIDE}.enableSafeStride",
        domain=Choice([False]),
    )

    # Pinned: keep the gate arithmetic interpretable.  With 10 bits,
    # thresholdPercent=0.25 gives the previously best gate of 256.
    logMaxConfidence = InferTunable(
        target=f"{_ESTRIDE}.logMaxConfidence",
        domain=Choice([10]),
    )

    # 0.125 * 1024 = 128, 0.5 * 1024 = 512.  The previous search showed the
    # best bucket at 256 and a close second at 128.
    thresholdPercent = InferTunable(
        target=f"{_ESTRIDE}.thresholdPercent",
        domain=Range(0.125, 0.5, step=0.0625),
    )

    # Legacy policy at logMaxConfidence=10 is 1 << ((10 + 1) / 2) = 32.
    # Values below 32 recover faster after a misprediction; values above 32
    # are more conservative.  1024 makes any misprediction reset confidence
    # and useful to zero.
    confidenceDecrement = InferTunable(
        target=f"{_ESTRIDE}.confidenceDecrement",
        domain=Choice([8, 16, 32, 64, 128, 256, 512, 1024]),
    )

    objective = Maximize.score_txt("Estimated Int score per GHz")

    # 4 candidates are evaluated concurrently (max_parallel_trials=4), with
    # 16 workloads per trial.  32 trials match the proven EStride Bayes run
    # budget and give the GP 24 model-guided points after the initial design
    # and the config-default baseline.
    stop = Stop(max_trials=32, no_improve_trials=12, timeout_hours=30)
