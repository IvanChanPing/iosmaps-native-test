"""Purpose: verify script owners against saved real collector input and pure math.
Invocation: python3 -m unittest -v test_renderer_tools
Contract: no synthetic phone records, modified production inputs, device actions
or app builds; output directories stay on the mounted volume.
Verification: run this suite with the adjacent CLI scripts.
"""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from renderer_compare import envelope
from renderer_evidence import HEADER, Metrics, cache_key, mounted_output, percentile, reduce_log, sha256

ROOT = Path(__file__).resolve().parent
REAL_LOG = Path(os.environ["RENDERER_REAL_LOG"])


class UploadSchemaTest(unittest.TestCase):
    """Purpose: exercise v1 numeric tuples, not fabricated phone/collector records.
    Invocation: unittest UploadSchemaTest. Contract: pure values plus production JVM
    serializer output when explicitly supplied. Verification: retry/loss/gap/limits.
    """

    def test_numeric_frame_schema(self):
        metrics = Metrics()
        row = "1,1,0,2,0,10,0,1000,64,200,0,0"
        metrics.add(0, "guFrame v=1 s=7 rows=" + row)
        metrics.add(1, "guFrame v=1 s=7 rows=" + row)
        summary = metrics.finish()["geometry_upload"]
        self.assertEqual(1, summary["frames"])
        self.assertEqual(1, summary["duplicate_frames"])
        self.assertEqual(64, summary["current_geometry_bytes"])
        self.assertEqual(1, summary["callback_p95_ms"])
        self.assertFalse(summary["capture_tail_proven"])
        self.assertIsNone(metrics.finish()["gl_individual_frame_p95_ms"])
        metrics.add(2, "guFrame v=1 s=7 rows=3,1,0,2,0,30,10,2000,0,0,0,0")
        self.assertEqual(1, metrics.finish()["geometry_upload"]["sequence_gaps"])
        self.assertIsNone(metrics.finish()["geometry_upload"]["callback_p95_ms"])

    def test_conflict_loss_and_malformed(self):
        for value in ("", "-", "--1", "1.5", "9" * 21):
            metrics = Metrics()
            metrics.add(0, "guFrame v=1 s=7 rows=1,1,0,0,0,10,0,1000," + value + ",0,0,0")
            self.assertEqual(1, metrics.finish()["malformed_metric_rows"])
            self.assertEqual(0, metrics.finish()["geometry_upload"]["frames"])
        metrics = Metrics()
        metrics.add(0, "guFrame v=1 s=7 rows=1,1,0,0,0,10,0,1000,1,0,0,0")
        metrics.add(0, "guFrame v=1 s=7 rows=1,1,0,0,0,10,0,1000,2,0,0,0")
        self.assertEqual(1, metrics.finish()["geometry_upload"]["conflicting_frames"])
        metrics.add(1, "guLoss v=1 frameDropped=0 queueDropped=1 high=360")
        self.assertIsNone(metrics.finish()["geometry_upload"]["callback_p99_ms"])

    def test_production_serializer(self):
        path = os.environ.get("GPU_UPLOAD_HOST_ROWS")
        if not path:
            self.skipTest("Supply output from verify_gpu_upload for JVM integration")
        metrics = Metrics()
        for row in Path(path).read_text().splitlines():
            metrics.add(0, row)
        summary = metrics.finish()["geometry_upload"]
        self.assertEqual(0, metrics.malformed)
        self.assertEqual(360, summary["frames"])
        self.assertEqual(0, summary["sequence_gaps"])
        self.assertEqual(180 * 1048576, summary["current_geometry_bytes"])
        self.assertEqual(1.342, summary["callback_p95_ms"])

    def test_mixed_backend_accounting(self):
        """Purpose/Invocation: validate v2 actual ownership, independent of preference.
        Contract: mixed bytes reconcile; v1 compatibility never relabels pooled bytes.
        Verification: exact totals/times, cross-version retry and malformed sums.
        """
        metrics = Metrics()
        metrics.add(0, "guFrame v=2 s=7 rows=1,1,0,1,0,10,0,1000,60,200,0,0,20,40,0,0,0,100,100,0,0,0")
        summary = metrics.finish()["geometry_upload"]
        self.assertEqual(60, summary["geometry_bytes"])
        self.assertEqual(20, summary["current_geometry_bytes"])
        self.assertEqual([20, 40, 0, 0, 0], summary["method_geometry_bytes"])
        self.assertEqual([100, 100, 0, 0, 0], summary["method_job_foreground_us"])
        self.assertIsNone(summary["effective_method"])
        metrics.add(1, "guFrame v=2 s=7 rows=2,1,0,1,0,20,10,1000,60,200,0,0,20,41,0,0,0,100,100,0,0,0")
        self.assertEqual(1, metrics.malformed)
        compatibility = Metrics()
        compatibility.add(0, "guFrame v=1 s=8 rows=1,1,0,0,0,10,0,1000,60,200,0,0")
        compatibility.add(0, "guFrame v=2 s=8 rows=1,1,0,0,0,10,0,1000,60,200,0,0,60,0,0,0,0,200,0,0,0,0")
        self.assertEqual(1, compatibility.finish()["geometry_upload"]["duplicate_frames"])


