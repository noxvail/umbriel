"""Summarize accepted trials. Null means unavailable.

Diag uses monotonic elapsed time for rates and the latest 4096 intervals for
commit and output tails. Late counters span both output snapshots. Independent
feedback uses the monotonic interval bracketing diag start and stop. Delay runs
from client commit to presentation, excluding input and panel response.
"""

import argparse
import json
from pathlib import Path
import statistics


def percentiles(ns):
    values = sorted(ns)
    if not values:
        return None
    ranks = {"p50": 500, "p95": 950, "p99": 990}
    if len(values) >= 10000:
        ranks["p99.9"] = 999
    return {name: values[(len(values) * rank - 1) // 1000] / 1e6 for name, rank in ranks.items()}


def feedback(lines, start, end):
    """CLOCK_MONOTONIC. Count only commits and presentations inside the diag IPC bracket."""
    delays, presents, flags = [], set(), set()
    discarded = 0
    for line in lines:
        if not line.startswith(b"feedback "):
            continue
        fields = line.split()[1:]
        if len(fields) != 4 or not all(field.isdigit() for field in fields):
            raise ValueError("malformed feedback")
        commit, presented, _, kind = map(int, fields)
        if not start <= commit <= end or presented > end:
            continue
        if not presented:
            discarded += 1
            continue
        if presented < commit:
            raise ValueError("presentation precedes commit")
        delays.append(presented - commit)
        presents.add(presented)
        flags.add(kind)
    ordered = sorted(presents)
    if len(ordered) < 2:
        raise ValueError("insufficient independent feedback")
    gaps = [b - a for a, b in zip(ordered, ordered[1:])]
    return dict(feedback_presented=len(delays), feedback_discarded=discarded,
                feedback_flags=sorted(flags), distinct_presentations=len(ordered),
                distinct_fps=len(ordered) * 1e9 / (end - start),
                commit_to_presentation_ms=percentiles(delays),
                distinct_intervals=len(gaps), distinct_interval_ms=percentiles(gaps))


def summarize(sample):
    report = sample["diag"]
    out = report["output"]
    window = report["window"]
    buffers = (window["subsurfaces"] or [window])[0]["buffers"]
    flips = out["presentations"]
    elapsed = report["elapsed_ms"] / 1000
    cost = sample["cost"]
    before, after = (sample[key]["output"].get("late_composition") for key in ("before", "after"))
    late = None
    if before and after and after["budget_ms"]:
        keys = ("delayed", "late_starts", "misses", "fallbacks", "bypasses", "composition_ns")
        late = {key: after[key] - before[key] for key in keys}
        if min(late.values()) < 0:
            raise ValueError("late composition counters reset")
    return dict(
        seconds=elapsed, buffer_commits=buffers["events"], commits_per_s=buffers["events"] / elapsed,
        buffer_interval_ms=buffers["interval_ms"], buffer_intervals=buffers["samples"],
        presentations=flips["events"], presentations_per_s=flips["events"] / elapsed,
        presentation_interval_ms=flips["interval_ms"], presentation_intervals=flips["samples"],
        discarded=out["discarded"], hardware_cursor_presents=out["hardware_cursor_presents"],
        software_cursor_presents=out["software_cursor_presents"], late=late,
        compositor_cpu_s=cost["compositor_cpu_s"],
        gpu_busy_percent=statistics.mean(cost["gpu_busy_percent"]) if cost["gpu_busy_percent"] else None,
        gpu_power_w=statistics.mean(cost["gpu_power_uw"]) / 1e6 if cost["gpu_power_uw"] else None,
        distinct_fps=None, real_fps=None, generated_fps=None, commit_to_presentation_ms=None,
        repeats=None, cursor_only_flips=None, fifo_requests=None, timing_requests=None,
    )


def group(paths):
    groups = {}
    for path in paths:
        sample = json.loads(path.read_text())
        condition = {**sample["plan"], "kernel": sample["kernel"], "pci": sample["pci"],
                     "exe": sample["exe"], "libraries": sample["libraries"]}
        condition.pop("results")
        key = json.dumps(condition, sort_keys=True)
        run = summarize(sample)
        if condition["app_id"] == "rolling-feedback":
            with path.with_name("client.log").open("rb") as stream:
                run.update(feedback(stream, sample["start_ns"], sample["end_ns"]))
        groups.setdefault(key, {})[str(path.resolve())] = run
    for key, runs in groups.items():
        variation = {}
        for field in ("commits_per_s", "presentations_per_s", "compositor_cpu_s", "distinct_fps",
                      "commit_to_presentation_ms.p50", "commit_to_presentation_ms.p95",
                      "commit_to_presentation_ms.p99", "distinct_interval_ms.p99"):
            name, _, rank = field.partition(".")
            values = [run[name][rank] if rank else run[name] for run in runs.values() if run.get(name) is not None]
            if not values:
                continue
            variation[field] = dict(min=min(values), max=max(values),
                                    stdev=statistics.stdev(values) if len(values) > 1 else None)
        yield dict(condition=json.loads(key), runs=runs, count=len(runs), variation=variation)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("samples", type=Path, nargs="+")
    print(json.dumps(list(group(parser.parse_args().samples)), indent=2))
