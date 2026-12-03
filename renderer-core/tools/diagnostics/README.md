# Renderer evidence scripts

These independent diagnostic tools read saved collector logs. They do not edit
the app, build APKs, change branches, access a device or publish anything.
Python 3.10+ and a mounted data volume are required; there are no dependencies.

## Collect and resume

```bash
python3 renderer_evidence.py \
  --log /path/to/private/capture.log \
  --artifact /path/to/private/artifact.json \
  --out runs/saved-phone
```

Repeat the same command to reuse completed, hash-verified jobs. Add more `--log`
arguments for more inputs. Full per-upload results go to `report.json`; stdout
contains compact counts/metrics. Exact duplicate upload payloads are counted and
excluded within each source file; different input files are never silently merged.
`state.json` records completed or failed jobs; an interrupted running job is safely
recomputed on the next explicit invocation. A lock prevents competing output writers.
Defaults cap each input at 64MiB/250,000 rows, each line at 16,384 characters,
and each upload block at 4,096 rows. Exceeding a limit stops with a failed
checkpoint, rather than dropping evidence. JSON reads also have explicit limits.

Use `--device DEVICE_MODEL --start-utc 2026-12-03T17:37:00Z
--end-utc 2026-12-03T17:38:00Z` to select collector receipt windows. Their timestamps
are upload times; they do not prove precise event times or a single app session.
Use preserved files: a changing live collector is rejected rather than mixed.
Optional `--repo PATH` records read-only HEAD/tracked-dirty counts; `--artifact FILE`
records hashes. Neither establishes the APK actually installed on a phone.

Reported GL mean is weighted by the recorded frame count. p50/p95 refer explicitly
to **window averages**, never individual frames. Unknown diagnostics are counted,
missing metrics stay null, and no label/raster attribution is invented. Repeated
z/x/y completions omit style identity and are not themselves a cache-thrashing diagnosis.
Only recognized numeric fields, upload device/time and source references are exported;
raw headers, client IPs, error bodies and authentication data are omitted.

## Compare repeated controlled captures

Use at least three distinct saved captures per build, taken on the same physical
phone with the same route, gestures, zoom, pitch, mode, fixture and cache condition.
Run the reducer separately for each capture with a bounded device/time selection
and `--metadata FILE`. Metadata must be a JSON object containing:

`device`, `scenario`, `mode`, `cache_state`, `zoom`, `pitch`, `gesture_sha256`,
`fixture_sha256`, `capture_id`, `session_id`, `apk_sha256`, `source_commit`,
`log_sha256` (the hash of the exact selected source file).
Only these fields are accepted; zoom/pitch must be finite numbers and other
fields must be short plain identity strings. Do not include credentials or URLs.

These identities are operator-supplied; the scripts cannot verify the phone's
installed build or that gestures were performed. Do not invent missing identities
for historic logs. Archive reduction can succeed while comparison remains incomplete.

```bash
python3 renderer_compare.py \
  --baseline runs/good-1/report.json --baseline runs/good-2/report.json --baseline runs/good-3/report.json \
  --candidate runs/new-1/report.json --candidate runs/new-2/report.json --candidate runs/new-3/report.json \
  --out runs/comparison.json
```

Exit codes match `git bisect run`: **0 good, 1 bad, 125 inconclusive**. Defaults
require at least three GL windows per capture. Every candidate must be at most
1.05 times the fastest baseline for `good`; every candidate must be at least
1.20 times the slowest baseline for `bad`. Overlap, failures, absent metrics,
mismatched scenarios, duplicate captures or insufficient evidence produce 125.
This conservative envelope is descriptive, not a significance test. Thresholds
are explicit CLI options and recorded in the result. The adapter does not invoke
Git or manufacture a build/phone benchmark; use it in a separately authorized
benchmark workflow only after that workflow produces repeatable real captures.

## Verification

```bash
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest -v test_renderer_tools
```

Set `RENDERER_REAL_LOG` to an unaltered saved phone capture before running the tests. Tests use that capture plus pure numeric edge cases. They
verify parsing/count reconciliation, weighted means, privacy, the storage guard,
checkpoint reuse and refusal to classify an unidentified archive. They do not
prove Android appearance, device speed, a successful controlled benchmark or a
regression's root cause.
