#!/usr/bin/env python3
"""Offline frame-stage timing analyzer for SailDroid lock-free timing JSONL dumps."""
from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import sys
from typing import Any


STAGE_PAIRS = [
    ("T1->T2 (vsync_to_ui_dispatch)", "T1_VSYNC_GRANT", "T2_UI_DISPATCH"),
    ("T2->T3 (ui_draw_traversal)", "T2_UI_DISPATCH", "T3_DRAW_END"),
    ("T4->T5 (egl_swap_buffers)", "T4_SWAP_BEGIN", "T5_SWAP_END"),
    ("T1->T5 (vsync_to_swap_done)", "T1_VSYNC_GRANT", "T5_SWAP_END"),
    ("T1->T6 (vsync_to_wl_commit)", "T1_VSYNC_GRANT", "T6_WL_COMMIT"),
]


def percentile(sorted_vals: list[float], p: float) -> float:
    if not sorted_vals:
        return 0.0
    idx = (len(sorted_vals) - 1) * (p / 100.0)
    lo = int(math.floor(idx))
    hi = min(len(sorted_vals) - 1, int(math.ceil(idx)))
    if lo == hi:
        return sorted_vals[lo]
    return sorted_vals[lo] + (sorted_vals[hi] - sorted_vals[lo]) * (idx - lo)


def summarize_ms(values_ms: list[float]) -> dict[str, Any]:
    if not values_ms:
        return {"count": 0, "p50_ms": 0.0, "p95_ms": 0.0, "p99_ms": 0.0, "max_ms": 0.0}
    s = sorted(values_ms)
    return {
        "count": len(s),
        "p50_ms": round(percentile(s, 50.0), 3),
        "p95_ms": round(percentile(s, 95.0), 3),
        "p99_ms": round(percentile(s, 99.0), 3),
        "max_ms": round(s[-1], 3),
    }


