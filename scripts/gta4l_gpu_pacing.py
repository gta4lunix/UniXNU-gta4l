#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare fixed-clock touch-mode-5 boots. Each boot contributes one median."""

import argparse
import re
from pathlib import Path
from statistics import mean, median


RECORD = re.compile(r"touch (active|latch|gpu|frames|motion|gesture) loop (\d+) (.*)")
GESTURES = ("widgets", "back", "search", "home")
STAGES = ("req", "queue", "fence", "armed", "unknown")
WINDOW = range(8, 22)
CLOCKS = ("465", "600", "745", "820", "900", "950")
# A timing fixpoint is usable only without any GPU hang/restart, foreign
# recovery, timeout, fault or presentation fallback, independently of the
# metal present control counters.
HARDWARE_FAILURES = tuple(re.compile(pattern) for pattern in (
    r"\[adreno recovery\] hang #",
    r"GTA4L-GPU \S+ restart #\d+",
    r"GPU recovery after ",
    r"\bmetal present\b.*\brecovered=[1-9]",
    r"\bmetal present\b.*\btimeouts=[1-9]",
    r"\bmetal flip (?:async )?\b.*\b(?:gpu_timeouts|latch_timeouts|fails)=[1-9]",
    r"\bmetal clock\b.*\bfails=[1-9]",
    r"\bvmf(?:[1-9]\d*|\d+/[1-9])",
    r"\b(?:gpu|hw)-fault=(?!0+\b)[0-9a-fA-F]+",
    r"\bfallback\b|\bflip off\b|present flip off|copy path\b",
))


def hardware_violations(lines):
    """Return line descriptions of hardware recovery/fault/timeout/fallback records."""
    bad = []
    for number, line in enumerate(lines, 1):
        if any(pattern.search(line) for pattern in HARDWARE_FAILURES):
            bad.append(f"{number}: {line.strip()[:160]}")
    return bad


def read_loops(lines, window):
    loops = {i: {} for i in window}
    for line in lines:
        match = RECORD.search(line)
        if not match:
            continue
        kind, index, body = match.groups()
        index = int(index)
        if index not in loops:
            continue
        fields = dict(re.findall(r"(\w+)=(\S+)", body))
        if kind == "frames" and fields.get("g") != "4":
            continue
        if kind == "gesture":
            g = int(fields.get("g", "0"))
            group = loops[index].setdefault("gestures", {})
            if not 1 <= g <= len(GESTURES) or g in group:
                raise ValueError(f"loop {index}: invalid or duplicate gesture {g}")
            group[g] = fields
            continue
        if kind in loops[index]:
            raise ValueError(f"loop {index}: duplicate {kind}")
        loops[index][kind] = fields
    return loops


def parse_canvas(text):
    """Parse WIDTHxHEIGHT into canvas pixel count."""
    try:
        width, height = (int(part) for part in text.lower().split("x", 1))
    except ValueError:
        raise ValueError("canvas must be WIDTHxHEIGHT") from None
    if width <= 0 or height <= 0:
        raise ValueError("canvas must be WIDTHxHEIGHT")
    return width * height


def home_frame(fields, canvas_pixels=1200 * 2000):
    """Find the first large post-touch redraw in the three logged flips.

    Search can redraw its cursor more than once. A rectangle covering at
    least half the logical canvas is a proxy for dismissal. Zero area is
    ambiguous, and a missing timestamp cannot establish touch attribution.
    """
    requests, latches, areas = [
        list(map(int, fields[key].removesuffix("us").split("/")))
        for key in ("r", "l", "a")
    ]
    if any(len(values) != 3 for values in (requests, latches, areas)):
        raise ValueError("incomplete home frames")
    for request, latch, area in zip(requests, latches, areas):
        if request == 0x7fffffff or request < 0 or latch < 0:
            continue
        if latch < request:
            raise ValueError("latch precedes request")
        if area >= canvas_pixels / 2000:
            return request / 1000, latch / 1000
    return None


