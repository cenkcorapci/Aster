"""Aggregation helpers."""

import math
import statistics


def percentile(values, p):
    if not values:
        return None
    s = sorted(values)
    x = (len(s) - 1) * p / 100
    lo, hi = math.floor(x), math.ceil(x)
    return s[lo] + (s[hi] - s[lo]) * (x - lo)


def spread(values):
    """Median and range over independent runs."""
    return {
        "median": statistics.median(values),
        "min": min(values),
        "max": max(values),
        "runs": len(values),
    }


def per_core(qps, cores):
    return qps / cores


def vectors_per_gib(vectors, memory_bytes):
    return vectors / (memory_bytes / 2**30)


def disk_bytes_per_vector(disk_bytes, vectors):
    return disk_bytes / vectors


def cost_per_million_queries(monthly_cost, qps, utilization):
    """Monthly cost over the queries served at an assumed utilization."""
    return monthly_cost * 1e6 / (qps * utilization * 30 * 86400)
