#!/usr/bin/env python3
"""Purpose: reduce saved renderer uploads without changing the app or its inputs.

Invocation: python3 renderer_evidence.py --log SAVED_LOG --out OUTPUT_DIRECTORY
Contract: Python standard library only; read-only sources, mounted-volume outputs,
one output writer, atomic content-addressed checkpoints. No commands from inputs
are executed. Reports retain numeric telemetry and source references, never raw
error bodies, credentials, client addresses or arbitrary log text. Missing metrics
stay null. Aggregate GL windows cannot establish individual-frame percentiles.
Verification: test_renderer_tools.py exercises actual saved uploads and CLI resume;
this tool does not drive a phone or establish a regression's cause.
"""

import argparse
import collections
import datetime as dt
import fcntl
import hashlib
import json
import math
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile

SCHEMA = 1
STREAM = "/imelog/iosmaps-renderer-perf"
HEADER = re.compile(r"^=====\s+(\S+)\s+(.*?)\s+(/imelog/\S+)\s+client=.*?=====\s*$")
ROW = re.compile(r"^\s*(\d+(?:\.\d+)?)\s+(.*)$")
PAIR = re.compile(r"(?:^|\s)([\w/]+)=(-?\d+(?:\.\d+)?)(?:ms)?(?=\s|$)")
DONE = re.compile(r"^done (\d+/\d+/\d+) (visible|prefetch) .*? (ok(?: decodedCache)?|SKIP|FAIL(?: .*)?)$")
HTTP = re.compile(r"\bHTTP\s+(\d{3})\b")
MAX_ROWS = 250_000
MAX_BLOCK_ROWS = 4096
MAX_LINE_CHARS = 16384
METADATA_KEYS = {"device", "scenario", "mode", "cache_state", "zoom", "pitch",
                 "gesture_sha256", "fixture_sha256", "capture_id", "session_id",
                 "apk_sha256", "source_commit", "log_sha256"}


def read_json(path, limit=32 * 1024 * 1024):
    """Purpose: bound checkpoint/report decoding; Invocation: both script owners.
    Contract: reject oversized or nonfinite JSON before downstream decisions.
    Verification: real checkpoint round-trip and pure-value invalid-number checks.
    """
    with Path(path).open(encoding="utf-8") as source:
        text = source.read(limit + 1)
    if len(text) > limit:
        raise ValueError("json_size_limit")
    def reject_constant(value):
        raise ValueError("nonfinite_json_number")
    return json.loads(text, parse_constant=reject_constant)


def cache_key(source_hash, tool_hash, selectors, max_rows):
    """Purpose: shared reduction identity; Invocation: scanner and comparison.
    Contract: include every configurable reduction parameter in canonical JSON.
    Verification: real CLI resume plus custom row-limit identity check.
    """
    return hashlib.sha256(json.dumps([source_hash, tool_hash, selectors, max_rows], sort_keys=True).encode()).hexdigest()


def metadata_from(path):
    """Purpose: keep operator provenance narrow; Invocation: --metadata.
    Contract: only documented scalar identity fields, 8KiB maximum; no arbitrary
    JSON objects or undeclared credential fields are copied into reports.
    Verification: documented keys and archive-without-metadata integration path.
    """
    metadata = read_json(path, limit=8192)
    if not isinstance(metadata, dict) or set(metadata) - METADATA_KEYS:
        raise ValueError("unsupported_metadata_fields")
    for key, value in metadata.items():
        if key in ("zoom", "pitch"):
            if type(value) not in (int, float) or not math.isfinite(value):
                raise ValueError("invalid_camera_metadata")
        elif not isinstance(value, str) or not re.fullmatch(r"[A-Za-z0-9_.:/ -]{1,128}", value) or "://" in value:
            raise ValueError("invalid_identity_metadata")
    return metadata


def sha256(path):
    """Purpose: identify exact input bytes; Invocation: scan/checkpoint/manifest.
    Contract: stream bounded chunks and reject files changed during the read.
    Verification: real-input digest and changed-source checks in the test suite.
    """
    before = path.stat()
    if not stat.S_ISREG(before.st_mode):
        raise ValueError("input must be a regular file")
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    after = path.stat()
    if (before.st_dev, before.st_ino, before.st_size, before.st_mtime_ns) != (
        after.st_dev, after.st_ino, after.st_size, after.st_mtime_ns
    ):
        raise ValueError("source changed while hashing; preserve an immutable capture")
    return digest.hexdigest()