def gesture_metrics(group, motion, intervals, misses):
    """Reconcile per-gesture sums with the mode-5 latch histogram and CP job means.

    A gesture with no measured intervals (one latch and no skipped refresh) is
    internally consistent; its FPS is unavailable rather than zero. A gesture
    with no jobs of an owner has an unavailable mean for that owner.
    """
    if len(group) != len(GESTURES):
        raise ValueError("incomplete gestures")
    gaps_total = misses_total = 0
    totals = {"ws": [0, 0], "kern": [0, 0]}
    result = {}
    for g, name in enumerate(GESTURES, 1):
        row = group[g]
        gaps, lost = int(row["gaps"]), int(row["misses"])
        if gaps < 0 or lost < 0 or (gaps == 0 and lost != 0):
            raise ValueError("invalid gesture intervals")
        gaps_total += gaps
        misses_total += lost
        result[f"{name} FPS"] = None if gaps == 0 else 60 * gaps / (gaps + lost)
        for owner, total in totals.items():
            n, us = map(int, row[owner + "_sum"].removesuffix("us").split("/"))
            if n < 0 or us < 0 or (n == 0 and us != 0) or (n > 0 and us == 0):
                raise ValueError("missing gesture jobs")
            if n == 0:
                result[f"{name} {owner} ms"] = None
                continue
            total[0] += n
            total[1] += us
            result[f"{name} {owner} ms"] = us / (1000 * n)
    if (gaps_total, misses_total) != (intervals, misses):
        raise ValueError("gesture intervals disagree with latch histogram")
    for owner, (n, us) in totals.items():
        if motion[owner] != f"{n}/{us // n if n else 0}us":
            raise ValueError("gesture jobs disagree with motion totals")
    return result


def gesture_totals(loops):
    """Sum per-gesture intervals and exact GPU job totals across a window."""
    totals = {g: {"gaps": 0, "misses": 0, "ws_n": 0, "ws_us": 0, "kern_n": 0, "kern_us": 0}
              for g in range(1, len(GESTURES) + 1)}
    found = False
    for loop in loops.values():
        for g, row in loop.get("gestures", {}).items():
            found = True
            total = totals[int(g)]
            total["gaps"] += int(row["gaps"])
            total["misses"] += int(row["misses"])
            for owner in ("ws", "kern"):
                count, cost = map(int, row[owner + "_sum"].removesuffix("us").split("/"))
                total[owner + "_n"] += count
                total[owner + "_us"] += cost
    return totals if found else None


def gesture_weights(boot):
    rows = boot.get("_gestures")
    if not rows:
        return None
    weights = {g: row["gaps"] + row["misses"] for g, row in rows.items()
               if row["gaps"] + row["misses"] > 0}
    return weights or None


def fixed_weight_fps(boot, weights):
    """Reweight a boot's per-gesture FPS by fixed (control) refresh-slot weights."""
    rows = boot.get("_gestures")
    if not rows or not weights:
        return None
    numerator = denominator = 0.0
    for g, weight in weights.items():
        row = rows.get(g)
        if not row:
            continue
        slots = row["gaps"] + row["misses"]
        if slots == 0:
            continue
        numerator += weight * 60 * row["gaps"] / slots
        denominator += weight
    return numerator / denominator if denominator else None


def metrics(loop, mhz, *, selection_only=False):
    active, latch, gpu = loop["active"], loop["latch"], loop["gpu"]
    mv, sel, khz = (int(active[k]) for k in ("mv", "msel", "gfx3d"))
    clock_ok = (mv, sel, khz) == (4, 0, 0) if selection_only else (
        mv == 0 and sel == mhz and abs(khz - mhz * 1000) <= mhz * 10)
    if not clock_ok or int(active["mhz"]) != mhz:
        raise ValueError(f"invalid clock sample for {mhz} MHz")
    first = list(map(int, latch["first_g"].removesuffix("us").split("/")))
    if int(latch["first_n"]) != 4 or len(first) != 4 or min(first) <= 0:
        raise ValueError("need four responses")
    raw = int(latch["first"].removesuffix("us"))
    if raw != sum(first) // 4:
        raise ValueError("inconsistent first response")
    if not re.fullmatch(r"1:\d+/2:\d+/3:\d+/4:\d+/5:\d+/6\+:\d+", latch["rf"]):
        raise ValueError("incomplete refresh histogram")
    counts = [int(x.split(":")[1]) for x in latch["rf"].split("/")]
    intervals = sum(counts)
    # The last bucket includes gaps longer than six refreshes.
    misses = int(latch["misses"])
    minimum = sum(i * n for i, n in enumerate(counts))
    if not intervals or misses < minimum or (not counts[-1] and misses != minimum):
        raise ValueError("invalid refresh counts")
    jobs, duration = map(int, gpu["act_ws"].removesuffix("us").split("/"))
    gaps = int(active["gaps"])
    if jobs <= 0 or duration <= 0 or gaps <= 0 or not 0 <= int(active["over34"]) <= gaps:
        raise ValueError("missing GPU work or request intervals")
    result = {
        "swipe FPS": 60 * intervals / (intervals + misses),
        "one refresh %": 100 * counts[0] / intervals,
        "flip gap >34ms %": 100 * int(active["over34"]) / gaps,
        "flip gap p95 ms": int(active["p95"]) / 1000,
        "GPU job ms": duration / 1000,
        "input p95 ms": int(latch["in_p95"]) / 1000,
        "first ms": raw / 1000,
        "home first ms": first[3] / 1000,
    }
    if "motion" in loop:
        motion = loop["motion"]
        stages = {s: int(motion[s]) for s in STAGES}
        if min(stages.values()) < 0 or sum(stages.values()) != misses:
            raise ValueError("miss stages disagree with latch histogram")
        if not 0 <= int(motion["late2"]) <= int(motion["late5"]) <= stages["fence"]:
            raise ValueError("invalid fence lateness")
        total_us = 0
        for field in ("ws", "kern"):
            count, cost = map(int, motion[field].removesuffix("us").split("/"))
            if count <= 0 or cost <= 0:
                raise ValueError("no timed motion jobs")
            result[f"motion {field} ms"] = cost / 1000
            total_us += count * cost
            if field == "ws":
                ws_jobs = count
        # A job can retire on either side of a phase boundary. Normalize the
        # actual kernel work by compositor jobs, without pairing individual jobs.
        result["CP ms per WS job"] = total_us / (1000 * ws_jobs)
        if "gestures" in loop:
            result.update(gesture_metrics(loop["gestures"], motion, intervals, misses))
        # Sensitivity only. Hold all other missed ticks fixed. The two
        # groups are nested, so never add late2 to late5.
        for ms in (2, 5):
            saved = int(motion[f"late{ms}"])
            result[f"if <= {ms}ms FPS"] = 60 * intervals / (intervals + misses - saved)
    return result


