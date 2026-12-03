"""Reproduce the options already validated on each zeusmp checkpoint."""

from pathlib import Path
import re


SQRT_TIMING = {
    "sqrtNormalGap": 15,
    "sqrtEarlyGap": 4,
    "sqrtNormalLatency": 14,
    "sqrtEarlyLatency": 3,
}
PTW_OFF = {"263", "3044", "65779", "66319"}
MUL_ROUTE = {"47363", "66319"}
DIV_MINMAX = {"47363"}
L2_FOLLOWUP = {"27787", "60369", "60982"}
L2_BANKS_ONLY = {"3044", "65779", "66319"}
DIV_FMUL = {"60369", "60982"}
DIV_FMA = {"47363"}
PTW_DEMAND_FIRST = {"14603", "3372"}


def select_zeusmp_checkpoint(checkpoint):
    if not checkpoint:
        raise ValueError("zeusmp validation requires a checkpoint")
    path = Path(checkpoint)
    point = path.parent.name
    if (
        path.parent.parent.name != "zeusmp"
        or not re.fullmatch(r"[0-9]+", point)
        or not re.fullmatch(r"_" + point + r"_[0-9.]+_memory_\.zstd", path.name)
    ):
        raise ValueError(f"not a zeusmp SPEC06 checkpoint: {path}")
    return point