def analyze_file(path: Path, slow_threshold_ms: float = 33.4) -> dict[str, Any]:
    frames: dict[int, dict[str, int]] = {}
    vsync_times: list[int] = []
    input_times: list[int] = []
    summaries: list[dict[str, Any]] = []
    total_events = 0
    stage_counts: dict[str, int] = {}

    for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
        raw = raw.strip()
        if not raw:
            continue
        try:
            obj = json.loads(raw)
        except json.JSONDecodeError:
            continue
        if obj.get("meta") == "summary":
            summaries.append(obj)
            continue
        stage = obj.get("s")
        ts = obj.get("t")
        fid = obj.get("f", 0)
        if not isinstance(stage, str) or not isinstance(ts, int):
            continue
        total_events += 1
        stage_counts[stage] = stage_counts.get(stage, 0) + 1
        if stage == "T0_INPUT_RECV":
            input_times.append(ts)
        if stage == "T1_VSYNC_GRANT":
            vsync_times.append(ts)
        if isinstance(fid, int) and fid > 0:
            slot = frames.setdefault(fid, {})
            # Keep first occurrence of begin stages, latest of end stages
            if stage in ("T1_VSYNC_GRANT", "T2_UI_DISPATCH", "T4_SWAP_BEGIN"):
                slot.setdefault(stage, ts)
            else:
                slot[stage] = ts

    vsync_times.sort()
    input_times.sort()
    frame_intervals_ms: list[float] = []
    jank_frames = 0
    for i in range(1, len(vsync_times)):
        dt_ms = (vsync_times[i] - vsync_times[i - 1]) / 1e6
        if 0.0 < dt_ms < 5000.0:
            frame_intervals_ms.append(dt_ms)
            if dt_ms > slow_threshold_ms:
                jank_frames += 1

    # T0 -> next T1 input-to-vsync latency
    input_to_vsync_ms: list[float] = []
    vi = 0
    for t0 in input_times:
        while vi < len(vsync_times) and vsync_times[vi] < t0:
            vi += 1
        if vi < len(vsync_times):
            dt = (vsync_times[vi] - t0) / 1e6
            if 0.0 <= dt <= 250.0:
                input_to_vsync_ms.append(dt)

    stages_report: dict[str, dict[str, Any]] = {}
    stages_report["T0->T1 (input_to_vsync)"] = summarize_ms(input_to_vsync_ms)
    for label, start_s, end_s in STAGE_PAIRS:
        deltas: list[float] = []
        for slot in frames.values():
            if start_s in slot and end_s in slot and slot[end_s] >= slot[start_s]:
                deltas.append((slot[end_s] - slot[start_s]) / 1e6)
        stages_report[label] = summarize_ms(deltas)

    slow_frames: list[dict[str, Any]] = []
    for fid, slot in sorted(frames.items()):
        t1 = slot.get("T1_VSYNC_GRANT")
        end_t = slot.get("T6_WL_COMMIT") or slot.get("T5_SWAP_END") or slot.get("T3_DRAW_END")
        if t1 is not None and end_t is not None and end_t >= t1:
            total_ms = (end_t - t1) / 1e6
            if total_ms >= slow_threshold_ms:
                entry: dict[str, Any] = {"frame_id": fid, "total_ms": round(total_ms, 3)}
                for short, a, b in [
                    ("queue_ms", "T1_VSYNC_GRANT", "T2_UI_DISPATCH"),
                    ("draw_ms", "T2_UI_DISPATCH", "T3_DRAW_END"),
                    ("swap_ms", "T4_SWAP_BEGIN", "T5_SWAP_END"),
                    ("commit_ms", "T5_SWAP_END", "T6_WL_COMMIT"),
                ]:
                    if a in slot and b in slot and slot[b] >= slot[a]:
                        entry[short] = round((slot[b] - slot[a]) / 1e6, 3)
                slow_frames.append(entry)
    slow_frames.sort(key=lambda item: item["total_ms"], reverse=True)

    last_summary = summaries[-1] if summaries else {}
    return {
        "file": str(path),
        "total_events": total_events,
        "frames_tracked": len(frames),
        "stage_counts": stage_counts,
        "recorded": last_summary.get("recorded", total_events),
        "written": last_summary.get("written", total_events),
        "dropped": last_summary.get("dropped", 0),
        "frame_interval": summarize_ms(frame_intervals_ms),
        "jank_frames": jank_frames,
        "jank_rate_pct": round((100.0 * jank_frames / len(frame_intervals_ms)), 2) if frame_intervals_ms else 0.0,
        "stages": stages_report,
        "slow_frames": slow_frames[:15],
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jsonl", type=Path, help="Path to SailDroid timing-<pkg>.jsonl")
    parser.add_argument("--slow-ms", type=float, default=33.4, help="Slow frame threshold in ms")
    parser.add_argument("--json", action="store_true", dest="as_json", help="Emit JSON summary")
    args = parser.parse_args()

    if not args.jsonl.is_file():
        raise SystemExit(f"ERROR: timing file not found: {args.jsonl}")

    report = analyze_file(args.jsonl, slow_threshold_ms=args.slow_ms)
    if args.as_json:
        print(json.dumps(report, indent=2, sort_keys=True))
        return

    print(f"SailDroid Frame Timing Report: {report['file']}")
    print(
        f"  events={report['total_events']} frames={report['frames_tracked']} "
        f"recorded={report['recorded']} dropped={report['dropped']} "
        f"jank={report['jank_frames']} ({report['jank_rate_pct']}%)"
    )
    fi = report["frame_interval"]
    if fi["count"]:
        print(
            f"  vsync_interval: n={fi['count']} p50={fi['p50_ms']}ms "
            f"p95={fi['p95_ms']}ms p99={fi['p99_ms']}ms max={fi['max_ms']}ms"
        )
    print("  stage breakdown:")
    for label, stats in report["stages"].items():
        if stats["count"] == 0:
            continue
        print(
            f"    {label:32s} n={stats['count']:5d} "
            f"p50={stats['p50_ms']:7.3f}ms p95={stats['p95_ms']:7.3f}ms "
            f"p99={stats['p99_ms']:7.3f}ms max={stats['max_ms']:7.3f}ms"
        )
    if report["slow_frames"]:
        print(f"  top slow frames (>= {args.slow_ms} ms):")
        for sf in report["slow_frames"][:10]:
            parts = [f"f={sf['frame_id']}", f"total={sf['total_ms']}ms"]
            for k in ("queue_ms", "draw_ms", "swap_ms", "commit_ms"):
                if k in sf:
                    parts.append(f"{k[:-3]}={sf[k]}ms")
            print("    " + " ".join(parts))


if __name__ == "__main__":
    main()