def summarize(lines, mhz, window=WINDOW, *, selection_only=False, canvas_pixels=1200 * 2000):
    loops = read_loops(lines, window)
    samples, home = [], []
    tiny = 0
    detailed = any("frames" in loop for loop in loops.values())
    motion = any("motion" in loop for loop in loops.values())
    if motion and not all("motion" in loop for loop in loops.values()):
        raise ValueError("incomplete motion records")
    if any("gestures" in loop for loop in loops.values()) and (
            not motion or not all("gestures" in loop for loop in loops.values())):
        raise ValueError("incomplete gesture records")
    pooled = {"intervals": 0, "misses": 0, "late2": 0, "late5": 0,
              "ws_n": 0, "ws_us": 0, "kern_n": 0, "kern_us": 0}
    for index, loop in loops.items():
        try:
            samples.append(metrics(loop, mhz, selection_only=selection_only))
            counts = [int(x.split(":")[1]) for x in loop["latch"]["rf"].split("/")]
            pooled["intervals"] += sum(counts)
            pooled["misses"] += int(loop["latch"]["misses"])
            if "motion" in loop:
                pooled["late2"] += int(loop["motion"]["late2"])
                pooled["late5"] += int(loop["motion"]["late5"])
                for owner in ("ws", "kern"):
                    count, cost = map(int, loop["motion"][owner].removesuffix("us").split("/"))
                    pooled[owner + "_n"] += count
                    pooled[owner + "_us"] += count * cost
            if detailed:
                frames = loop["frames"]
                home.append(home_frame(frames, canvas_pixels))
                if frames["a"].split("/")[0] == "1":
                    tiny += 1
        except (KeyError, ValueError) as error:
            raise ValueError(f"loop {index}: {error}") from error
    keys = dict.fromkeys(key for row in samples for key in row)
    result = {}
    result["_samples"] = {}
    gestures = gesture_totals(loops)
    if gestures is not None:
        result["_gestures"] = gestures
        pooled["ws_n"] = sum(row["ws_n"] for row in gestures.values())
        pooled["ws_us"] = sum(row["ws_us"] for row in gestures.values())
        pooled["kern_n"] = sum(row["kern_n"] for row in gestures.values())
        pooled["kern_us"] = sum(row["kern_us"] for row in gestures.values())
    for key in keys:
        values = [row[key] for row in samples if row.get(key) is not None]
        result[key] = median(values) if values else None
        result["_samples"][key] = (len(values), len(samples))
    if home:
        result["home tiny %"] = 100 * tiny / len(home)
        observed = [frame for frame in home if frame is not None]
        result["home observed"] = len(observed)
        if observed:
            result["home request ms"] = median(r for r, _ in observed)
            result["home large ms"] = median(l for _, l in observed)
    if motion:
        # Sum actual skipped refreshes. A median of percentages would give
        # quiet loops the same weight as loops with many missed refreshes.
        for name in (*STAGES, "late2", "late5"):
            result[f"miss {name}"] = sum(int(loop["motion"][name]) for loop in loops.values())
    intervals, misses = pooled["intervals"], pooled["misses"]
    if intervals > 0:
        result["pooled FPS"] = 60 * intervals / (intervals + misses)
    if motion and intervals > 0:
        # Aggregate across every measured interval in the window; these are not
        # averages of per-loop medians.
        for ms in (2, 5):
            saved = pooled[f"late{ms}"]
            result[f"pooled if <= {ms}ms FPS"] = 60 * intervals / (intervals + misses - saved)
        if pooled["ws_n"] > 0:
            result["pooled WS ms/interval"] = pooled["ws_us"] / (1000 * intervals)
            result["pooled K ms/interval"] = pooled["kern_us"] / (1000 * intervals)
            result["pooled CP ms/interval"] = (pooled["ws_us"] + pooled["kern_us"]) / (1000 * intervals)
            result["pooled WS ms/job"] = pooled["ws_us"] / (1000 * pooled["ws_n"])
            result["pooled K ms/job"] = pooled["kern_us"] / (1000 * pooled["kern_n"]) if pooled["kern_n"] else None
            result["pooled CP ms/job"] = (pooled["ws_us"] + pooled["kern_us"]) / (1000 * pooled["ws_n"])
    return result


