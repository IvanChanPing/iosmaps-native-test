#!/usr/bin/env python3
"""Purpose: conservative repeated-run comparison and git-bisect exit adapter.
Invocation: --baseline REPORT (repeat) --candidate REPORT (repeat) --out RESULT.
Contract: 0=good, 1=bad, 125=inconclusive/error (git bisect run convention).
Reads existing reports only: never builds, checks out, installs or runs commands.
Requires exact provenance, matching scenario/device/cache/gesture/fixture and
distinct captures; the metadata remains operator-supplied. Classification is a
bounded descriptive comparison, not a significance test or root-cause finding.
Verification: real archive refusal plus numeric classification owner checks.
"""

import argparse
import json
import math
from pathlib import Path
import statistics
import sys

from renderer_evidence import SCHEMA, cache_key, read_json, sha256, write_json

MATCH = ("device", "scenario", "mode", "cache_state", "zoom", "pitch",
         "gesture_sha256", "fixture_sha256")
IDENTITY = MATCH + ("capture_id", "session_id", "apk_sha256", "source_commit", "log_sha256")
METRICS = ("gl_mean_ms", "gl_max_ms", "gl_window_avg_p95_ms", "blank_refresh_ratio", "tile_wait_p95_ms")


def envelope(baseline, candidate, good, bad):
    """Purpose: classify only separated repeated-run envelopes; Invocation: compare.
    Contract: lower is better; all values finite/nonnegative; zero baseline skips.
    A noisy overlap is inconclusive; thresholds are user-visible and recorded.
    Verification: pure numeric boundary assertions; no fabricated phone records.
    """
    if not baseline or not candidate or min(baseline) <= 0:
        return "inconclusive"
    if max(candidate) <= min(baseline) * (1 + good):
        return "good"
    if min(candidate) >= max(baseline) * (1 + bad):
        return "bad"
    return "inconclusive"


def load_run(path, metric, min_windows):
    """Purpose: validate a report and its immutable cache chain before comparison.
    Invocation: each baseline/candidate report. Contract: reject archive-wide,
    malformed, failed or unidentified captures; never substitute absent metrics.
    Operator metadata cannot prove actual installed identity; output says so.
    Verification: real multi-session capture rejected for missing benchmark data.
    """
    report = read_json(path)
    if report.get("schema") != SCHEMA:
        raise ValueError("report_schema")
    meta = report.get("benchmark_metadata")
    if not isinstance(meta, dict) or any(meta.get(k) is None or meta[k] == "" for k in IDENTITY):
        raise ValueError("missing_benchmark_identity")
    for key in ("apk_sha256", "log_sha256", "fixture_sha256", "gesture_sha256"):
        if not isinstance(meta[key], str) or len(meta[key]) != 64 or any(c not in "0123456789abcdef" for c in meta[key]):
            raise ValueError("invalid_digest")
    if not isinstance(meta["source_commit"], str) or len(meta["source_commit"]) != 40 or any(c not in "0123456789abcdef" for c in meta["source_commit"]):
        raise ValueError("invalid_commit")
    sources = report.get("sources", [])
    if len(sources) != 1 or sources[0].get("sha256") != meta["log_sha256"]:
        raise ValueError("one_verified_capture_required")
    selectors = report.get("selectors", {})
    if not selectors.get("start") or not selectors.get("end") or selectors.get("device") != meta["device"]:
        raise ValueError("bounded_device_selection_required")
    source = sources[0]
    cache = Path(source["report"])
    expected_key = cache_key(source["sha256"], report["tool_sha256"], selectors, report["max_rows"])
    if source["cache_key"] != expected_key:
        raise ValueError("cache_identity_mismatch")
    if sha256(cache) != source["report_sha256"]:
        raise ValueError("changed_cache_report")
    cached = read_json(cache)
    if cached != source["reduced"] or sha256(Path(source["path"])) != source["sha256"]:
        raise ValueError("changed_capture_or_report")
    metrics = cached["metrics"]
    if cached["devices"] != [meta["device"]] or not cached["counts"].get("selected_uploads"):
        raise ValueError("device_or_upload_mismatch")
    if metrics["malformed_metric_rows"] or metrics["fatal_occurrences"] or metrics["tile_failed"] or metrics["http_occurrences"]:
        raise ValueError("capture_contains_failures")
    if metrics["gl_windows"] < min_windows:
        raise ValueError("insufficient_gl_windows")
    value = metrics.get(metric)
    if not isinstance(value, (int, float)) or not math.isfinite(value) or value < 0:
        raise ValueError("metric_unavailable")
    return {"metadata": meta, "value": value, "path": str(path),
            "report_sha256": sha256(path), "tool_sha256": report["tool_sha256"]}


def main(argv=None):
    """Purpose: bisect-safe adapter; Invocation: CLI. Contract: any parse/access
    failure yields 125, never the 'bad commit' code; structured output is mounted.
    Verification: archive metadata refusal and numeric owner checks in tests.
    """
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", action="append", required=True)
    parser.add_argument("--candidate", action="append", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--metric", choices=METRICS, default="gl_mean_ms")
    parser.add_argument("--min-runs", type=int, default=3)
    parser.add_argument("--min-windows", type=int, default=3)
    parser.add_argument("--good-relative", type=float, default=.05)
    parser.add_argument("--bad-relative", type=float, default=.20)
    args = parser.parse_args(argv)
    result = {"classification": "inconclusive", "metric": args.metric,
              "metadata_authority": "operator-supplied; no phone/UI execution by this adapter",
              "good_relative": args.good_relative, "bad_relative": args.bad_relative}
    try:
        if args.min_runs < 3 or args.min_windows < 1 or not (0 <= args.good_relative < args.bad_relative):
            raise ValueError("invalid_thresholds_or_sample_floor")
        baseline = [load_run(Path(p), args.metric, args.min_windows) for p in args.baseline]
        candidate = [load_run(Path(p), args.metric, args.min_windows) for p in args.candidate]
        all_runs = baseline + candidate
        if len(baseline) < args.min_runs or len(candidate) < args.min_runs:
            raise ValueError("insufficient_independent_runs")
        for key in MATCH:
            if any(r["metadata"][key] != all_runs[0]["metadata"][key] for r in all_runs):
                raise ValueError("scenario_mismatch")
        for key in ("capture_id", "log_sha256"):
            if len({r["metadata"][key] for r in all_runs}) != len(all_runs):
                raise ValueError("duplicate_capture")
        if len({r["tool_sha256"] for r in all_runs}) != 1:
            raise ValueError("different_reducer_versions")
        for group in (baseline, candidate):
            for key in ("apk_sha256", "source_commit"):
                if len({r["metadata"][key] for r in group}) != 1:
                    raise ValueError("mixed_builds_in_group")
        a = [r["value"] for r in baseline]
        b = [r["value"] for r in candidate]
        result.update(classification=envelope(a, b, args.good_relative, args.bad_relative),
                      baseline=baseline, candidate=candidate,
                      baseline_median=statistics.median(a), candidate_median=statistics.median(b))
    except Exception as error:
        result["reason"] = str(error) if type(error) is ValueError else type(error).__name__
    code = {"good": 0, "bad": 1, "inconclusive": 125}[result["classification"]]
    result["exit_code"] = code
    try:
        write_json(Path(args.out), result)
    except Exception as error:
        print(json.dumps({"classification": "inconclusive", "reason": type(error).__name__, "exit_code": 125}))
        return 125
    print(json.dumps({k: v for k, v in result.items() if k not in ("baseline", "candidate")}, sort_keys=True))
    return code


if __name__ == "__main__":
    sys.exit(main())