class RendererToolsTest(unittest.TestCase):
    """Purpose: actual-file integration and numerical edge tests; Invocation: unittest.
    Contract: source capture must exist unchanged; absence fails rather than skips.
    Verification: real record counts, CLI cache hits, archive comparison refusal.
    """

    @classmethod
    def setUpClass(cls):
        cls.before = sha256(REAL_LOG)
        cls.real = REAL_LOG.read_text()
        cls.result = reduce_log(REAL_LOG)
        (ROOT / ".test-output").mkdir(exist_ok=True)

    def test_real_input_unchanged(self):
        self.assertEqual(self.before, sha256(REAL_LOG))
        self.assertEqual(self.before, hashlib.sha256(self.real.encode()).hexdigest())

    def test_upload_reconciliation(self):
        expected = sum(bool(HEADER.match(line)) for line in self.real.splitlines())
        counts = self.result["counts"]
        self.assertGreater(expected, 0)
        self.assertEqual(expected, counts["all_uploads"])
        self.assertEqual(counts["renderer_uploads"], counts.get("selected_uploads", 0)
                         + counts.get("filtered_uploads", 0) + counts.get("duplicate_uploads", 0))
        self.assertEqual(counts["selected_uploads"], len(self.result["uploads"]))
        self.assertEqual(0, self.result["metrics"]["malformed_metric_rows"])

    def test_real_gl_window_accounting(self):
        windows = [u["metrics"] for u in self.result["uploads"]]
        frames = sum(w["gl_frames"] for w in windows)
        self.assertGreater(frames, 0)
        average = sum(w["gl_mean_ms"] * w["gl_frames"] for w in windows if w["gl_frames"]) / frames
        self.assertAlmostEqual(average, self.result["metrics"]["gl_mean_ms"])
        self.assertIsNone(self.result["metrics"]["gl_individual_frame_p95_ms"])

    def test_private_raw_text_not_exported(self):
        exported = json.dumps(self.result)
        for value in ("client=", "https://", "AuthenticationExpired", "Authorization:"):
            self.assertNotIn(value, exported)

    def test_numerical_boundaries(self):
        self.assertIsNone(percentile([], .95))
        self.assertEqual(9, percentile([1, 2, 9], .95))
        self.assertEqual("good", envelope([10, 11, 12], [8, 9, 10], .05, .2))
        self.assertEqual("bad", envelope([10, 11, 12], [15, 16, 17], .05, .2))
        self.assertEqual("inconclusive", envelope([10, 11, 12], [10, 12, 14], .05, .2))
        self.assertEqual("inconclusive", envelope([0, 0, 0], [1, 2, 3], .05, .2))
        self.assertIsNone(Metrics().finish()["gl_mean_ms"])

    def test_storage_boundary(self):
        self.assertEqual(ROOT, mounted_output(ROOT))
        with self.assertRaises(ValueError):
            mounted_output(Path("/") / "renderer-tools-test-denied")

    def test_parser_limits_in_cache_identity(self):
        self.assertNotEqual(cache_key(self.before, "tool", {}, 1000),
                            cache_key(self.before, "tool", {}, 2000))

    def test_cli_resume_and_bisect_refusal(self):
        with tempfile.TemporaryDirectory(dir=ROOT / ".test-output") as temporary:
            out = Path(temporary)
            command = [sys.executable, str(ROOT / "renderer_evidence.py"), "--log", str(REAL_LOG),
                       "--log", str(REAL_LOG), "--max-rows", "200000", "--out", str(out)]
            env = dict(os.environ, PYTHONDONTWRITEBYTECODE="1")
            first = subprocess.run(command, env=env, text=True, capture_output=True, check=True)
            second = subprocess.run(command, env=env, text=True, capture_output=True, check=True)
            self.assertEqual(0, json.loads(first.stdout)["cache_hits"])
            self.assertEqual(1, json.loads(second.stdout)["cache_hits"])
            self.assertEqual({"requested": 2, "distinct": 1, "duplicates": 1, "retrieved": 1, "missing": 0},
                             json.loads(second.stdout)["inputs"])
            report = json.loads((out / "report.json").read_text())
            self.assertEqual(200000, report["max_rows"])
            self.assertEqual(report["sources"][0]["report_sha256"], sha256(Path(report["sources"][0]["report"])))
            state = json.loads((out / "state.json").read_text())
            self.assertEqual(1, len(state["jobs"]))
            self.assertEqual("done", next(iter(state["jobs"].values()))["status"])
            comparison = subprocess.run([sys.executable, str(ROOT / "renderer_compare.py"),
                "--baseline", str(out / "report.json"), "--candidate", str(out / "report.json"),
                "--out", str(out / "comparison.json")], env=env, text=True, capture_output=True)
            self.assertEqual(125, comparison.returncode)
            self.assertEqual("missing_benchmark_identity", json.loads(comparison.stdout)["reason"])


if __name__ == "__main__":
    unittest.main()
