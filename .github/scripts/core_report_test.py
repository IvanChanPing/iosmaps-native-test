#!/usr/bin/env python3
"""Purpose: regression checks for the session reporter; Invocation: Actions host step.
Contract: synthetic threadtime logs and real PNG fixtures, no Android/native build here.
Verification: assertions exercise optional fields, PID scope, CPU deltas, repeat identities and precise crop counts.
"""
import contextlib
import io
import json
import os
import tempfile
import unittest
from unittest.mock import patch
from pathlib import Path
from PIL import Image
from core_session_report import analyze, cache_check, image_fraction, metrics, fade_evidence, label_look_evidence, main
from core_collect import command


class ReportTest(unittest.TestCase):
    def test_main_keeps_tour_pid_fade_and_appearance_evidence(self):
        # Purpose: reproduce CI39's real entry-point PID conversion, missed by helper-only fixtures.
        # Contract: present/idle/size gates stay enabled; non-tour PID/tag receipts must be rejected.
        # Invocation: Actions host report suite; unrelated tiny-workload failures are retained explicitly.
        def line(message, pid=5719, tag="iosmapscore"):
            return f"12-12 03:32:26.623 {pid} 5786 I {tag}: {message}"
        messages=[line("TOUR_START", tag="coreci"),
            line("TOUR_BEGIN first revisit=0 rect=0,0,100,100", tag="coreci"),
            line("fade sample label alpha=0.36 elapsedMs=40 configuredMs=400"),
            line("fade sample tile alpha=0.5 configuredMs=500"),
            line("label fade completed direction=show elapsedMs=240 configuredMs=400"),
            line("tile fade completed count=1 elapsedMs=516 configuredMs=500"),
            line("fade session shows=2 hides=1 tiles=4 peak=3 zoomCuts=1 midLabels=1 midTiles=1 active=0")]
        for kind in ("poi","road","place"):
            messages.append(line(f"label look class={kind} type=5 style=48 z=15 pt=11 density=3 px=33 fill=ff333333 halo=ccffffff haloPt=1.2 font=8 width=1"))
        messages += [line("TOUR_STILL first camera=16,0.2,0.3",tag="coreci"),
            line("TOUR_END first camera=16,0.2,0.3",tag="coreci"),line("TOUR_DONE pid=5719",tag="coreci"),
            line("fade session shows=999 hides=999 tiles=999 peak=999 active=999",pid=1983),
            line("fade session shows=998 hides=998 tiles=998 peak=998 active=998",tag="other")]
        with tempfile.TemporaryDirectory() as temp:
            root=Path(temp)
            for mode in ("moving","still"):
                Image.new("RGB",(100,100),(249,245,237)).save(root/f"tour-first-{mode}.png")
            (root/"s4-instrument.txt").write_text("OK (1 test)")
            (root/"collection.json").write_text(json.dumps({name:{"status":"success"} for name in ("startup","recovery","gestures","tour")}))
            def report(log):
                (root/"logcat4.txt").write_text("\n".join(log))
                with patch("sys.argv",["core_session_report.py",str(root)]), patch.dict(os.environ,{"REQUIRE_CORE_FADES":"1","REQUIRE_CORE_TEXT_SIZE":"1","GITHUB_STEP_SUMMARY":str(root/"step-summary.md")}), contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(main(),1) # the tiny fixture still fails the original workload gates
                return json.loads((root/"results.json").read_text())
            result=report(messages)
            self.assertEqual(result["fades"]["errors"],[])
            self.assertEqual(result["label_looks"]["errors"],[])
            self.assertEqual(result["fades"]["shows"],2)
            self.assertEqual(len(result["label_looks"]["rows"]),3)
            absent=report([s for s in messages if "I iosmapscore:" not in s or " 1983 " in s])
            self.assertIn("fade evidence missing: shows",absent["errors"])
            self.assertIn("no submitted poi appearance evidence",absent["errors"])

    def test_presented_fade_evidence_cannot_pass_without_midpoints_or_completion(self):
        missing=fade_evidence(["fade session shows=2 hides=1 tiles=4 peak=3 zoomCuts=0 midLabels=0 midTiles=0 active=0"])
        self.assertIn("no successfully presented label midpoint alpha",missing["errors"])
        self.assertIn("joint tile fade lacks a completed500ms presentation interval",missing["errors"])
        complete=fade_evidence(["fade sample label alpha=0.36 elapsedMs=40 configuredMs=400",
            "fade sample tile alpha=0.5 configuredMs=500", "label fade completed direction=show elapsedMs=240 configuredMs=400", "tile fade completed count=1 elapsedMs=516 configuredMs=500",
            "fade session shows=2 hides=1 tiles=4 peak=3 zoomCuts=1 midLabels=1 midTiles=1 active=0"])
        self.assertEqual(complete["errors"],[])

    def test_label_density_and_city_style_regressions_are_rejected(self):
        rows=[f"label look class={kind} type=5 style=48 z=15 pt=11 density=3 px=33 fill=ff333333 halo=ccffffff haloPt=1.2 font=8 width=1" for kind in ("poi","road","place")]
        self.assertEqual(label_look_evidence(rows)["errors"],[])
        wrong=[row.replace("px=33","px=99") for row in rows]
        self.assertTrue(any("density applied incorrectly" in msg for msg in label_look_evidence(wrong)["errors"]))
        wrong=[row.replace("pt=11","pt=32").replace("px=33","px=96") for row in rows]
        self.assertTrue(any("POI height outside" in msg for msg in label_look_evidence(wrong)["errors"]))

    def test_build36_real_grey_recreation_frame(self):
        # Purpose: reject the actual RGB48 frame missed by the old black-only gate; Actions host invocation.
        # Contract: byte-exact CI36 PNG and original ordered log markers, no fabricated pixels or timing delays.
        root = Path(__file__).parent / "fixtures" / "core-toggle-build36"
        result = analyze((root / "logcat.txt").read_text(), root)
        flat = [error for error in result["errors"] if "flat-colour map frame" in error]
        self.assertEqual(len(flat), 1)
        self.assertTrue(flat[0].startswith("buildings-3d moving: flat-colour map frame"))
        image = result["phases"][0]["images"][0]
        self.assertEqual(image["dominant_rgb"], (48, 48, 48))
        self.assertEqual(image["flat"], 1.0)
        self.assertEqual(image["black"], 0.0)

    def test_build35_real_black_recreation_frames(self):
        # Purpose: regress actual CI35 black frames through the reporter on Actions, not fabricated pixel data.
        # Contract: unchanged screenshots and original phase/frame receipt lines; missing historical images stay errors.
        root = Path(__file__).parent / "fixtures" / "core-toggle-build35"
        result = analyze((root / "logcat.txt").read_text(), root)
        black = [error for error in result["errors"] if "black map frame" in error]
        self.assertEqual(len(black), 2)
        for name in ("markings-off", "buildings-3d"):
            self.assertTrue(any(error.startswith(f"{name} moving: black map frame") for error in black))

    def test_cache_identity_change_and_reuse(self):
        manifest = "manifest parsed style=1 version=100 roads version=100 stylesheet=sheet.styl"
        warm = [manifest]
        disk = [f"vk upload tile 14/4823/6158 {layer} source=disk" for layer in ("base", "roads")]
        self.assertEqual(cache_check(warm, disk)["status"], "success")
        retained = [t.replace("vk upload", "vk retained").replace("source=disk", "source=gpu") for t in disk]
        self.assertEqual(cache_check(warm, retained)["status"], "success")
        self.assertEqual(cache_check(warm, retained[:1])["status"], "failure")
        network = [t.replace("source=disk", "source=net") for t in disk]
        self.assertEqual(cache_check(warm, network)["status"], "failure")
        changed = cache_check(warm, [manifest.replace("100", "101"), *network])
        self.assertTrue(changed["generation_changed"])
        self.assertEqual(changed["status"], "success")
        renamed = cache_check(warm, network, "base-14-4823-6158-a.imc", "base-14-4823-6158-b.imc")
        self.assertTrue(renamed["generation_changed"])

    def test_optional_fields(self):
        glyphs = metrics(["glyph frame=1 size=1023 evictions=4 rasters=7 bytes=12345",
                          "glyph frame=2 size=256 evictions=767 rasters=0 bytes=4000"])
        self.assertEqual((glyphs["glyph_cache_max"], glyphs["glyph_evictions"], glyphs["glyph_rasters"],
                          glyphs["glyph_native_bytes_max"]), (1023, 771, 7, 12345))
        off = metrics(["markings presented visible=0 lanes=0 crosswalks=0"])
        self.assertEqual((off["markings_visible_last"], off["markings_lanes_max"], off["markings_crosswalks_max"]), (0, 0, 0))
        values = metrics(["pipeline future=9 blank max=7 still=0", "frames n=3 cpu ms p50=2.5 max=4.5 gap max ms=91"])
        self.assertEqual(values["blank_max"], 7)
        self.assertEqual(values["still_drops_counter"], 0)
        self.assertEqual(values["frame_gap_max_ms"], 91)
        self.assertIsNone(values["gpu_total_mb_max"])
        self.assertIsNone(metrics(["process cpu %=unavailable"])["process_cpu_pct_max"])

    def test_crop_and_colour(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "fixture.png"
            image = Image.new("RGB", (100, 100), (249, 245, 237))
            for x in range(50, 100):
                for y in range(100):
                    image.putpixel((x, y), (0, 0, 0))
            image.save(path)
            result = image_fraction(path, (0, 0, 100, 100))
            self.assertEqual(result["crop"], (5, 30, 95, 95))
            self.assertEqual(result["exact"], 0.5)

    def test_detail_memory_and_content(self):
        values = metrics(["pipeline gpu MB base=2 roads=3 detail MB=7",
                          "detail [17/1/2 detail] records=5 surfaces=2 lanes=1 crosswalks=2 unmatched=0 invisible=0",
                          "detail draw surfaces=5 lanes=4 crosswalks=3"])
        self.assertEqual(values["gpu_total_mb_max"], 12)
        self.assertEqual(values["gpu_detail_mb_max"], 7)
        self.assertEqual((values["detail_surfaces"], values["detail_lanes"], values["detail_crosswalks"]), (2, 1, 2))
        self.assertEqual((values["detail_surfaces_drawn_max"], values["detail_lanes_drawn_max"],
                          values["detail_crosswalks_drawn_max"]), (5, 4, 3))
        self.assertEqual(metrics(["pipeline gpu MB base=2 roads=3"])["gpu_total_mb_max"], 5)

    def test_label_footprint_memory_and_submissions(self):
        solid = metrics(["buildings presented oblique=1 triangles=123"])
        self.assertEqual((solid["oblique_presented_last"], solid["solid_triangles_max"]), (1, 123))
        # All five owners participate in one frame's total; emitted draws differ from prepared content.
        values = metrics(["pipeline gpu MB base=2 roads=3 detail MB=7 buildings MB=4 text MB=16.5",
                          "labels draw roads=12 places=3 pending=5 quads=80 drawCalls=12 submittedQuads=80",
                          "footprints draw parts=47"])
        self.assertEqual(values["gpu_total_mb_max"], 32.5)
        self.assertEqual(values["gpu_buildings_mb_max"], 4)
        self.assertEqual(values["gpu_text_mb_max"], 16.5)
        self.assertEqual((values["label_draw_calls_max"],values["label_submitted_quads_max"]),(12,80))
        self.assertEqual((values["labels_roads_drawn_max"], values["labels_places_drawn_max"],
                          values["footprints_drawn_max"]), (12, 3, 47))
        historical = metrics(["pipeline gpu MB base=2 roads=3"])
        self.assertIsNone(historical["labels_places_drawn_max"])
        self.assertIsNone(historical["footprints_drawn_max"])

    def test_pid_revisits_and_main_cpu(self):
        def line(msg, pid=42, tag="iosmapscore"):
            return f"12-10 21:00:00.000  {pid} 43 I {tag}: {msg}"
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            for name in ("first", "second"):
                for mode in ("moving", "still"):
                    Image.new("RGB", (100, 100), (249, 245, 237)).save(root / f"tour-{name}-{mode}.png")
            messages = [line("TOUR_START", tag="coreci")]
            for name in ("first", "second"):
                messages += [line(f"TOUR_BEGIN {name} revisit=1 rect=0,0,100,100", tag="coreci"),
                             line("TOUR_CPU pid=42 tid=42 name=main ticks=100 hz=100 elapsed=1000", tag="coreci"),
                             line("tile scene [14/1/2 base] ms=1"),
                             line("tile 14/1/2 style 1 attempt=1 status=200"),
                             line("vk upload tile 14/1/2 base source=disk"),
                             line("vk upload tile 14/99/99 base source=net", pid=99),
                             line(f"TOUR_STILL {name} camera=12,0.2,0.3", tag="coreci"),
                             line("TOUR_CPU pid=42 tid=42 name=main ticks=120 hz=100 elapsed=2000", tag="coreci"),
                             line(f"TOUR_END {name} camera=12,0.2,0.3", tag="coreci")]
            messages += [line("TOUR_DONE pid=42", tag="coreci")]
            result = analyze("\n".join(messages), root)
            self.assertEqual(result["tile_layer_identities"], 1)
            self.assertEqual(result["phases"][0]["main_cpu_pct_max"], 20)
            self.assertEqual(result["phases"][1]["repeat_builds"], ["14/1/2 base"])
            self.assertEqual(result["phases"][1]["repeat_downloads"], ["14/1/2 style=1"])

    def test_missing_tour(self):
        self.assertIn("tour start marker missing", analyze("", Path("."))["errors"])

    def test_collection_keeps_failed_command_output(self):
        with tempfile.TemporaryDirectory() as temp:
            output = Path(temp) / "failed.txt"
            with self.assertRaises(RuntimeError):
                command("printf evidence; exit 7", output)
            self.assertEqual(output.read_text(), "evidence")


if __name__ == "__main__":
    unittest.main()
