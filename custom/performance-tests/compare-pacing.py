"""Compare matched frame-time samples against a reference. Offline only.

Usage: python compare-pacing.py reference.json candidate.json [--output comparison.json]
Each file has a nonempty "profile" identifier and "scenes" object. Each scene
has "blocks_ms" (lists of contiguous frame durations per motion phase), and
"timings_ms" (named loading times, freezes or movement pauses, lower is better).
Supply separate scenes for stationary, walk, run, turn and continuous travel.
A gap, camera switch or menu ends a block. Do not remove long frames from
frame-time, freeze or FPS measurements. Keep presentation timing separate.
"""
import argparse
import json
import math
import statistics
from pathlib import Path


def require(condition, message):
    if not condition:
        raise ValueError(message)


def quantile(xs, q):
    return sorted(xs)[math.ceil(q * len(xs)) - 1]


def measure(scene):
    blocks = scene["blocks_ms"]
    require(blocks and all(len(b) >= 21 for b in blocks), "insufficient continuous frames")
    times = [t for block in blocks for t in block]
    require(all(math.isfinite(t) and t > 0 for t in times), "invalid duration")
    changes = [abs(a - b) for x in blocks for a, b in zip(x, x[1:])]
    valid = spikes = bursts = short = 0
    for x in blocks:
        # The ten neighbours on each side must also be continuous.
        # A major freeze breaks local cadence but stays in the headline totals.
        start = 0
        was_spike = False
        for end, ms in enumerate(x):
            if ms >= 500:
                start = end + 1
                was_spike = False
            if end - start < 20:
                continue
            j = end - 10
            median = statistics.median(x[j-10:j] + x[j+1:j+11])
            flag = x[j] >= 1.5 * median and x[j] >= median + 4
            valid += 1
            spikes += flag
            bursts += flag and not was_spike
            short += flag and x[j] < 1000 / 30
            was_spike = flag
    require(valid > 0, "missing local cadence coverage")
    timings = scene["timings_ms"]
    require(timings and all(math.isfinite(t) and t >= 0 for t in timings.values()), "invalid load or pause data")
    metrics = dict(fps=1000/statistics.mean(times), p50=quantile(times, .50), p95=quantile(times, .95),
                   p99=quantile(times, .99), delta95=quantile(changes, .95), spike_percent=100*spikes/valid,
                   burst_percent=100*bursts/valid, max_ms=max(times),
                   over100=sum(t >= 100 for t in times), over250=sum(t >= 250 for t in times),
                   over500=sum(t >= 500 for t in times))
    metrics.update({"time/" + name: v for name, v in timings.items()})
    # Short spikes can turn into long hitches or vice versa. Report the split
    # but never reward a build for moving a spike above the threshold.
    return dict(metrics=metrics, frames=len(times), eligible=valid, flagged=spikes, bursts=bursts, below33=short)


def compare(base, candidate):
    require(base["profile"] and base["profile"] == candidate["profile"], "profile mismatch")
    require(base["scenes"] and base["scenes"].keys() == candidate["scenes"].keys(), "scene mismatch")
    result = {}
    for name, a in base["scenes"].items():
        b = candidate["scenes"][name]
        require(len(a["blocks_ms"]) == len(b["blocks_ms"]), "motion coverage mismatch")
        before, after = measure(a), measure(b)
        x, y = before["metrics"], after["metrics"]
        require(x.keys() == y.keys(), "metric mismatch")
        slower = [k for k in x if (y[k] < x[k] if k == "fps" else y[k] > x[k])]
        result[name] = dict(reference=before, candidate=after, regressions=slower)
    return dict(profile=base["profile"], scenes=result, meets_reference=not any(v["regressions"] for v in result.values()))


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("reference", type=Path)
    ap.add_argument("candidate", type=Path)
    ap.add_argument("--output", type=Path)
    args = ap.parse_args()
    report = compare(json.loads(args.reference.read_bytes()), json.loads(args.candidate.read_bytes()))
    data = json.dumps(report, indent=2, allow_nan=False) + "\n"
    if args.output:
        args.output.write_text(data, encoding="utf-8")
    else:
        print(data, end="")
    raise SystemExit(0 if report["meets_reference"] else 1)
