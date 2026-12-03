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