def mounted_output(path):
    """Purpose: enforce the user's storage boundary; Invocation: every output path.
    Contract: resolve symlinks before writing; reject the filesystem backing /.
    Verification: actual mounted output inspected by integration tests.
    """
    path = Path(path).expanduser().resolve()
    existing = path
    while not existing.exists():
        existing = existing.parent
    if existing.stat().st_dev == Path("/").stat().st_dev:
        raise ValueError("output must be on a mounted data filesystem")
    return path


def write_json(path, value):
    """Purpose: durable checkpoints; Invocation: cache, state, report and adapter.
    Contract: private sibling temporary file, fsync, atomic replace; no raw logs.
    Verification: resume verifies cached hashes before reusing completed work.
    """
    path = mounted_output(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(prefix=".pending-", dir=path.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as target:
            json.dump(value, target, indent=2, sort_keys=True, allow_nan=False)
            target.write("\n")
            target.flush()
            os.fsync(target.fileno())
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def percentile(values, fraction):
    """Purpose: nearest-rank descriptive percentile; Invocation: numeric summaries.
    Contract: no interpolation or claim of a statistical confidence interval.
    Verification: pure-number boundary cases and real-log window summaries.
    """
    if not values:
        return None
    ordered = sorted(values)
    return ordered[max(0, math.ceil(len(ordered) * fraction) - 1)]


class Metrics:
    """Purpose: collect only known numeric renderer telemetry per selected upload.
    Invocation: reducer feeds each elapsed-time record to add(); finish emits JSON.
    Contract: unknown lines counted, not echoed; window/frame units stay distinct;
    z/x/y repeats are not full style-aware tile identities or causal findings.
    Verification: independent real-log counts, weighted-mean and empty cases.
    """

    def __init__(self):
        self.rows = 0
        self.recognized = 0
        self.frames = 0
        self.frame_sum = 0.0
        self.gl_avgs = []
        self.gl_max = None
        self.refreshes = self.blank = 0
        self.max_blank = None
        self.tile_counts = collections.Counter()
        self.http = collections.Counter()
        self.done = self.ok = self.failed = self.skipped = self.decoded = 0
        self.bytes_ok = self.fatal = 0
        self.waits, self.totals, self.preps = [], [], []
        self.first = self.last = None
        self.extra_max = {}
        self.malformed = 0
        self.upload_frames = {}
        self.upload_duplicates = self.upload_conflicts = 0
        self.upload_loss = {"frameDropped": 0, "queueDropped": 0, "high": 0}
        self.upload_events = collections.Counter()

    def add_upload(self, body):
        """Purpose: parse v1 current-only and v2 per-method callbacks and explicit loss.
        Invocation: add before the legacy aggregate branches. Contract: integer-only,
        bounded tuples keyed by renderer session/frame; exact retries deduplicate,
        conflicting duplicates/gaps/loss invalidate observed-frame percentiles. Numeric
        metadata only; no raw vendor/build/error/URL text is exported. Old GL meanings
        remain unchanged. Verification: JVM-produced records plus numeric edge cases.
        """
        if body.startswith("guFrame "):
            match = re.fullmatch(r"guFrame v=([12]) s=([0-9]{1,20}) rows=([0-9,;\-]+)", body)
            if not match:
                return False
            version, session = int(match[1]), int(match[2])
            tuples = match[3].split(";")
            if len(tuples) > 16:
                return False
            decoded = []
            for entry in tuples:
                fields = entry.split(",")
                if len(fields) != (12 if version == 1 else 22) or any(not re.fullmatch(r"-?[0-9]{1,19}", f) for f in fields):
                    return False
                row = tuple(int(f) for f in fields)
                seq, context, revision, requested, mode, start, interval, wall, size, foreground, tree_setup, outcome = row[:12]
                if (seq < 1 or context < 0 or revision < 0 or requested not in range(5)
                        or mode not in range(-1, 4) or min(start, interval, wall, size, foreground, tree_setup) < 0
                        or outcome not in range(3)):
                    return False
                if version == 1:
                    row += (size, 0, 0, 0, 0, foreground + tree_setup, 0, 0, 0, 0)
                if min(row[12:]) < 0 or sum(row[12:17]) != size:
                    return False
                decoded.append((session, row))
            if len(self.upload_frames) + len(decoded) > MAX_ROWS:
                raise ValueError("upload_frame_limit")
            for session, row in decoded:
                key = session, row[0]
                previous = self.upload_frames.get(key)
                if previous is not None:
                    if previous == row:
                        self.upload_duplicates += 1
                    else:
                        self.upload_conflicts += 1
                else:
                    self.upload_frames[key] = row
            return True
        pairs = {key: int(value) for key, value in re.findall(r"(?:^|\s)(\w+)=([0-9]{1,20})(?=\s|$)", body)}
        if pairs.get("v") != 1:
            return False
        if body.startswith("guLoss "):
            if not all(key in pairs for key in self.upload_loss):
                return False
            for key in self.upload_loss:
                self.upload_loss[key] = max(self.upload_loss[key], pairs[key])
        else:
            self.upload_events[body.split()[0]] += 1
        return True

    def upload_summary(self):
        """Purpose: report observed callback distributions with explicit completeness.
        Invocation: finish. Contract: require frame 1 through each observed maximum;
        any malformed row/conflict/reported loss suppresses percentiles. Cannot prove
        capture tail, presentation or phone equivalence. Verification: gap/loss tests.
        """
        by_session = collections.defaultdict(list)
        for (session, seq), row in self.upload_frames.items():
            by_session[session].append(row)
        gaps = sum(max(r[0] for r in rows) - len(rows) for rows in by_session.values())
        valid = bool(self.upload_frames) and not (gaps or self.upload_conflicts or self.malformed
                    or self.upload_loss["frameDropped"] or self.upload_loss["queueDropped"])
        rows = list(self.upload_frames.values())
        method_bytes = [sum(r[12 + method] for r in rows) for method in range(5)]
        active = [method for method, size in enumerate(method_bytes) if size]
        return {"schema": 2, "frames": len(rows), "sessions": len(by_session), "sequence_gaps": gaps,
                "duplicate_frames": self.upload_duplicates, "conflicting_frames": self.upload_conflicts,
                "loss": dict(self.upload_loss), "events": dict(self.upload_events),
                "observed_contiguous_from_first": valid, "capture_tail_proven": False,
                "geometry_bytes": sum(r[8] for r in rows), "current_geometry_bytes": method_bytes[0],
                "method_geometry_bytes": method_bytes,
                "method_job_foreground_us": [sum(r[17 + method] for r in rows) for method in range(5)],
                "callback_p95_ms": percentile([r[7] / 1000 for r in rows], .95) if valid else None,
                "callback_p99_ms": percentile([r[7] / 1000 for r in rows], .99) if valid else None,
                "foreground_p95_ms": percentile([r[9] / 1000 for r in rows], .95) if valid else None,
                "mixed_tree_setup_p95_ms": percentile([r[10] / 1000 for r in rows], .95) if valid else None,
                "independent_pack_copy_api_us": None, "effective_method": active[0] if len(active) == 1 else None}

    def add(self, elapsed, body):
        self.rows += 1
        self.first = elapsed if self.first is None else min(self.first, elapsed)
        self.last = elapsed if self.last is None else max(self.last, elapsed)
        pairs = {key: float(value) for key, value in PAIR.findall(body)}
        for code in HTTP.findall(body):
            self.http[code] += 1
        if re.search(r"FATAL EXCEPTION|OutOfMemoryError|SIGABRT", body):
            self.fatal += 1
        if body.startswith(("guFrame ", "guLoss ", "guCap ", "guSwitch ", "guFallback ", "guReject ")):
            if self.add_upload(body):
                self.recognized += 1
            else:
                self.malformed += 1
        elif body.startswith("gl frames="):
            if not all(key in pairs for key in ("frames", "avgMs", "maxMs")):
                self.malformed += 1
                return
            frames, average, maximum = (pairs[k] for k in ("frames", "avgMs", "maxMs"))
            if frames < 1 or frames != int(frames) or min(average, maximum) < 0:
                self.malformed += 1
                return
            self.recognized += 1
            self.frames += int(frames)
            self.frame_sum += frames * average
            self.gl_avgs.append(average)
            self.gl_max = maximum if self.gl_max is None else max(self.gl_max, maximum)
            for key in ("javaHeapMB", "gpuMB", "uploadMaxMs", "directMaxMs", "stencilMaxMs", "deferred"):
                if key in pairs:
                    self.extra_max[key] = max(pairs[key], self.extra_max.get(key, 0))
        elif body.startswith("view z="):
            if not all(key in pairs for key in ("refreshes", "blankRefreshes")):
                self.malformed += 1
                return
            refresh, blank = pairs["refreshes"], pairs["blankRefreshes"]
            if refresh < 0 or blank < 0 or blank > refresh:
                self.malformed += 1
                return
            self.recognized += 1
            self.refreshes += int(refresh)
            self.blank += int(blank)
            match = re.search(r"\bmaxBlankTiles=(\d+)/(\d+)", body)
            if match:
                number = int(match.group(1))
                self.max_blank = number if self.max_blank is None else max(self.max_blank, number)
        elif body.startswith("done "):
            match = DONE.match(body)
            if not match or not all(k in pairs for k in ("wait", "total", "prepMs", "bytes")):
                self.malformed += 1
                return
            self.recognized += 1
            self.done += 1
            self.tile_counts[match.group(1)] += 1
            self.waits.append(pairs["wait"])
            self.totals.append(pairs["total"])
            self.preps.append(pairs["prepMs"])
            result = match.group(3)
            if result.startswith("ok"):
                self.ok += 1
                self.bytes_ok += int(pairs["bytes"])
                self.decoded += int(result.endswith("decodedCache"))
            elif result == "SKIP":
                self.skipped += 1
            else:
                self.failed += 1

    def finish(self):
        return {
            "geometry_upload": self.upload_summary(),
            "elapsed_start_s": self.first, "elapsed_end_s": self.last,
            "timestamped_rows": self.rows, "recognized_rows": self.recognized,
            "unrecognized_rows": self.rows - self.recognized,
            "malformed_metric_rows": self.malformed,
            "gl_frames": self.frames, "gl_windows": len(self.gl_avgs),
            "gl_mean_ms": self.frame_sum / self.frames if self.frames else None,
            "gl_max_ms": self.gl_max,
            "gl_window_avg_p50_ms": percentile(self.gl_avgs, .5),
            "gl_window_avg_p95_ms": percentile(self.gl_avgs, .95),
            "gl_individual_frame_p95_ms": None,
            "refreshes": self.refreshes, "blank_refreshes": self.blank,
            "blank_refresh_ratio": self.blank / self.refreshes if self.refreshes else None,
            "max_blank_tiles": self.max_blank,
            "tile_completions": self.done, "tile_ok": self.ok,
            "tile_failed": self.failed, "tile_skipped": self.skipped,
            "tile_decoded_cache": self.decoded, "tile_success_bytes": self.bytes_ok,
            "tile_unique_zxy": len(self.tile_counts),
            "tile_repeat_zxy": self.done - len(self.tile_counts),
            "tile_max_completions_one_zxy": max(self.tile_counts.values(), default=0),
            "tile_wait_p95_ms": percentile(self.waits, .95),
            "tile_total_p95_ms": percentile(self.totals, .95),
            "tile_prepare_p95_ms": percentile(self.preps, .95),
            "http_occurrences": dict(self.http), "fatal_occurrences": self.fatal,
            "observed_window_maxima": self.extra_max,
        }


def reduce_log(path, *, device=None, start=None, end=None, max_rows=MAX_ROWS):
    """Purpose: deterministic stream reduction of the existing collector format.
    Invocation: scanner after hashing one saved log. Contract: only selected
    endpoint; exact duplicate whole uploads removed within this input; unknown
    formats remain explicit. Line/upload/global row limits stop excessive input;
    headers are upload receipt times, not event times.
    Verification: real collector archive; exact block and endpoint reconciliation.
    """
    aggregate = Metrics()
    uploads = []
    seen = set()
    counts = collections.Counter()
    header = None
    body = []
    total_lines = 0

    def flush():
        nonlocal body
        if header is None:
            counts["unscoped_rows"] += len(body)
            body = []
            return
        stamp, model, stream, line_number = header
        if stream != STREAM:
            counts["other_stream_uploads"] += 1
            body = []
            return
        counts["renderer_uploads"] += 1
        if (device and model != device) or (start and stamp < start) or (end and stamp > end):
            counts["filtered_uploads"] += 1
            body = []
            return
        digest = hashlib.sha256("\n".join(body).encode()).hexdigest()
        identity = model, stream, digest
        if identity in seen:
            counts["duplicate_uploads"] += 1
            body = []
            return
        seen.add(identity)
        local = Metrics()
        for text in body:
            match = ROW.match(text)
            if match:
                elapsed = float(match.group(1))
                local.add(elapsed, match.group(2))
                aggregate.add(elapsed, match.group(2))
            elif text.strip():
                counts["untimestamped_renderer_rows"] += 1
        uploads.append({"received_utc": stamp, "device": model,
                        "source_header_line": line_number, "payload_sha256": digest,
                        "metrics": local.finish()})
        counts["selected_uploads"] += 1
        body = []

    with path.open(encoding="utf-8", errors="strict") as source:
        for number, line in enumerate(iter(lambda: source.readline(MAX_LINE_CHARS + 1), ""), 1):
            total_lines = number
            if number > max_rows:
                raise ValueError("input exceeds explicit row limit; split the saved capture")
            if len(line) > MAX_LINE_CHARS:
                raise ValueError("input_line_limit")
            text = line.rstrip("\r\n")
            match = HEADER.match(text)
            if match:
                flush()
                header = (*match.groups(), number)
                counts["all_uploads"] += 1
            else:
                if len(body) >= MAX_BLOCK_ROWS:
                    raise ValueError("upload_block_row_limit")
                body.append(text)
        flush()
    if not counts["renderer_uploads"]:
        raise ValueError("no_renderer_uploads_in_supported_collector_format")
    return {"counts": dict(counts), "source_lines": total_lines,
            "devices": sorted({u["device"] for u in uploads}),
            "metrics": aggregate.finish(), "uploads": uploads,
            "limits": ["Aggregate may span sessions; no session identity is inferred.",
                       "Receipt time filters select uploads, not precise event-time intervals.",
                       "No per-frame percentile, CPU attribution or cache eviction cause inferred.",
                       "Tile names/styles are absent from done records: repeats use z/x/y only."]}


def utc(value):
    """Purpose: validate comparable receipt filters; Invocation: CLI parsing.
    Contract: require explicit UTC with seconds, not locale-dependent timestamps.
    Verification: actual collector timestamps and invalid-filter boundary checks.
    """
    dt.datetime.strptime(value, "%Y-%m-%dT%H:%M:%SZ")
    return value


def scan(args):
    """Purpose: resumable serial job runner; Invocation: CLI main.
    Contract: flock prevents concurrent output writers. Cache identity includes
    source content, tool bytes and all selectors; artifact hashes are rechecked.
    A changed/malformed input leaves a structured failed checkpoint and stops.
    No automatic source patching, builds, device commands or blind retries.
    Verification: real archive first pass then cache hit and checkpoint readback.
    """
    out = mounted_output(args.out)
    out.mkdir(parents=True, exist_ok=True)
    with (out / ".writer.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        state_path = out / "state.json"
        state = read_json(state_path) if state_path.exists() else {"schema": SCHEMA, "jobs": {}}
        if state.get("schema") != SCHEMA or not isinstance(state.get("jobs"), dict):
            raise ValueError("unsupported checkpoint schema; preserve it and use a new output directory")
        tool = sha256(Path(__file__).resolve())
        paths = [Path(p).expanduser().resolve(strict=True) for p in args.log]
        unique = list(dict.fromkeys(paths))
        rows = []
        selectors = {"device": args.device, "start": args.start_utc, "end": args.end_utc}
        if args.start_utc and args.end_utc and args.start_utc > args.end_utc:
            raise ValueError("start UTC must precede end UTC")
        for source in unique:
            if source.stat().st_size > args.max_bytes:
                raise ValueError("input exceeds explicit byte limit")
            digest = sha256(source)
            key = cache_key(digest, tool, selectors, args.max_rows)
            cached = out / "cache" / (key + ".json")
            previous = state["jobs"].get(key, {})
            reused = (previous.get("status") == "done" and cached.is_file()
                      and sha256(cached) == previous.get("report_sha256"))
            state["jobs"][key] = {"status": "running", "source": str(source), "source_sha256": digest}
            write_json(state_path, state)
            try:
                if reused:
                    reduced = read_json(cached)
                else:
                    reduced = reduce_log(source, **selectors, max_rows=args.max_rows)
                    if sha256(source) != digest:
                        raise ValueError("source changed while reducing; preserve a saved capture")
                    write_json(cached, reduced)
                report_hash = sha256(cached)
                state["jobs"][key].update(status="done", report_sha256=report_hash)
                rows.append({"path": str(source), "sha256": digest, "cache_key": key,
                             "cache_hit": reused, "report": str(cached),
                             "report_sha256": report_hash, "reduced": reduced})
            except Exception as error:
                state["jobs"][key].update(status="failed", error_type=type(error).__name__)
                write_json(state_path, state)
                raise
            write_json(state_path, state)
        artifacts = [{"path": str(p), "sha256": sha256(p)}
                     for p in (Path(x).expanduser().resolve(strict=True) for x in args.artifact)]
        repo = None
        if args.repo:
            repo_path = Path(args.repo).resolve(strict=True)
            head = subprocess.run(["git", "-C", str(repo_path), "rev-parse", "HEAD"],
                                  check=True, text=True, capture_output=True).stdout.strip()
            dirty = subprocess.run(["git", "-C", str(repo_path), "status", "--porcelain", "--untracked-files=no"],
                                   check=True, text=True, capture_output=True).stdout.splitlines()
            repo = {"path": str(repo_path), "head": head, "tracked_dirty_paths": len(dirty)}
        metadata = metadata_from(args.metadata) if args.metadata else None
        report = {"schema": SCHEMA, "tool_sha256": tool, "max_rows": args.max_rows,
                  "generated_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
                  "input_counts": {"requested": len(paths), "distinct": len(unique),
                                   "duplicates": len(paths) - len(unique), "retrieved": len(rows), "missing": 0},
                  "selectors": selectors, "sources": rows, "artifacts": artifacts,
                  "repository": repo, "benchmark_metadata": metadata,
                  "benchmark_metadata_authority": "operator-supplied; not phone-verified by this script"}
        write_json(out / "report.json", report)
        summary = {"report": str(out / "report.json"), "inputs": report["input_counts"],
                   "cache_hits": sum(r["cache_hit"] for r in rows),
                   "sources": [{"sha256": r["sha256"], "counts": r["reduced"]["counts"],
                                "metrics": r["reduced"]["metrics"]} for r in rows]}
        print(json.dumps(summary, sort_keys=True, allow_nan=False))


def main(argv=None):
    """Purpose: one-command evidence collection; Invocation: CLI entry point.
    Contract: nonzero on input/lock failure; errors print type only to avoid secrets.
    Verification: actual saved-log CLI run; no Android compilation is involved.
    """
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--log", action="append", required=True, help="repeat for saved collector files")
    parser.add_argument("--out", default=str(Path(__file__).resolve().parent / "runs" / "latest"))
    parser.add_argument("--device")
    parser.add_argument("--start-utc", type=utc)
    parser.add_argument("--end-utc", type=utc)
    parser.add_argument("--artifact", action="append", default=[])
    parser.add_argument("--repo", help="read-only source identity; no checkout/build")
    parser.add_argument("--metadata", help="optional operator-supplied benchmark identity JSON")
    parser.add_argument("--max-bytes", type=int, default=64 * 1024 * 1024)
    parser.add_argument("--max-rows", type=int, default=MAX_ROWS)
    args = parser.parse_args(argv)
    try:
        scan(args)
        return 0
    except Exception as error:
        print(json.dumps({"status": "stopped", "error_type": type(error).__name__,
                          "action": "Inspect input paths, selectors and saved checkpoint; no automatic retry."}), file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