def parse_window(text):
    try:
        start, end = (int(part) for part in text.split(":", 1))
    except ValueError:
        raise ValueError("window must be START:END") from None
    if start < 0 or end < start:
        raise ValueError("window must satisfy 0 <= START <= END")
    return range(start, end + 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--selection-only", action="store_true",
                        help="compare unmeasured boots only (mv=4, msel=0, gfx3d=0)")
    for side in ("base", "test"):
        parser.add_argument(f"--{side}", nargs="+", required=True, metavar="MHz:LOG")
        parser.add_argument(f"--{side}-window", default="8:21", metavar="START:END",
                            help="inclusive loop indices for this side (default 8:21)")
        parser.add_argument(f"--{side}-canvas", default="1200x2000", metavar="WxH",
                            help="logical canvas of this side for Home dismissal (default 1200x2000)")
    args = parser.parse_args()
    if len(args.base) != len(args.test):
        parser.error("supply equal numbers of baseline and test boots")
    try:
        windows = {"base": parse_window(args.base_window), "test": parse_window(args.test_window)}
        canvases = {"base": parse_canvas(args.base_canvas), "test": parse_canvas(args.test_canvas)}
    except ValueError as error:
        parser.error(str(error))
    seen = set()
    boots = []
    specs = [("base", spec) for spec in args.base] + [("test", spec) for spec in args.test]
    for side, spec in specs:
        try:
            clock, name = spec.split(":", 1)
            path = Path(name).resolve(strict=True)
            if path in seen or clock not in CLOCKS:
                raise ValueError("duplicate log or unsupported clock")
            seen.add(path)
            with path.open(encoding="latin-1") as lines:
                lines = list(lines)
                bad = hardware_violations(lines)
                if bad:
                    raise ValueError("hardware recovery/fault gate: " + "; ".join(bad[:3]))
                boots.append(summarize(lines, int(clock), window=windows[side],
                                       selection_only=args.selection_only,
                                       canvas_pixels=canvases[side]))
        except (OSError, ValueError) as error:
            parser.error(f"boot {len(boots) + 1}: {error}")
    n = len(args.base)
    if args.selection_only:
        print("Clock selection only. No frequency measurements.")
    labels = [f"{side}{i + 1}" for side in ("base", "test") for i in range(n)]
    loop_label = ("loops 8-21" if args.base_window == "8:21" and args.test_window == "8:21"
                  else f"loops {args.base_window}/{args.test_window}")
    print(f"{loop_label:22}" + "".join(f"{s:>10}" for s in labels) + "     delta")
    base_gestures = [boot.get("_gestures") for boot in boots[:n]]
    weights = None
    if base_gestures and all(base_gestures):
        weights = {g: sum(row[g]["gaps"] + row[g]["misses"] for row in base_gestures)
                   for g in range(1, len(GESTURES) + 1)}
        weights = {g: weight for g, weight in weights.items() if weight > 0}
    if weights:
        for boot in boots:
            boot["fixed-weight FPS"] = fixed_weight_fps(boot, weights)
    keys = [key for key in dict.fromkeys(k for boot in boots for k in boot) if not key.startswith("_")]
    if "fixed-weight FPS" in keys:
        keys.remove("fixed-weight FPS")
        position = keys.index("pooled FPS") + 1 if "pooled FPS" in keys else len(keys)
        keys.insert(position, "fixed-weight FPS")
    for key in keys:
        values = [boot.get(key) for boot in boots]
        cells = "".join(f"{v:10.3f}" if v is not None else f"{'-':>10}" for v in values)
        delta = "-" if any(v is None for v in values) else f"{mean(values[n:]) - mean(values[:n]):+.3f}"
        print(f"{key:22}{cells}{delta:>10}")
    partial = []
    for label, boot in zip(labels, boots):
        counts = boot.get("_samples", {})
        odd = [f"{key}={counts[key][0]}/{counts[key][1]}" for key in keys
               if key in counts and counts[key][0] != counts[key][1]]
        if odd:
            partial.append(f"{label}: " + ", ".join(odd))
    if partial:
        print("samples (present/total): " + "; ".join(partial))


if __name__ == "__main__":
    main()
