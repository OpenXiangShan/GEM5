"""Numeric helpers shared by the static and windowed fairness metrics."""

import math


class FairnessError(ValueError):
    """Raised when an input or required statistic is invalid."""


def percentile(values: list[float], quantile: float) -> float:
    if not values:
        raise FairnessError("percentile requires at least one value")
    ordered = sorted(values)
    rank = (len(ordered) - 1) * quantile
    lower = math.floor(rank)
    upper = math.ceil(rank)
    if lower == upper:
        return ordered[lower]
    fraction = rank - lower
    return ordered[lower] * (1.0 - fraction) + ordered[upper] * fraction
